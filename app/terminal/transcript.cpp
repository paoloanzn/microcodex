// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/transcript.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/terminal/markdown.h"
#include "app/terminal/shell_highlight.h"
#include "app/terminal/styled_text.h"
#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/ask_user_question.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/edit.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using ui::appendLines;
using ui::appendSpan;
using ui::error_foreground;
using ui::highlightShell;
using ui::lineWithPrefix;
using ui::muted_foreground;
using ui::renderMarkdown;
using ui::StyledLine;
using ui::StyledSpan;
using ui::success_foreground;
using ui::surface_background;
using ui::wrapStyledSpans;
using ui::wrapStyledText;

constexpr std::size_t maximum_transcript_bytes = std::size_t{512} * 1024;
constexpr std::size_t maximum_collapsed_tool_output_rows = 5;
constexpr uintattr_t faint_foreground = 240;
constexpr uintattr_t added_background = 22;
constexpr uintattr_t removed_background = 52;

std::size_t editBytes(const std::shared_ptr<const EditResult>& edit) {
    if (!edit) return 0;
    std::size_t bytes = edit->path.size();
    for (const EditHunk& hunk : edit->hunks) {
        if (hunk.context_before) bytes += hunk.context_before->size();
        if (hunk.context_after) bytes += hunk.context_after->size();
        for (const std::string& line : hunk.removed_lines) bytes += line.size();
        for (const std::string& line : hunk.added_lines) bytes += line.size();
    }
    return bytes;
}

std::size_t entryBytes(const UiEntry& entry) {
    return entry.turn_id.size() + entry.call_id.size() + entry.title.size() + entry.text.size() + entry.output.size() +
           editBytes(entry.edit);
}

std::vector<StyledLine> collapseToolOutput(std::vector<StyledLine> output_lines) {
    if (output_lines.size() <= maximum_collapsed_tool_output_rows) {
        return output_lines;
    }

    const std::size_t visible_rows = maximum_collapsed_tool_output_rows - 1;
    const std::size_t head_rows = visible_rows / 2;
    const std::size_t tail_rows = visible_rows - head_rows;
    const std::size_t omitted_rows = output_lines.size() - head_rows - tail_rows;

    std::vector<StyledLine> collapsed;
    collapsed.reserve(maximum_collapsed_tool_output_rows);
    for (std::size_t index = 0; index < head_rows; ++index) {
        collapsed.push_back(std::move(output_lines[index]));
    }

    StyledLine omission = lineWithPrefix({{.text = "    ", .foreground = faint_foreground}});
    appendSpan(omission, concat({"… +", std::to_string(omitted_rows), " lines (ctrl + t to view full output)"}),
               muted_foreground | TB_DIM);
    collapsed.push_back(std::move(omission));

    for (std::size_t index = output_lines.size() - tail_rows; index < output_lines.size(); ++index) {
        collapsed.push_back(std::move(output_lines[index]));
    }
    return collapsed;
}

std::string toolInvocation(const UiEntry& entry) {
    if (entry.text.empty()) {
        return entry.title;
    }
    if (entry.title == "ask_user_question") {
        if (auto questions = readUserQuestions(ToolArguments{entry.text})) {
            std::string asked = "Asked: ";
            for (const UserQuestion& question : *questions) {
                if (&question != &questions->front()) asked += " · ";
                asked += question.question;
            }
            return asked;
        }
    }
    return entry.title + '(' + entry.text + ')';
}

std::optional<std::string> bashCommand(const UiEntry& entry) {
    if (entry.title != "bash") {
        return std::nullopt;
    }
    auto command = ToolArguments(entry.text).string("command");
    if (!command) {
        return std::nullopt;
    }
    return std::move(*command);
}

struct DiffColors {
    uintattr_t foreground = TB_DEFAULT;
    uintattr_t background = TB_DEFAULT;
};

DiffColors diffColors(const char marker) {
    if (marker == '+') return {.foreground = success_foreground, .background = added_background};
    if (marker == '-') return {.foreground = error_foreground, .background = removed_background};
    return {};
}

// The highest line number an edit shows.
std::size_t lastLineNumber(const EditResult& edit) {
    std::size_t last = 1;
    for (const EditHunk& hunk : edit.hunks) {
        const std::size_t after = hunk.new_start + hunk.added_lines.size();
        if (!hunk.removed_lines.empty()) last = std::max(last, hunk.old_start + hunk.removed_lines.size() - 1);
        if (!hunk.added_lines.empty()) last = std::max(last, after - 1);
        if (hunk.context_after) last = std::max(last, after);
    }
    return last;
}

