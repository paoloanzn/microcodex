// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app/terminal/styled_text.h"
#include "libmicrocodex/microcodex.h"

namespace microcodex {

enum class EntryKind : std::uint8_t {
    User,
    Assistant,
    Tool,
    Error,
    Notice,
};

struct MarkdownRenderCache {
    // Assistant text is append-only, so its byte length is a sufficient
    // revision key. Width changes naturally invalidate resize layout.
    std::vector<ui::StyledLine> lines;
    std::size_t source_size = 0;
    int width = -1;
};

// A copy of a microcodex_edit, with a number for each line.
struct ShownLine {
    std::size_t number;
    // Starts with '-', '+' or ' '.
    std::string text;
};

struct ShownEdit {
    explicit ShownEdit(const microcodex_edit& edit);

    std::string path;
    std::vector<std::vector<ShownLine>> hunks;
};

struct UiEntry {
    EntryKind kind;
    std::string turn_id;
    std::string call_id;
    // The tool's name; `text` holds its arguments.
    std::string title;
    std::string text;
    std::string output;
    MarkdownRenderCache markdown_cache;
    bool finished = true;
    bool succeeded = true;
    std::shared_ptr<const ShownEdit> edit;
};

// The entries on screen and above it, oldest first. Every change to an
// entry's text goes through here, so the byte count that bounds the
// transcript stays right.
class Transcript {
public:
    [[nodiscard]] const std::deque<UiEntry>& entries() const { return entries_; }
    // For the render caches, which are not counted.
    [[nodiscard]] std::deque<UiEntry>& entries() { return entries_; }

    void add(UiEntry entry);

    // Adds streamed text to the turn's unfinished answer, or starts one.
    void appendAnswer(const std::string& turn_id, std::string_view text);
    UiEntry* findTool(std::string_view call_id);
    void finishTool(UiEntry& entry, std::string output, std::shared_ptr<const ShownEdit> edit, bool succeeded);
    void finishAnswers(std::string_view turn_id);

    // Drops the oldest entries above the limit. Returns whether it did, which
    // renumbers every line after them.
    bool trim();

    void clear() {
        entries_.clear();
        bytes_ = 0;
    }

private:
    std::deque<UiEntry> entries_;
    std::size_t bytes_ = 0;
};

// The transcript as terminal lines, `width` columns wide. Long tool output is
// shortened unless `show_full_output` is set.
std::vector<ui::StyledLine> transcriptLines(Transcript& transcript, int width, bool show_full_output);

}  // namespace microcodex
