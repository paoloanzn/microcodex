// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/styled_text.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::ui {

std::pair<std::uint32_t, std::size_t> decodeCodepoint(const std::string_view text, const std::size_t offset) {
    if (offset >= text.size()) {
        return {0, 0};
    }

    const int requested = tb_utf8_char_length(text[offset]);
    if (requested <= 0 || offset + static_cast<std::size_t>(requested) > text.size()) {
        return {0xfffd, 1};
    }

    std::array<char, 7> utf8{};
    text.copy(utf8.data(), static_cast<std::size_t>(requested), offset);
    std::uint32_t codepoint = 0xfffd;
    const int decoded = tb_utf8_char_to_unicode(&codepoint, utf8.data());
    if (decoded <= 0) {
        return {0xfffd, 1};
    }
    return {codepoint, static_cast<std::size_t>(decoded)};
}

int textWidth(const std::string_view text) {
    int width = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            break;
        }
        width += std::max(0, tb_wcwidth(codepoint));
        offset += length;
    }
    return width;
}

void appendSpan(StyledLine& line, const std::string_view text, const uintattr_t foreground) {
    if (text.empty()) {
        return;
    }
    if (!line.spans.empty() && line.spans.back().foreground == foreground) {
        line.spans.back().text.append(text);
    } else {
        line.spans.push_back({std::string(text), foreground});
    }
}

StyledLine lineWithPrefix(const std::initializer_list<StyledSpan> prefix, const uintattr_t background,
                          const bool fill_background) {
    StyledLine line{.background = background, .fill_background = fill_background};
    for (const StyledSpan& span : prefix) {
        appendSpan(line, span.text, span.foreground);
    }
    return line;
}

void appendLines(std::vector<StyledLine>& destination, std::vector<StyledLine> source) {
    for (StyledLine& line : source) destination.push_back(std::move(line));
}

namespace {

// Tab stops are every four columns.
constexpr int tab_width = 4;

// Builds wrapped lines one codepoint at a time. Each new line starts from a
// prefix template, and wrapping happens only once the line holds content
// beyond that prefix.
class SpanWrapper {
public:
    SpanWrapper(const StyledLine& first_line, const int width, const StyledLine& continuation_template)
        : width_(std::max(1, width)), continuation_template_(continuation_template) {
        startLine(first_line);
    }

    void appendText(std::string_view text, const uintattr_t foreground) {
        while (!text.empty()) {
            auto [codepoint, length] = decodeCodepoint(text, 0);
            appendCodepoint(codepoint, foreground);
            text.remove_prefix(length);
        }
    }

    // The same for one whole text, with the caret's place in it.
    void appendText(const std::string_view text, const uintattr_t foreground, Caret& caret) {
        const std::size_t offset = std::min(caret.offset, text.size());
        appendText(text.substr(0, offset), foreground);
        const auto place = [&] {
            caret.line = result_.size() - 1;
            caret.column = std::min(column_, width_ - 1);
        };
        place();
        if (offset == text.size()) return;
        // A caret before a character that wraps belongs on the wrapped line,
        // not beyond the right edge of the previous one.
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (wraps(codepoint)) {
            startLine(continuation_template_);
            place();
        }
        appendText(text.substr(offset), foreground);
    }

    std::vector<StyledLine> finish() && { return std::move(result_); }

private:
    void startLine(const StyledLine& prefix) {
        result_.push_back(prefix);
        column_ = 0;
        for (const StyledSpan& span : prefix.spans) {
            column_ += textWidth(span.text);
        }
        content_start_ = column_;
    }

    void appendTab(const uintattr_t foreground) {
        const int spaces = tab_width - (column_ % tab_width);
        for (int index = 0; index < spaces; ++index) {
            if (column_ >= width_ && column_ > content_start_) {
                startLine(continuation_template_);
            }
            appendSpan(result_.back(), " ", foreground);
            ++column_;
        }
    }

    // Whether a printed character does not fit on the line any more.
    [[nodiscard]] bool wraps(const std::uint32_t codepoint) const {
        if (codepoint == '\r' || codepoint == '\n' || codepoint == '\t') return false;
        // An unprintable character shows as a replacement one column wide.
        const int width = tb_wcwidth(codepoint) < 0 ? 1 : tb_wcwidth(codepoint);
        return width > 0 && column_ + width > width_ && column_ > content_start_;
    }

    void appendCodepoint(std::uint32_t codepoint, const uintattr_t foreground) {
        if (codepoint == '\r') {
            return;
        }
        if (codepoint == '\n') {
            startLine(continuation_template_);
            return;
        }
        if (codepoint == '\t') {
            appendTab(foreground);
            return;
        }

        if (wraps(codepoint)) startLine(continuation_template_);
        int codepoint_width = tb_wcwidth(codepoint);
        if (codepoint_width < 0) {
            codepoint = 0xfffd;
            codepoint_width = 1;
        }

        std::array<char, 7> utf8{};
        const int encoded = tb_utf8_unicode_to_char(utf8.data(), codepoint);
        if (encoded > 0) {
            appendSpan(result_.back(), std::string_view(utf8.data(), static_cast<std::size_t>(encoded)), foreground);
        }
        column_ += std::max(0, codepoint_width);
    }

    int width_;
    const StyledLine& continuation_template_;
    std::vector<StyledLine> result_;
    int column_ = 0;
    int content_start_ = 0;
};

}  // namespace

std::vector<StyledLine> wrapStyledSpans(const std::span<const StyledSpan> spans, const int requested_width,
                                        const StyledLine& first_template, const StyledLine& continuation_template) {
    SpanWrapper wrapper(first_template, requested_width, continuation_template);
    for (const StyledSpan& span : spans) {
        wrapper.appendText(span.text, span.foreground);
    }
    return std::move(wrapper).finish();
}

std::vector<StyledLine> wrapStyledText(const std::string_view text, const int width, const StyledLine& first_template,
                                       const StyledLine& continuation_template, const uintattr_t foreground,
                                       Caret* const caret) {
    SpanWrapper wrapper(first_template, width, continuation_template);
    if (caret != nullptr) {
        wrapper.appendText(text, foreground, *caret);
    } else {
        wrapper.appendText(text, foreground);
    }
    return std::move(wrapper).finish();
}

}  // namespace microcodex::ui

MICROCODEX_SIZE_END
