// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// termbox2 is a single-header library. Its implementation must be enabled in
// exactly one translation unit, and the header must precede system headers so
// its POSIX feature-test macros take effect.
#define TB_OPT_LIBC_WCHAR
#include "app/terminal/termbox.h"

#include <termbox2.h>

#include <sys/select.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <system_error>

namespace termbox {
namespace {

using WidthRange = std::array<int, 3>;

// Termbox partitions Unicode into adjacent ranges. Within a 16K page,
// an end point and one of four widths fit in a single 16-bit word.
constexpr int page_size = 1 << 14;
constexpr int unicode_limit = 0x110000;
constexpr int page_count = unicode_limit / page_size;

consteval auto packWidths() {
    constexpr auto ranges = std::to_array<WidthRange>({
#include "build/termbox_widths.h"
    });
    // Each page boundary splits at most one range.
    constexpr std::size_t capacity = ranges.size() + page_count - 1;
    static_assert(capacity <= 0xffff);
    struct Table {
        std::array<std::uint16_t, page_count + 1> offsets{};
        std::array<std::uint16_t, capacity> ends{};
    } table;
    int next = 1;
    std::uint16_t count = 0;
    for (const auto& [first, last, width] : ranges) {
        if (first != next || first > last || last >= unicode_limit || width < -1 || width > 2) return Table{};
        while (next <= last) {
            const int page_end = ((next / page_size) + 1) * page_size;
            next = std::min(last + 1, page_end);
            const int offset = (next - 1) % page_size;
            table.ends.at(count++) = static_cast<std::uint16_t>((offset * 4) + width + 1);
            if (next == page_end) table.offsets.at(static_cast<std::size_t>(next / page_size)) = count;
        }
    }
    return table;
}

constexpr auto widths = packWidths();
static_assert(widths.offsets.back() != 0, "Expected adjacent termbox ranges covering Unicode");

int wcwidth(const std::uint32_t ch) {
    if (ch <= 0xff) {
        if (ch == 0) return 0;
        return (ch >= 0x20 && ch <= 0x7e) || ch >= 0xa0 ? 1 : -1;
    }
    if (ch >= unicode_limit) return -1;
    const std::size_t page = ch / page_size;
    const std::size_t start = widths.offsets.at(page);
    const auto ends = std::span(widths.ends).subspan(start, widths.offsets.at(page + 1) - start);
    return static_cast<int>(*std::ranges::lower_bound(ends, (ch % page_size) << 2) & 3U) - 1;
}

int iswprint(const std::uint32_t ch) { return ch != 0 && wcwidth(ch) >= 0 ? 1 : 0; }

// Termbox takes a write that stops early for an error. A window resize sends a
// signal, which stops a write to the terminal part-way, so write the rest.
// Termbox's signal handler calls this too: use only async-signal-safe calls.
ssize_t write(const int fd, const void* data, const std::size_t size) {
    std::span rest(static_cast<const char*>(data), size);
    while (!rest.empty()) {
        const ssize_t result = ::write(fd, rest.data(), rest.size());
        if (result >= 0) {
            rest = rest.subspan(static_cast<std::size_t>(result));
        } else if (errno != EINTR) {
            return -1;
        }
    }
    return static_cast<ssize_t>(size);
}

// Termbox only scans the reply to a cursor position request, "\x1b[ROWS;COLUMNSR".
// The C library's scanner is 13 KiB, because it also reads floating point.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the C library's signature.
int sscanf(const char* text, const char* /*format*/, int* rows, int* columns) {
    std::string_view reply(text);
    if (!reply.starts_with("\x1b[")) return 0;
    reply.remove_prefix(2);
    const auto [rows_end, rows_error] = std::from_chars(reply.begin(), reply.end(), *rows);
    if (rows_error != std::errc{}) return 0;
    reply.remove_prefix(static_cast<std::size_t>(rows_end - reply.data()));
    if (!reply.starts_with(';')) return 1;
    reply.remove_prefix(1);
    return std::from_chars(reply.begin(), reply.end(), *columns).ec == std::errc{} ? 2 : 1;
}

}  // namespace

// Keep the C API, but resolve termbox's unqualified wide-character calls here
// instead of using the host's locale and Unicode version, sscanf for its size,
// and its writes to the terminal, so that they are complete.
extern "C" {
#define TB_IMPL
#include <termbox2.h>
}
}  // namespace termbox

