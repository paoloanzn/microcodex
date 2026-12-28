// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/composer.h"

#include <termbox2.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/terminal/styled_text.h"
#include "app/terminal/termbox.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::ui {

namespace {

constexpr std::size_t large_paste_character_threshold = 1000;

std::size_t nextUtf8(const std::string_view text, const std::size_t offset) {
    if (offset >= text.size()) {
        return text.size();
    }
    std::size_t next = offset + 1;
    while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80) {
        ++next;
    }
    return next;
}

bool isWordCodepoint(const std::uint32_t codepoint) {
    return (codepoint >= 'a' && codepoint <= 'z') || (codepoint >= 'A' && codepoint <= 'Z') ||
           (codepoint >= '0' && codepoint <= '9') || codepoint == '_' || codepoint >= 0x80;
}

bool isWordAt(const std::string_view text, const std::size_t offset) {
    return offset < text.size() && isWordCodepoint(decodeCodepoint(text, offset).first);
}

std::size_t previousWord(const std::string_view text, std::size_t offset) {
    while (offset > 0) {
        const std::size_t previous = previousUtf8(text, offset);
        if (isWordAt(text, previous)) {
            break;
        }
        offset = previous;
    }
    while (offset > 0) {
        const std::size_t previous = previousUtf8(text, offset);
        if (!isWordAt(text, previous)) {
            break;
        }
        offset = previous;
    }
    return offset;
}

std::size_t nextWord(const std::string_view text, std::size_t offset) {
    if (isWordAt(text, offset)) {
        while (offset < text.size() && isWordAt(text, offset)) {
            offset = nextUtf8(text, offset);
        }
        return offset;
    }
    while (offset < text.size() && !isWordAt(text, offset)) {
        offset = nextUtf8(text, offset);
    }
    while (offset < text.size() && isWordAt(text, offset)) {
        offset = nextUtf8(text, offset);
    }
    return offset;
}

std::size_t lineStart(const std::string_view text, const std::size_t offset) {
    if (offset == 0) {
        return 0;
    }
    const std::size_t newline = text.rfind('\n', offset - 1);
    return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t lineEnd(const std::string_view text, const std::size_t offset) {
    const std::size_t newline = text.find('\n', offset);
    return newline == std::string_view::npos ? text.size() : newline;
}

int visualColumn(const std::string_view text, const std::size_t start, const std::size_t end) {
    int column = 0;
    for (std::size_t offset = start; offset < end;) {
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            break;
        }
        if (codepoint == '\t') {
            column += 4 - (column % 4);
        } else if (codepoint != '\r' && codepoint != '\n') {
            column += std::max(0, tb_wcwidth(codepoint));
        }
        offset += length;
    }
    return column;
}

std::size_t offsetAtVisualColumn(const std::string_view text, const std::size_t start, const std::size_t end,
                                 const int target_column) {
    int column = 0;
    std::size_t offset = start;
    while (offset < end) {
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            break;
        }
        int width = 0;
        if (codepoint == '\t') {
            width = 4 - (column % 4);
        } else if (codepoint != '\r' && codepoint != '\n') {
            width = std::max(0, tb_wcwidth(codepoint));
        }
        if (column + width > target_column) {
            break;
        }
        column += width;
        offset += length;
    }
    return offset;
}

enum class VerticalDirection : std::uint8_t {
    Up,
    Down,
};

std::size_t moveCursorVertically(const std::string_view text, const std::size_t cursor,
                                 const VerticalDirection direction) {
    const std::size_t current_start = lineStart(text, cursor);
    const std::size_t current_end = lineEnd(text, cursor);
    const int column = visualColumn(text, current_start, cursor);

    if (direction == VerticalDirection::Up) {
        if (current_start == 0) {
            return cursor;
        }
        const std::size_t previous_end = current_start - 1;
        const std::size_t previous_start = lineStart(text, previous_end);
        return offsetAtVisualColumn(text, previous_start, previous_end, column);
    }
    if (current_end == text.size()) {
        return cursor;
    }
    const std::size_t next_start = current_end + 1;
    const std::size_t next_end = lineEnd(text, next_start);
    return offsetAtVisualColumn(text, next_start, next_end, column);
}

bool isInvisiblePasteCodepoint(const std::uint32_t codepoint) {
    // Keep pasted control and format characters out of termbox's display
    // buffer. They remain in the pending paste and are restored on send.
    if ((codepoint < 0x20 && codepoint != '\r' && codepoint != '\n' && codepoint != '\t') ||
        (codepoint >= 0x7f && codepoint <= 0x9f)) {
        return true;
    }
    return codepoint == 0x00ad || codepoint == 0x061c || (codepoint >= 0x200b && codepoint <= 0x200f) ||
           (codepoint >= 0x202a && codepoint <= 0x202e) || (codepoint >= 0x2060 && codepoint <= 0x206f) ||
           codepoint == 0xfeff;
}

}  // namespace