void appendEditLines(std::vector<StyledLine>& lines, const EditResult& edit, const int width) {
    std::size_t added = 0;
    std::size_t removed = 0;
    for (const EditHunk& hunk : edit.hunks) {
        added += hunk.added_lines.size();
        removed += hunk.removed_lines.size();
    }
    const StyledLine header = lineWithPrefix({
        {.text = "• ", .foreground = muted_foreground | TB_DIM},
        {.text = "Edited ", .foreground = TB_DEFAULT | TB_BOLD},
        {.text = edit.path + " ("},
        {.text = "+" + std::to_string(added), .foreground = success_foreground},
        {.text = " "},
        {.text = "-" + std::to_string(removed), .foreground = error_foreground},
        {.text = ")"},
    });
    appendLines(lines, wrapStyledSpans(header.spans, width, StyledLine{}, lineWithPrefix({{.text = "  "}})));

    const std::size_t number_width = std::to_string(lastLineNumber(edit)).size();
    // Adds one line of the diff: ' ' for context, '-' for removed, '+' for added.
    const auto add = [&](const char marker, const std::string_view text, const std::size_t line_number) {
        const auto [foreground, background] = diffColors(marker);
        const bool changed = marker != ' ';
        std::string number = std::to_string(line_number);
        number.insert(0, number_width - number.size(), ' ');
        const StyledLine first = lineWithPrefix({{.text = "    "},
                                                 {.text = number + " ", .foreground = muted_foreground | TB_DIM},
                                                 {.text = std::string(1, marker), .foreground = foreground}},
                                                background, changed);
        const StyledLine continuation =
            lineWithPrefix({{.text = std::string(4 + number_width + 2, ' ')}}, background, changed);
        appendLines(lines, wrapStyledText(text, width, first, continuation, foreground));
    };
    for (const EditHunk& hunk : edit.hunks) {
        if (&hunk != &edit.hunks.front()) {
            lines.push_back(lineWithPrefix({{.text = std::string(5 + number_width, ' ')},
                                            {.text = "⋮", .foreground = muted_foreground | TB_DIM}}));
        }
        std::size_t old_line = hunk.old_start;
        std::size_t new_line = hunk.new_start;
        if (hunk.context_before) add(' ', *hunk.context_before, new_line - 1);
        for (const std::string& text : hunk.removed_lines) add('-', text, old_line++);
        for (const std::string& text : hunk.added_lines) add('+', text, new_line++);
        if (hunk.context_after) add(' ', *hunk.context_after, new_line);
    }
}

uintattr_t toolBulletColor(const UiEntry& entry) {
    if (!entry.finished) return muted_foreground;
    return entry.succeeded ? success_foreground : error_foreground;
}

std::string_view toolVerb(const UiEntry& entry, const bool is_command) {
    if (!entry.finished) return "Running ";
    return is_command ? "Ran " : "Called ";
}

void appendToolLines(std::vector<StyledLine>& lines, const UiEntry& entry, const int width,
                     const bool show_full_output) {
    if (entry.finished && entry.succeeded && entry.edit) {
        appendEditLines(lines, *entry.edit, width);
        return;
    }
    const uintattr_t bullet_color = toolBulletColor(entry);
    const std::optional<std::string> command = bashCommand(entry);
    const std::string_view verb = toolVerb(entry, command.has_value());
    const StyledLine header = lineWithPrefix({
        {.text = "• ", .foreground = static_cast<uintattr_t>(bullet_color | TB_BOLD)},
        {.text = std::string(verb), .foreground = TB_DEFAULT | TB_BOLD},
    });
    const StyledLine continuation = lineWithPrefix({{.text = "  │ ", .foreground = faint_foreground}});
    if (command) {
        const std::vector<StyledSpan> highlighted = highlightShell(*command);
        appendLines(lines, wrapStyledSpans(highlighted, width, header, continuation));
    } else {
        appendLines(lines, wrapStyledText(toolInvocation(entry), width, header, continuation));
    }

    if (!entry.finished) {
        return;
    }
    const std::string_view output =
        entry.output.empty() ? std::string_view("(no output)") : std::string_view(entry.output);
    const StyledLine output_first = lineWithPrefix({{.text = "  └ ", .foreground = faint_foreground}});
    const StyledLine output_continuation = lineWithPrefix({{.text = "    ", .foreground = faint_foreground}});
    std::vector<StyledLine> output_lines =
        wrapStyledText(output, width, output_first, output_continuation, muted_foreground);
    if (!show_full_output) {
        output_lines = collapseToolOutput(std::move(output_lines));
    }
    appendLines(lines, std::move(output_lines));
}

