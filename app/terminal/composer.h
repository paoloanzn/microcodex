// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <termbox2.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace microcodex::ui {

// Whether the text has control or invisible characters, which must stay out of
// termbox's display buffer.
bool needsSafeDisplay(std::string_view text);

// Labels in a text, and what each stands for.
using Labels = std::vector<std::pair<std::string, std::string>>;

// A message with "[Image #1]" for each attached image. `tags` gets what the
// labels stand for.
std::string shortenImages(const std::string& message, Labels* tags = nullptr);

// Only the composer edits the display buffer, byte cursor and the hidden
// paste payloads. Rendering sees labels; submission sees the expanded text.
class Composer {
public:
    [[nodiscard]] std::string_view text() const { return input_; }
    [[nodiscard]] std::size_t cursor() const { return cursor_; }
    [[nodiscard]] std::string message() const;
    [[nodiscard]] bool empty() const { return input_.empty() && pending_pastes_.empty(); }
    void setText(const std::string& text);
    // Inserts text at the cursor, as if it was typed.
    void insertText(std::string_view text);
    // Replaces the text from `first` to the cursor.
    void replaceBeforeCursor(std::size_t first, std::string_view text);
    void clear();

    // Attaches an image file, shown as "[Image #1]" in place of the text from
    // `first` to the cursor. Returns false when it is not one.
    bool attachImage(const std::string& path, std::size_t first);

    // Bracketed paste takes precedence even over modal keyboard handlers.
    bool handlePaste(const tb_event& event);
    bool handleKey(const tb_event& event);

private:
    void keepCursorOutsidePaste();
    void eraseRange(std::size_t first, std::size_t last);
    void insertCodepoint(std::uint32_t codepoint);
    void appendPastedKey(const tb_event& event);
    void insertPaste();
    bool moveCursor(const tb_event& event);

    Labels pending_pastes_;
    std::string input_;
    std::string paste_;
    std::size_t cursor_ = 0;
    // Counts through the session, so that steering messages that the turn reads
    // together do not have two images of the same name.
    unsigned images_ = 0;
    bool pasting_ = false;
};

}  // namespace microcodex::ui