bool needsSafeDisplay(const std::string_view text) {
    for (std::size_t offset = 0; offset < text.size();) {
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            return true;
        }
        if (isInvisiblePasteCodepoint(codepoint)) {
            return true;
        }
        offset += length;
    }
    return false;
}

void Composer::keepCursorOutsidePaste() {
    for (const auto& [placeholder, paste] : pending_pastes_) {
        const auto position = input_.find(placeholder);
        if (position != std::string::npos && cursor_ > position && cursor_ < position + placeholder.size()) {
            cursor_ = position + placeholder.size();
        }
    }
}

void Composer::eraseRange(std::size_t first, std::size_t last) {
    if (first == last) return;
    // A placeholder is one editable unit, including for word and line erases.
    bool expanded = true;
    while (expanded) {
        expanded = false;
        for (const auto& [placeholder, paste] : pending_pastes_) {
            const auto position = input_.find(placeholder);
            if (position != std::string::npos && first < position + placeholder.size() && last > position &&
                (first > position || last < position + placeholder.size())) {
                first = std::min(first, position);
                last = std::max(last, position + placeholder.size());
                expanded = true;
            }
        }
    }
    std::erase_if(pending_pastes_, [&](const auto& entry) {
        const auto position = input_.find(entry.first);
        return position != std::string::npos && first < position + entry.first.size() && last > position;
    });
    input_.erase(first, last - first);
    cursor_ = first;
}

void Composer::insertCodepoint(const std::uint32_t codepoint) {
    std::array<char, 7> utf8{};
    const int length = tb_utf8_unicode_to_char(utf8.data(), codepoint);
    if (length <= 0) {
        return;
    }
    insertText({utf8.data(), static_cast<std::size_t>(length)});
}

void Composer::insertText(const std::string_view text) {
    keepCursorOutsidePaste();
    input_.insert(cursor_, text);
    cursor_ += text.size();
}

void Composer::replaceBeforeCursor(const std::size_t first, const std::string_view text) {
    eraseRange(first, cursor_);
    insertText(text);
}

namespace {

// Copies a string of the library and frees it.
std::string takeString(char* string) {
    std::string copy = string == nullptr ? "" : string;
    microcodex_string_free(string);
    return copy;
}

}  // namespace

std::string shortenImages(const std::string& message, Labels* tags) {
    const auto add = [](void* labels, const microcodex_attached_image* image) {
        if (labels != nullptr) static_cast<Labels*>(labels)->emplace_back(image->label, image->text);
    };
    return takeString(microcodex_shorten_images(message.c_str(), add, tags));
}

bool Composer::attachImage(const std::string& path, const std::size_t first) {
    std::string tag = takeString(microcodex_image(path.c_str(), images_ + 1, nullptr));
    if (tag.empty()) return false;
    ++images_;
    std::string label = shortenImages(tag);
    if (input_.contains(label)) return attachImage(path, first);
    replaceBeforeCursor(first, label);
    pending_pastes_.emplace_back(std::move(label), std::move(tag));
    return true;
}

namespace {

// The path that a terminal pastes for a file that is dropped on it: quoted,
// with backslashes, as a file:// URL, or as it is.
std::string pastedPath(std::string_view paste) {
    paste = trim(paste);
    if (paste.size() > 1 && (paste.front() == '\'' || paste.front() == '"') && paste.back() == paste.front()) {
        return std::string(paste.substr(1, paste.size() - 2));
    }
    constexpr std::string_view scheme = "file://";
    const bool url = paste.starts_with(scheme);
    if (url) paste.remove_prefix(scheme.size());
    std::string path;
    for (std::size_t index = 0; index < paste.size(); ++index) {
        if (url && paste[index] == '%' && index + 2 < paste.size()) {
            path += static_cast<char>((hexDigit(paste[index + 1]) * 16) + hexDigit(paste[index + 2]));
            index += 2;
            continue;
        }
        if (paste[index] == '\\' && index + 1 < paste.size()) ++index;
        path += paste[index];
    }
    return path;
}

}  // namespace

void Composer::insertPaste() {
    if (attachImage(pastedPath(paste_), cursor_)) {
        paste_.clear();
        return;
    }
    for (std::size_t position = paste_.find('\r'); position != std::string::npos;
         position = paste_.find('\r', position)) {
        if (position + 1 < paste_.size() && paste_[position + 1] == '\n') {
            paste_.erase(position, 1);
        } else {
            paste_[position++] = '\n';
        }
    }
    const auto character_count = static_cast<std::size_t>(
        std::ranges::count_if(paste_, [](const unsigned char byte) { return (byte & 0xc0) != 0x80; }));
    std::string displayed;
    if (character_count > large_paste_character_threshold || needsSafeDisplay(paste_)) {
        const std::string base = concat({"[Pasted Content ", std::to_string(character_count), " chars]"});
        displayed = base;
        for (std::size_t number = 2; input_.contains(displayed); ++number) {
            displayed = concat({base, " #", std::to_string(number)});
        }
        pending_pastes_.emplace_back(displayed, std::move(paste_));
    } else {
        displayed = std::move(paste_);
    }
    insertText(displayed);
    paste_.clear();
}