namespace {
using termbox::bytebuf_flush;
using termbox::bytebuf_nputs;
using termbox::extract_event;
using termbox::global;

// The bytes termbox has read but not yet parsed into events.
std::string_view pendingInput() { return {global.in.buf, global.in.len}; }

int extractMetaComposerKey(tb_event* event, std::size_t* consumed) {
    const std::string_view input = pendingInput();
    if (input.size() < 2 || input[0] != '\x1b') {
        return TB_ERR;
    }

    const auto key = static_cast<unsigned char>(input[1]);
    if (key != 'b' && key != 'B' && key != 'f' && key != 'F' && key != TB_KEY_BACKSPACE && key != TB_KEY_BACKSPACE2) {
        return TB_ERR;
    }

    event->type = TB_EVENT_KEY;
    event->mod = TB_MOD_ALT;
    if (key == TB_KEY_BACKSPACE || key == TB_KEY_BACKSPACE2) {
        event->key = key;
    } else {
        event->ch = key;
    }
    *consumed = 2;
    return TB_OK;
}

// Termbox has no paste event, so intercept bracketed-paste markers before
// its normal escape-sequence parser handles them as keys. Meta composer
// keys need the same treatment in TB_INPUT_ESC mode: many terminals send
// Option combinations as an Escape-prefixed pair, which termbox otherwise
// splits into a standalone Escape and an unmodified key.
int extractPasteMarker(tb_event* event, std::size_t* consumed, const std::string_view marker,
                       const unsigned char event_type) {
    const std::string_view input = pendingInput();
    const std::size_t compared = std::min(input.size(), marker.size());
    if (input.substr(0, compared) != marker.substr(0, compared)) {
        return TB_ERR;
    }
    if (input.size() < marker.size()) {
        return TB_ERR_NEED_MORE;
    }
    event->type = event_type;
    *consumed = marker.size();
    return TB_OK;
}

int extractCustomInput(tb_event* event, std::size_t* consumed) {
    const int meta_result = extractMetaComposerKey(event, consumed);
    if (meta_result != TB_ERR) {
        return meta_result;
    }

    constexpr std::string_view start = "\x1b[200~";
    constexpr std::string_view end = "\x1b[201~";

    const int start_result = extractPasteMarker(event, consumed, start, microcodex::terminal::paste_start_event);
    if (start_result != TB_ERR) {
        return start_result;
    }
    return extractPasteMarker(event, consumed, end, microcodex::terminal::paste_end_event);
}

}  // namespace

namespace microcodex::terminal {

int enableBracketedPaste() {
    const int callback_result = tb_set_func(TB_FUNC_EXTRACT_PRE, extractCustomInput);
    if (callback_result != TB_OK) {
        return callback_result;
    }
    const int send_result = tb_send("\x1b[?2004h", 8);
    if (send_result != TB_OK) {
        return send_result;
    }
    return bytebuf_flush(&global.out, global.wfd);
}

void disableBracketedPaste() { tb_send("\x1b[?2004l", 8); }

// Termbox reads input in small chunks, so a burst of mouse-wheel sequences can
// split right after an Escape byte. Termbox would report that lone byte as the
// Escape key, which interrupts the turn, and the rest of the sequence as typed
// text. A real Escape key press is a lone byte too, so wait briefly for the
// rest of a sequence before treating it as one.
int peekEvent(tb_event* event, const int timeout_ms) {
    constexpr int escape_sequence_wait_us = 25'000;
    const int result = tb_peek_event(event, timeout_ms);
    // A sequence split mid-way needs its next chunk, not an error. For a split
    // UTF-8 character, termbox reports a plain error and keeps its first bytes.
    // At the end of the input it reports the same error, but keeps nothing.
    if (result == TB_ERR_NEED_MORE || (result == TB_ERR && global.in.len != 0)) return TB_ERR_NO_EVENT;
    const bool lone_escape = result == TB_OK && event->type == TB_EVENT_KEY && event->key == TB_KEY_ESC &&
                             event->mod == 0 && global.in.len == 0;
    if (!lone_escape) return result;

    // Not poll(): on macOS it reports /dev/tty as ready right away, and the
    // read below would then hold the Escape key back until the next key press.
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(global.rfd, &readable);
    timeval timeout{.tv_sec = 0, .tv_usec = escape_sequence_wait_us};
    if (select(global.rfd + 1, &readable, nullptr, nullptr, &timeout) <= 0) return TB_OK;
    std::array<char, TB_OPT_READ_BUF> buffer{};
    const ssize_t read_size = read(global.rfd, buffer.data(), buffer.size());
    if (read_size <= 0) return TB_OK;

    bytebuf_nputs(&global.in, "\x1b", 1);
    bytebuf_nputs(&global.in, buffer.data(), static_cast<std::size_t>(read_size));
    *event = {};
    const int extracted = extract_event(event);
    return extracted == TB_OK ? TB_OK : TB_ERR_NO_EVENT;
}

}  // namespace microcodex::terminal
