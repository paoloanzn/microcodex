// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/edit.h"

#include <fcntl.h>
#include <sys/file.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/read.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t maximum_edit_size = static_cast<std::size_t>(-1);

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

EditHunk makeHunk(const EditLines& lines, const ChangedRange& range) {
    EditHunk hunk{.old_start = range.old_first + 1, .new_start = range.new_first + 1, .lines = {}};
    const auto add = [&hunk](const char marker, const std::vector<Line>& from, const std::size_t first,
                             const std::size_t last) {
        for (std::size_t index = first; index < std::min(last, from.size()); ++index) {
            hunk.lines.push_back(concat({{&marker, 1}, from[index].text}));
        }
    };
    if (range.new_first != 0) add(' ', lines.new_lines, range.new_first - 1, range.new_first);
    add('-', lines.old_lines, range.old_first, range.old_last);
    add('+', lines.new_lines, range.new_first, range.new_last);
    add(' ', lines.new_lines, range.new_last, range.new_last + 1);
    return hunk;
}

std::vector<EditHunk> makeHunks(const std::string& before, const std::string& after,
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

    std::vector<EditHunk> hunks;
    hunks.reserve(ranges.size());
    for (const ChangedRange& range : ranges) {
        hunks.push_back(makeHunk(lines, range));
    }
    return hunks;
}

}  // namespace

std::expected<EditResult, std::string> edit(const std::string& path, const std::string_view old_content,
                                            const std::string_view new_content, const bool replace_all) {
    if (!io::canOpen(path)) return std::unexpected("File not found");
    if (old_content.empty()) return std::unexpected("Content to replace cannot be empty");
    // Keeps out other edits of the file until this one is written. They can come
    // from a parallel call, or from a sub-agent, which is another process. A file
    // system without locks still allows the edit.
    const io::File lock(path, O_RDWR);
    while (lock && ::flock(lock.get(), LOCK_EX) != 0 && errno == EINTR) {}
    TRY(file_content, read(path, 0, maximum_edit_size));

    std::size_t match = file_content.find(old_content);
    if (match == std::string::npos) return std::unexpected("Content not found");
    if (!replace_all && file_content.find(old_content, match + old_content.size()) != std::string::npos) {
        return std::unexpected("Content occurs more than once; use replace_all to replace every occurrence");
    }

    // Build the result from left to right. Besides being easier to follow
    // than offset-adjusted replacements, this records each new position for
    // the compact UI diff.
    std::string content;
    content.reserve(file_content.size());
    std::vector<std::pair<std::size_t, std::size_t>> positions;
    std::size_t cursor = 0;
    while (match != std::string::npos) {
        content.append(file_content, cursor, match - cursor);
        positions.emplace_back(match, content.size());
        content.append(new_content);
        cursor = match + old_content.size();
        if (!replace_all) break;
        match = file_content.find(old_content, cursor);
    }
    content.append(std::string_view(file_content).substr(cursor));

    std::vector<EditHunk> hunks = makeHunks(file_content, content, positions,
                                            {.old_length = old_content.size(), .new_length = new_content.size()});

    TRY_VOID(io::writeFile(path, content));
    return EditResult{.path = path, .hunks = std::move(hunks)};
}

namespace builtin {
namespace {

constexpr std::array edit_parameters{text("path"), text("old_content"), text("new_content"),
                                     optionalFlag("replace_all")};

Result editFile(const std::string& path, const std::string_view old_content, const std::string_view new_content,
                const bool replace_all) {
    TRY(result, edit(path, old_content, new_content, replace_all));
    return ToolResult{.output = "Edited " + path, .edit = std::make_shared<EditResult>(std::move(result))};
}

}  // namespace

constexpr Definition edit_tool{
    .description = "Replace exact text in an existing file. replace_all defaults to false when omitted.",
    .parameters = schema<edit_parameters>,
    .execute = execute<editFile, edit_parameters>,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