void Composer::appendPastedKey(const tb_event& event) {
    if (event.key == TB_KEY_ENTER) {
        paste_ += '\r';
    } else if (event.key == TB_KEY_CTRL_J) {
        paste_ += '\n';
    } else if (event.key == TB_KEY_TAB) {
        paste_ += '\t';
    } else if (event.ch != 0) {
        std::array<char, 7> utf8{};
        const int length = tb_utf8_unicode_to_char(utf8.data(), event.ch);
        if (length > 0) {
            paste_.append(utf8.data(), static_cast<std::size_t>(length));
        }
    }
}

// The composer text with each paste label replaced by its pasted text.
std::string Composer::message() const {
    std::string message = input_;
    for (const auto& [placeholder, paste] : pending_pastes_) {
        const std::size_t position = message.find(placeholder);
        if (position != std::string::npos) {
            message.replace(position, placeholder.size(), paste);
        }
    }
    return message;
}

void Composer::setText(const std::string& text) {
    pending_pastes_.clear();
    input_ = shortenImages(text, &pending_pastes_);
    cursor_ = input_.size();
}

void Composer::clear() {
    input_.clear();
    pending_pastes_.clear();
    cursor_ = 0;
}

bool Composer::handlePaste(const tb_event& event) {
    if (event.type == terminal::paste_start_event) {
        paste_.clear();
        pasting_ = true;
    } else if (event.type == terminal::paste_end_event) {
        if (pasting_) insertPaste();
        pasting_ = false;
    } else if (pasting_ && event.type == TB_EVENT_KEY) {
        appendPastedKey(event);
    } else {
        return false;
    }
    return true;
}

bool Composer::moveCursor(const tb_event& event) {
    const bool alt = (event.mod & TB_MOD_ALT) != 0;
    const bool word_jump = (event.mod & (TB_MOD_ALT | TB_MOD_CTRL)) != 0;
    // Many terminals send option-left and option-right as Escape then b/f.
    if (event.key == TB_KEY_CTRL_A || (alt && event.key == TB_KEY_ARROW_UP)) {
        cursor_ = lineStart(input_, cursor_);
    } else if (event.key == TB_KEY_CTRL_E || (alt && event.key == TB_KEY_ARROW_DOWN)) {
        cursor_ = lineEnd(input_, cursor_);
    } else if (alt && (event.ch == 'b' || event.ch == 'B')) {
        cursor_ = previousWord(input_, cursor_);
    } else if (alt && (event.ch == 'f' || event.ch == 'F')) {
        cursor_ = nextWord(input_, cursor_);
    } else if (event.key == TB_KEY_ARROW_LEFT) {
        cursor_ = word_jump ? previousWord(input_, cursor_) : previousUtf8(input_, cursor_);
    } else if (event.key == TB_KEY_ARROW_RIGHT) {
        cursor_ = word_jump ? nextWord(input_, cursor_) : nextUtf8(input_, cursor_);
    } else if (event.key == TB_KEY_HOME) {
        cursor_ = 0;
    } else if (event.key == TB_KEY_END) {
        cursor_ = input_.size();
    } else if (event.key == TB_KEY_ARROW_UP || event.key == TB_KEY_ARROW_DOWN) {
        const auto direction = event.key == TB_KEY_ARROW_UP ? VerticalDirection::Up : VerticalDirection::Down;
        cursor_ = moveCursorVertically(input_, cursor_, direction);
    } else {
        return false;
    }
    return true;
}

bool Composer::handleKey(const tb_event& event) {
    if (moveCursor(event)) return true;
    switch (event.key) {
        case TB_KEY_CTRL_U: eraseRange(0, cursor_); break;
        case TB_KEY_CTRL_K: eraseRange(cursor_, input_.size()); break;
        case TB_KEY_CTRL_J: insertCodepoint('\n'); break;
        case TB_KEY_BACKSPACE:
        case TB_KEY_BACKSPACE2:
            eraseRange((event.mod & TB_MOD_ALT) != 0 ? previousWord(input_, cursor_) : previousUtf8(input_, cursor_),
                       cursor_);
            break;
        case TB_KEY_CTRL_D:
        case TB_KEY_DELETE: eraseRange(cursor_, nextUtf8(input_, cursor_)); break;
        default:
            if (event.ch == 0 || tb_iswprint(event.ch) == 0) return false;
            insertCodepoint(event.ch);
    }
    return true;
}

}  // namespace microcodex::ui

MICROCODEX_SIZE_END
