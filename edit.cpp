// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "edit.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "builtin-tool.h"
#include "io.h"
#include "read.h"
#include "size-policy.h"
#include "tool.h"

MICROCODEX_SIZE_BEGIN

namespace {

constexpr std::size_t maximum_edit_size = static_cast<std::size_t>(-1);

bool doesFileExist(const std::string& path) { return microcodex::io::canOpen(path); }

struct Line {
    std::size_t begin;
    std::size_t end;
    std::string_view text;
};

std::vector<Line> splitLines(const std::string& text) {
    std::vector<Line> lines;
    for (std::size_t begin = 0; begin < text.size();) {
        const std::size_t newline = text.find('\n', begin);
        const std::size_t text_end = newline == std::string::npos ? text.size() : newline;
        const std::size_t end = newline == std::string::npos ? text.size() : newline + 1;
        std::string_view line = std::string_view(text).substr(begin, text_end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.push_back({begin, end, line});
        begin = end;
    }
    return lines;
}

std::pair<std::size_t, std::size_t> overlappingLines(const std::vector<Line>& lines, const std::size_t begin,
                                                     const std::size_t end) {
    std::size_t first = 0;
    while (first < lines.size() && lines[first].end <= begin) {
        ++first;
    }
    std::size_t last = first;
    while (last < lines.size() && lines[last].begin < end) {
        ++last;
    }
    return {first, last};
}

std::size_t insertionLine(const std::vector<Line>& lines, const std::size_t position) {
    std::size_t index = 0;
    while (index < lines.size() && lines[index].end <= position) {
        ++index;
    }
    return index;
}

struct ChangedRange {
    std::size_t old_first;
    std::size_t old_last;
    std::size_t new_first;
    std::size_t new_last;
};

struct ReplacementLengths {
    std::size_t old_length;
    std::size_t new_length;
};

struct EditLines {
    std::vector<Line> old_lines;
    std::vector<Line> new_lines;
};

// Find the old and new lines touched by one replacement. position holds the
// replacement's offset in the old text and in the new text.
ChangedRange changedRange(const EditLines& lines, const std::pair<std::size_t, std::size_t>& position,
                          const ReplacementLengths lengths) {
    const auto& [old_begin, new_begin] = position;
    const std::size_t old_end = old_begin + lengths.old_length;
    const auto [old_first, old_last] = overlappingLines(lines.old_lines, old_begin, old_end);

    if (lengths.new_length != 0) {
        const auto [new_first, new_last] = overlappingLines(lines.new_lines, new_begin, new_begin + lengths.new_length);
        return {.old_first = old_first, .old_last = old_last, .new_first = new_first, .new_last = new_last};
    }

    std::size_t new_first = insertionLine(lines.new_lines, new_begin);
    std::size_t new_last = new_first;

    // Removing complete lines needs no added line. A partial-line
    // removal changes the remaining line, so show that new line.
    const bool removes_complete_lines = old_first < old_last && old_begin == lines.old_lines[old_first].begin &&
                                        old_end == lines.old_lines[old_last - 1].end;
    if (!removes_complete_lines && !lines.new_lines.empty()) {
        if (new_first == lines.new_lines.size()) {
            new_first = lines.new_lines.size() - 1;
        }
        new_last = new_first + 1;
    }
    return {.old_first = old_first, .old_last = old_last, .new_first = new_first, .new_last = new_last};
}

microcodex::EditHunk makeHunk(const EditLines& lines, const ChangedRange& range) {
    const std::vector<Line>& new_lines = lines.new_lines;
    microcodex::EditHunk hunk{
        .old_start = range.old_first + 1,
        .new_start = range.new_first + 1,
        .context_before =
            range.new_first == 0 ? std::nullopt : std::optional<std::string>(new_lines[range.new_first - 1].text),
        .removed_lines = {},
        .added_lines = {},
        .context_after = range.new_last < new_lines.size() ? std::optional<std::string>(new_lines[range.new_last].text)
                                                           : std::nullopt,
    };
    for (std::size_t index = range.old_first; index < range.old_last; ++index) {
        hunk.removed_lines.emplace_back(lines.old_lines[index].text);
    }
    for (std::size_t index = range.new_first; index < range.new_last; ++index) {
        hunk.added_lines.emplace_back(new_lines[index].text);
    }
    return hunk;
}

std::vector<microcodex::EditHunk> makeHunks(const std::string& before, const std::string& after,
                                            const std::vector<std::pair<std::size_t, std::size_t>>& positions,
                                            const ReplacementLengths lengths) {
    if (before == after) {
        return {};
    }

    const EditLines lines{.old_lines = splitLines(before), .new_lines = splitLines(after)};
    std::vector<ChangedRange> ranges;

    for (const auto& position : positions) {
        const ChangedRange range = changedRange(lines, position, lengths);
        if (!ranges.empty() && range.old_first <= ranges.back().old_last && range.new_first <= ranges.back().new_last) {
            ranges.back().old_last = std::max(ranges.back().old_last, range.old_last);
            ranges.back().new_last = std::max(ranges.back().new_last, range.new_last);
        } else {
            ranges.push_back(range);
        }
    }

    std::vector<microcodex::EditHunk> hunks;
    hunks.reserve(ranges.size());
    for (const ChangedRange& range : ranges) {
        hunks.push_back(makeHunk(lines, range));
    }
    return hunks;
}

}  // namespace

namespace microcodex {

std::expected<EditResult, std::string> edit(const std::string& path, const std::string_view old_content,
                                            const std::string_view new_content, const bool replace_all) {
    if (!doesFileExist(path)) {
        return std::unexpected("File not found");
    }

    if (old_content.empty()) {
        return std::unexpected("Content to replace cannot be empty");
    }

    std::expected<std::string, std::string> file_content = read(path, 0, maximum_edit_size);
    if (!file_content) {
        return std::unexpected(file_content.error());
    }

    std::size_t match = file_content->find(old_content);
    if (match == std::string::npos) {
        return std::unexpected("Content not found");
    }
    if (!replace_all && file_content->find(old_content, match + old_content.size()) != std::string::npos) {
        return std::unexpected("Content occurs more than once; use replace_all to replace every occurrence");
    }

    // Build the result from left to right. Besides being easier to follow
    // than offset-adjusted replacements, this records each new position for
    // the compact UI diff.
    std::string content;
    content.reserve(file_content->size());
    std::vector<std::pair<std::size_t, std::size_t>> positions;
    std::size_t cursor = 0;
    while (match != std::string::npos) {
        content.append(*file_content, cursor, match - cursor);
        positions.emplace_back(match, content.size());
        content.append(new_content);
        cursor = match + old_content.size();
        if (!replace_all) break;
        match = file_content->find(old_content, cursor);
    }
    content.append(std::string_view(*file_content).substr(cursor));

    std::vector<EditHunk> hunks = makeHunks(*file_content, content, positions,
                                            {.old_length = old_content.size(), .new_length = new_content.size()});

    const io::WriteStatus written = io::writeAll(path, content);
    if (written == io::WriteStatus::OpenFailed) {
        return std::unexpected("Could not create file");
    }
    if (written == io::WriteStatus::WriteFailed) {
        return std::unexpected("Failed to write to file");
    }

    return EditResult{.path = path, .hunks = std::move(hunks)};
}

namespace builtin {
namespace {

Result executeEdit(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto path = arguments.string("path");
    auto old_content = arguments.string("old_content");
    auto new_content = arguments.string("new_content");
    auto replace_all = arguments.boolean("replace_all", false);
    if (!path || !old_content || !new_content || !replace_all) {
        if (!path) return std::unexpected(path.error());
        if (!old_content) return std::unexpected(old_content.error());
        if (!new_content) return std::unexpected(new_content.error());
        return std::unexpected(replace_all.error());
    }
    if (stop_token.stop_requested()) {
        return std::unexpected("Tool execution interrupted");
    }
    auto result = edit(*path, *old_content, *new_content, *replace_all);
    if (!result) {
        return std::unexpected(result.error());
    }
    return ToolResult{
        .output = "Edited " + *path,
        .edit = std::make_shared<EditResult>(std::move(*result)),
    };
}

}  // namespace

constexpr Definition edit_tool{
    .description = "Replace exact text in an existing file. replace_all defaults to false when omitted.",
    .parameters =
        R"({"type":"object","properties":{"path":{"type":"string"},"old_content":{"type":"string"},"new_content":{"type":"string"},"replace_all":{"type":"boolean","default":false}},"required":["path","old_content","new_content"],"additionalProperties":false})",
    .execute = executeEdit,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
