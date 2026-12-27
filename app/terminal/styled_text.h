// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

// termbox2 defines the attribute type used by rendered spans. Keep this include
// before standard headers so its POSIX feature-test macros take effect.
#include <termbox2.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace microcodex::ui {

// Codex uses a low-contrast surface for user messages and the composer.
// Indexed colors preserve that look without increasing termbox's per-cell
// attribute size from 16 to 32 bits just for true color.
inline constexpr uintattr_t surface_background = 236;
inline constexpr uintattr_t muted_foreground = 245;
inline constexpr uintattr_t success_foreground = 10;
inline constexpr uintattr_t error_foreground = 9;
inline constexpr uintattr_t pending_foreground = 11;

struct StyledSpan {
    std::string text;
    uintattr_t foreground = TB_DEFAULT;
};

struct StyledLine {
    std::vector<StyledSpan> spans;
    uintattr_t background = TB_DEFAULT;
    bool fill_background = false;
};

std::pair<std::uint32_t, std::size_t> decodeCodepoint(std::string_view text, std::size_t offset);
int textWidth(std::string_view text);

// Adjacent spans with the same style are combined. This keeps terminal
// drawing and wrapping cheap when a parser emits many small text pieces.
void appendSpan(StyledLine& line, std::string_view text, uintattr_t foreground = TB_DEFAULT);

StyledLine lineWithPrefix(std::initializer_list<StyledSpan> prefix, uintattr_t background = TB_DEFAULT,
                          bool fill_background = false);

// Moves the lines to the end of `destination`.
void appendLines(std::vector<StyledLine>& destination, std::vector<StyledLine> source);

// Where a byte offset of the text ends up when it is wrapped.
struct Caret {
    std::size_t offset = 0;
    std::size_t line = 0;
    int column = 0;
};

// Wrap styled text while preserving each span's color and attributes.
// Prefix templates describe the first and continuation line indentation. A
// `caret` gets its line and column filled in.
std::vector<StyledLine> wrapStyledSpans(std::span<const StyledSpan> spans, int width, const StyledLine& first_template,
                                        const StyledLine& continuation_template);

std::vector<StyledLine> wrapStyledText(std::string_view text, int width, const StyledLine& first_template,
                                       const StyledLine& continuation_template, uintattr_t foreground = TB_DEFAULT,
                                       Caret* caret = nullptr);

}  // namespace microcodex::ui