void appendAssistantLines(std::vector<StyledLine>& lines, UiEntry& entry, const int width) {
    const int content_width = std::max(1, width - 2);
    MarkdownRenderCache& cache = entry.markdown_cache;
    if (cache.width != content_width || cache.source_size != entry.text.size()) {
        cache.lines = renderMarkdown(entry.text, content_width);
        cache.source_size = entry.text.size();
        cache.width = content_width;
    }

    bool first_content_line = true;
    for (const StyledLine& source : cache.lines) {
        if (source.spans.empty()) {
            lines.push_back(source);
            continue;
        }

        StyledLine line{.background = source.background, .fill_background = source.fill_background};
        appendSpan(line, first_content_line ? "• " : "  ", first_content_line ? muted_foreground | TB_DIM : TB_DEFAULT);
        first_content_line = false;
        for (const StyledSpan& span : source.spans) {
            appendSpan(line, span.text, span.foreground);
        }
        lines.push_back(std::move(line));
    }
}

// How a message that is plain text looks.
struct MessageStyle {
    std::string_view marker;
    uintattr_t marker_foreground;
    uintattr_t text_foreground = TB_DEFAULT;
    // A message with its own background also gets a blank row above and below.
    uintattr_t background = TB_DEFAULT;
};

void appendMessageLines(std::vector<StyledLine>& lines, const std::string_view text, const MessageStyle& style,
                        const int width) {
    const bool shaded = style.background != TB_DEFAULT;
    const StyledLine blank{.background = style.background, .fill_background = shaded};
    const StyledLine first = lineWithPrefix(
        {{.text = std::string(style.marker), .foreground = style.marker_foreground}}, style.background, shaded);
    const StyledLine continuation = lineWithPrefix({{.text = "  "}}, style.background, shaded);
    if (shaded) lines.push_back(blank);
    appendLines(lines, wrapStyledText(text, width, first, continuation, style.text_foreground));
    if (shaded) lines.push_back(blank);
}

}  // namespace

void Transcript::add(UiEntry entry) {
    bytes_ += entryBytes(entry);
    entries_.push_back(std::move(entry));
}

void Transcript::appendAnswer(const std::string& turn_id, const std::string_view text) {
    if (entries_.empty() || entries_.back().kind != EntryKind::Assistant || entries_.back().turn_id != turn_id ||
        entries_.back().finished) {
        add({.kind = EntryKind::Assistant, .turn_id = turn_id, .finished = false});
    }
    entries_.back().text += text;
    bytes_ += text.size();
}

UiEntry* Transcript::findTool(const std::string_view call_id) {
    for (UiEntry& entry : std::ranges::reverse_view(entries_)) {
        if (entry.kind == EntryKind::Tool && entry.call_id == call_id) return &entry;
    }
    return nullptr;
}

void Transcript::finishTool(UiEntry& entry, std::string output, std::shared_ptr<const EditResult> edit,
                            const bool succeeded) {
    bytes_ -= entry.output.size() + editBytes(entry.edit);
    entry.output = std::move(output);
    entry.edit = std::move(edit);
    bytes_ += entry.output.size() + editBytes(entry.edit);
    entry.finished = true;
    entry.succeeded = succeeded;
}

void Transcript::finishAnswers(const std::string_view turn_id) {
    for (UiEntry& entry : entries_) {
        if (entry.kind == EntryKind::Assistant && entry.turn_id == turn_id) entry.finished = true;
    }
}

bool Transcript::trim() {
    const std::size_t count = entries_.size();
    while (bytes_ > maximum_transcript_bytes && entries_.size() > 1) {
        bytes_ -= entryBytes(entries_.front());
        entries_.pop_front();
    }
    return entries_.size() != count;
}

std::vector<StyledLine> transcriptLines(Transcript& transcript, const int width, const bool show_full_output) {
    std::vector<StyledLine> lines;
    bool after_tool = false;
    for (UiEntry& entry : transcript.entries()) {
        const bool is_tool = entry.kind == EntryKind::Tool;
        // Tool output can be visually dense. Codex leaves a little
        // more air between consecutive calls than between other cells.
        if (after_tool && is_tool) lines.push_back({});
        after_tool = is_tool;
        switch (entry.kind) {
            case EntryKind::User:
                appendMessageLines(lines, shortenImageTags(entry.text),
                                   {.marker = "› ",
                                    .marker_foreground = TB_DEFAULT | TB_BOLD | TB_DIM,
                                    .background = surface_background},
                                   width);
                break;
            case EntryKind::Assistant: appendAssistantLines(lines, entry, width); break;
            case EntryKind::Tool: appendToolLines(lines, entry, width, show_full_output); break;
            case EntryKind::Error:
                appendMessageLines(lines, entry.text,
                                   {.marker = "✗ ",
                                    .marker_foreground = error_foreground | TB_BOLD,
                                    .text_foreground = error_foreground},
                                   width);
                break;
            case EntryKind::Notice:
                appendMessageLines(lines, entry.text,
                                   {.marker = "• ",
                                    .marker_foreground = muted_foreground | TB_DIM,
                                    .text_foreground = muted_foreground},
                                   width);
                break;
        }
        lines.push_back({});
    }
    if (!lines.empty()) lines.pop_back();
    return lines;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
