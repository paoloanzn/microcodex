// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "ui.h"

#include <stdio.h>  // NOLINT(modernize-deprecated-headers): POSIX declares popen here.

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigaction here.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <exception>
#include <expected>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "agent.h"
#include "api.h"
#include "ask-user-question.h"
#include "bash.h"
#include "composer.h"
#include "concat.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "markdown.h"
#include "response-item.h"
#include "shell-highlight.h"
#include "size-policy.h"
#include "slash-command.h"
#include "styled-text.h"
#include "terminal.h"
#include "tool.h"
#include "turn-worker.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using ui::appendLines;
using ui::appendSpan;
using ui::decodeCodepoint;
using ui::highlightShell;
using ui::lineWithPrefix;
using ui::renderMarkdown;
using ui::StyledLine;
using ui::StyledSpan;
using ui::textWidth;
using ui::wrapStyledSpans;
using ui::wrapStyledText;

using detail::TurnWorker;
using detail::Work;

constexpr std::size_t maximum_transcript_bytes = std::size_t{512} * 1024;
constexpr std::size_t maximum_tool_preview_bytes = std::size_t{16} * 1024;
constexpr std::size_t maximum_collapsed_tool_output_rows = 5;
constexpr int animation_frame_milliseconds = 32;
constexpr int idle_poll_milliseconds = 250;
constexpr int maximum_prompt_rows = 6;
constexpr std::size_t maximum_overlay_rows = 10;

// Codex uses a low-contrast surface for user messages and the composer.
// Indexed colors preserve that look without increasing termbox's per-cell
// attribute size from 16 to 32 bits just for true color.
constexpr uintattr_t surface_background = 236;
constexpr uintattr_t muted_foreground = 245;
constexpr uintattr_t question_foreground = 117;
constexpr uintattr_t faint_foreground = 240;
constexpr uintattr_t success_foreground = 10;
constexpr uintattr_t error_foreground = 9;
constexpr uintattr_t added_background = 22;
constexpr uintattr_t removed_background = 52;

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
    std::vector<StyledLine> lines;
    std::size_t source_size = 0;
    int width = -1;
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
    std::shared_ptr<const EditResult> edit;
};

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

// The entries on screen and above it, oldest first. Every change to an
// entry's text goes through here, so the byte count that bounds the
// transcript stays right.
class Transcript {
public:
    [[nodiscard]] const std::deque<UiEntry>& entries() const { return entries_; }
    // For the render caches, which are not counted.
    [[nodiscard]] std::deque<UiEntry>& entries() { return entries_; }

    void add(UiEntry entry) {
        bytes_ += entryBytes(entry);
        entries_.push_back(std::move(entry));
    }

    // Adds streamed text to the turn's unfinished answer, or starts one.
    void appendAnswer(const std::string& turn_id, const std::string_view text) {
        if (entries_.empty() || entries_.back().kind != EntryKind::Assistant || entries_.back().turn_id != turn_id ||
            entries_.back().finished) {
            add({.kind = EntryKind::Assistant, .turn_id = turn_id, .finished = false});
        }
        entries_.back().text += text;
        bytes_ += text.size();
    }

    UiEntry* findTool(const std::string_view call_id) {
        for (UiEntry& entry : std::ranges::reverse_view(entries_)) {
            if (entry.kind == EntryKind::Tool && entry.call_id == call_id) return &entry;
        }
        return nullptr;
    }

    void finishTool(UiEntry& entry, std::string output, std::shared_ptr<const EditResult> edit, const bool succeeded) {
        bytes_ -= entry.output.size() + editBytes(entry.edit);
        entry.output = std::move(output);
        entry.edit = std::move(edit);
        bytes_ += entry.output.size() + editBytes(entry.edit);
        entry.finished = true;
        entry.succeeded = succeeded;
    }

    void finishAnswers(const std::string_view turn_id) {
        for (UiEntry& entry : entries_) {
            if (entry.kind == EntryKind::Assistant && entry.turn_id == turn_id) entry.finished = true;
        }
    }

    // Drops the oldest entries above the limit. Returns whether it did, which
    // renumbers every line after them.
    bool trim() {
        const std::size_t count = entries_.size();
        while (bytes_ > maximum_transcript_bytes && entries_.size() > 1) {
            bytes_ -= entryBytes(entries_.front());
            entries_.pop_front();
        }
        return entries_.size() != count;
    }

    void clear() {
        entries_.clear();
        bytes_ = 0;
    }

private:
    std::deque<UiEntry> entries_;
    std::size_t bytes_ = 0;
};

// The ask_user_question panel. It walks through the questions one at a time;
// row options.size() is the "Other" row, which takes typed text.
struct OpenQuestions {
    std::vector<UserQuestion> questions;
    std::vector<std::string> answers;
    std::vector<bool> checked;
    std::string other;
    std::size_t selected = 0;

    [[nodiscard]] const UserQuestion& current() const { return questions[answers.size()]; }
    [[nodiscard]] bool onOther() const { return selected == current().options.size(); }
};

// A place in the transcript: a wrapped line, counted from the first, and a
// display column. Line numbers stay valid while new text streams in below.
struct TextPoint {
    std::size_t line = 0;
    int column = 0;

    auto operator<=>(const TextPoint&) const = default;
};

// Text the user is selecting, or has selected, with the mouse.
struct TextSelection {
    TextPoint anchor;
    TextPoint head;
    bool dragging = true;
    // A click without a drag selects nothing.
    bool moved = false;

    [[nodiscard]] TextPoint start() const { return std::min(anchor, head); }
    [[nodiscard]] TextPoint end() const { return std::max(anchor, head); }
    // The first and last selected column of a line; none when the first is
    // after the last.
    [[nodiscard]] std::pair<int, int> columns(const std::size_t line) const {
        const auto [first, last] = std::minmax(anchor, head);
        if (line < first.line || line > last.line) return {0, -1};
        return {line == first.line ? first.column : 0,
                line == last.line ? last.column : std::numeric_limits<int>::max()};
    }
};

// Where the last render put the transcript: screen rows [first_row, rows)
// show the lines from first_line on.
struct TranscriptView {
    std::size_t first_line = 0;
    std::size_t line_count = 0;
    int first_row = 0;
    int rows = 0;

    // The line after the last one shown.
    [[nodiscard]] std::size_t endLine() const { return first_line + static_cast<std::size_t>(rows - first_row); }
};

using detail::TurnWorker;
using detail::Work;

class PendingEvents {
public:
    void push(const CodexEvent& event) noexcept {
        try {
            std::string text;
            if (event.type != CodexEventType::TurnCompleted) {
                const bool is_tool_event =
                    event.type == CodexEventType::ToolStarted || event.type == CodexEventType::ToolFinished;
                const std::size_t length =
                    is_tool_event ? std::min(event.text.size(), maximum_tool_preview_bytes) : event.text.size();
                text.assign(event.text, 0, length);
                if (length != event.text.size()) {
                    text += "\n[output truncated in UI]";
                }
            }

            CodexEvent copy{
                .type = event.type,
                .turn_id = event.turn_id,
                .call_id = event.call_id,
                .tool_name = event.tool_name,
                .text = std::move(text),
                .edit = event.edit,
                .succeeded = event.succeeded,
            };

            const std::lock_guard lock(mutex_);
            if (copy.type == CodexEventType::TextDelta && !events_.empty() &&
                events_.back().type == CodexEventType::TextDelta && events_.back().turn_id == copy.turn_id) {
                // Model streams often contain many tiny deltas. Combining
                // adjacent ones avoids one allocation and redraw per token.
                events_.back().text += copy.text;
                return;
            }
            events_.push_back(std::move(copy));
        } catch (...) {
            // The emitter is a noexcept presentation boundary. Remember a
            // dropped update so the UI can report it without throwing into
            // the API's network callback.
            dropped_event_.store(true, std::memory_order_relaxed);
        }
    }

    std::vector<CodexEvent> take() {
        std::vector<CodexEvent> result;
        const std::lock_guard lock(mutex_);
        result.swap(events_);
        return result;
    }

    bool takeDroppedFlag() noexcept { return dropped_event_.exchange(false, std::memory_order_relaxed); }

private:
    std::mutex mutex_;
    std::vector<CodexEvent> events_;
    std::atomic<bool> dropped_event_ = false;
};

struct TerminalGuard {
    TerminalGuard() = default;
    TerminalGuard(const TerminalGuard&) = delete;
    TerminalGuard& operator=(const TerminalGuard&) = delete;
    TerminalGuard(TerminalGuard&&) = delete;
    TerminalGuard& operator=(TerminalGuard&&) = delete;
    ~TerminalGuard() {
        terminal::disableBracketedPaste();
        tb_shutdown();
    }
};

// The notice in a message that the session wrote to the model in the user's
// place. Empty for a message from the user.
std::string_view sessionNotice(const std::string_view message) {
    if (!message.starts_with("<turn_aborted>\n") && !message.starts_with("<background_command>\n")) return {};
    const std::size_t start = message.find('\n') + 1;
    return message.substr(start, message.rfind('\n') - start);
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
                appendMessageLines(lines, entry.text,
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

void drawLine(const int row, const StyledLine& line, const int width) {
    if (row < 0 || row >= tb_height()) {
        return;
    }
    if (line.fill_background) {
        for (int column = 0; column < width; ++column) {
            tb_set_cell(column, row, ' ', TB_DEFAULT, line.background);
        }
    }
    int column = 0;
    for (const StyledSpan& span : line.spans) {
        if (column >= width) {
            break;
        }
        tb_print(column, row, span.foreground, line.background, span.text.c_str());
        column += textWidth(span.text);
    }
}

std::size_t rowCount(const int rows) { return static_cast<std::size_t>(rows); }

void drawLines(int row, const std::span<const StyledLine> lines, const int width) {
    for (const StyledLine& line : lines) drawLine(row++, line, width);
}

// Wraps `text` after `prefix`, lining continuation rows up under the text.
// When that leaves too few columns, continuation rows start near the left
// edge instead.
void appendWrappedAfter(std::vector<StyledLine>& lines, const StyledLine& prefix,
                        const std::span<const StyledSpan> text, const int width) {
    constexpr int minimum_text_columns = 20;
    constexpr int narrow_indent = 4;
    int indent = 0;
    for (const StyledSpan& span : prefix.spans) {
        indent += textWidth(span.text);
    }
    if (width - indent < minimum_text_columns) indent = std::min(indent, narrow_indent);
    appendLines(lines, wrapStyledSpans(text, width, prefix,
                                       lineWithPrefix({{.text = std::string(static_cast<std::size_t>(indent), ' ')}})));
}

uintattr_t choiceForeground(const bool selected) { return selected ? TB_DEFAULT | TB_BOLD : TB_DEFAULT; }

// The start of a row the user can choose.
StyledLine choicePrefix(const std::string_view label, const bool selected) {
    StyledLine prefix;
    appendSpan(prefix, selected ? "› " : "  ", selected ? TB_DEFAULT | TB_BOLD : muted_foreground);
    appendSpan(prefix, label, choiceForeground(selected));
    return prefix;
}

// One row of a picker, a question or the command menu.
struct Choice {
    std::string label;
    std::string_view description;
};

// Adds the choices with their descriptions lined up. Of a long list it shows
// a window that has the selected row in it.
void appendChoices(std::vector<StyledLine>& lines, const std::span<const Choice> choices, const std::size_t selected,
                   const int width) {
    std::size_t label_width = 0;
    for (const Choice& choice : choices) label_width = std::max(label_width, choice.label.size());
    const std::size_t rows = std::min(choices.size(), maximum_overlay_rows);
    const std::size_t start = std::min(selected >= rows ? selected - rows + 1 : 0, choices.size() - rows);
    for (std::size_t index = start; index < start + rows; ++index) {
        std::string label = choices[index].label;
        label.resize(label_width + 3, ' ');
        const StyledSpan description{.text = std::string(choices[index].description), .foreground = muted_foreground};
        appendWrappedAfter(lines, choicePrefix(label, index == selected), {&description, 1}, width);
    }
}

std::vector<StyledLine> pickerLines(const OpenPicker& picker, const int width) {
    std::vector<StyledLine> lines;
    const StyledSpan title{.text = picker.title, .foreground = TB_DEFAULT | TB_BOLD};
    appendWrappedAfter(lines, lineWithPrefix({{.text = "  "}}), {&title, 1}, width);
    std::vector<Choice> choices;
    choices.reserve(picker.options.size());
    for (const PickerOption& option : picker.options) {
        choices.push_back({.label = option.label, .description = option.description});
    }
    appendChoices(lines, choices, picker.selected, width);
    return lines;
}

std::vector<StyledLine> commandLines(const std::span<const SlashCommand* const> commands, const std::size_t selected,
                                     const int width) {
    std::vector<Choice> choices;
    choices.reserve(commands.size());
    for (const SlashCommand* command : commands) {
        const std::string_view hint = command->argumentHint();
        choices.push_back({.label = concat({"/", command->name(), hint.empty() ? "" : " ", hint}),
                           .description = command->description()});
    }
    std::vector<StyledLine> lines;
    appendChoices(lines, choices, selected, width);
    return lines;
}

// The question being answered, its options and the "Other" row.
std::vector<StyledLine> questionLines(const OpenQuestions& open, const int width) {
    std::vector<StyledLine> lines;
    const UserQuestion& question = open.current();
    StyledLine prefix;
    if (!question.header.empty()) {
        appendSpan(prefix, concat({"  [", question.header, "]"}), question_foreground | TB_BOLD);
    }
    appendSpan(prefix, "  ");
    StyledLine text;
    appendSpan(text, question.question, TB_DEFAULT | TB_BOLD);
    if (open.questions.size() > 1) {
        appendSpan(
            text,
            concat({"  (", std::to_string(open.answers.size() + 1), "/", std::to_string(open.questions.size()), ")"}),
            muted_foreground);
    }
    appendWrappedAfter(lines, prefix, text.spans, width);

    std::vector<Choice> choices;
    choices.reserve(question.options.size());
    for (const QuestionOption& option : question.options) {
        const std::size_t index = choices.size();
        const std::string_view box = open.checked[index] ? "[x] " : "[ ] ";
        choices.push_back(
            {.label = concat({std::to_string(index + 1), ". ", question.multi_select ? box : "", option.label}),
             .description = option.description});
    }
    appendChoices(lines, choices, open.selected, width);

    const bool empty = open.other.empty();
    const StyledSpan answer{.text = empty ? "type your own answer" : open.other + (open.onOther() ? "▏" : ""),
                            .foreground = static_cast<uintattr_t>(empty ? muted_foreground | TB_DIM : TB_DEFAULT)};
    appendWrappedAfter(lines, choicePrefix(std::to_string(choices.size() + 1) + ". Other: ", open.onOther()),
                       {&answer, 1}, width);
    return lines;
}

// Row budget for everything below the transcript. Active turns use:
// transcript, spacer, Working, spacer, composer. The composer contributes its
// own shaded top padding.
struct ComposerLayout {
    int working_rows = 0;
    int composer_spacer_rows = 0;
    int footer_rows = 0;
    int composer_padding = 0;
    int prompt_rows = 0;
    int overlay_rows = 0;
    // First wrapped prompt line shown, chosen to keep the cursor visible.
    std::size_t prompt_start = 0;

    [[nodiscard]] int lowerRows() const {
        return working_rows + composer_spacer_rows + composer_padding + prompt_rows + overlay_rows + footer_rows;
    }
};

// The composer's text as terminal rows, and where its cursor is.
struct Prompt {
    std::vector<StyledLine> lines;
    ui::Caret cursor;
};

ComposerLayout composerLayout(const Prompt& prompt, const int height, const bool turn_active,
                              const std::size_t overlay_lines) {
    ComposerLayout layout;
    layout.working_rows = turn_active && height >= 7 ? 3 : 0;
    // Without the active-turn area, keep one terminal-background row
    // between the transcript and the composer's shaded surface.
    layout.composer_spacer_rows = layout.working_rows == 0 && height >= 5 ? 1 : 0;
    layout.footer_rows = height >= 2 ? 1 : 0;
    layout.composer_padding = height >= 4 ? 2 : 0;
    const int available_prompt_rows = std::max(
        1, height - layout.working_rows - layout.composer_spacer_rows - layout.footer_rows - layout.composer_padding);
    const int prompt_limit = std::min({maximum_prompt_rows, std::max(1, height / 3), available_prompt_rows});
    layout.prompt_rows = std::min(prompt_limit, static_cast<int>(prompt.lines.size()));

    const auto prompt_rows = static_cast<std::size_t>(layout.prompt_rows);
    if (prompt.lines.size() > prompt_rows) {
        const std::size_t last_start = prompt.lines.size() - prompt_rows;
        layout.prompt_start = std::min(prompt.cursor.line, last_start);
        if (prompt.cursor.line >= layout.prompt_start + prompt_rows) {
            layout.prompt_start = prompt.cursor.line - prompt_rows + 1;
        }
    }
    // The overlay takes what is left, keeping one transcript row.
    const int free_rows = std::max(0, height - layout.lowerRows() - 1);
    layout.overlay_rows = static_cast<int>(std::min(overlay_lines, static_cast<std::size_t>(free_rows)));
    return layout;
}

// The start of a message, as shown in a picker.
std::string pickerLine(const std::string_view message) {
    constexpr std::size_t maximum_bytes = 100;
    std::string line(message.substr(0, message.find('\n')));
    if (line.size() > maximum_bytes) line.resize(ui::previousUtf8(line, maximum_bytes));
    return line;
}

// How long ago `last_used` was, for example: 5m, 3h or 2d.
std::string ageText(const std::time_t last_used) {
    const std::time_t minutes = (std::time(nullptr) - last_used) / 60;
    if (minutes < 60) return std::to_string(minutes) + "m";
    const std::time_t hours = minutes / 60;
    return hours < 24 ? std::to_string(hours) + "h" : std::to_string(hours / 24) + "d";
}

std::string rewindCommand(const bool fork, const std::uint64_t turn) {
    return (fork ? "/fork " : "/rewind ") + std::to_string(turn);
}

// The part of a transcript line between two columns, both included.
std::string lineText(const StyledLine& line, const std::pair<int, int> columns) {
    std::string text;
    int column = 0;
    for (const StyledSpan& span : line.spans) {
        for (std::size_t offset = 0; offset < span.text.size() && column <= columns.second;) {
            const auto [codepoint, length] = decodeCodepoint(span.text, offset);
            if (length == 0) break;
            if (column >= columns.first) text.append(span.text, offset, length);
            column += std::max(0, tb_wcwidth(codepoint));
            offset += length;
        }
    }
    // The terminal pads rows with spaces; a copy should not keep them.
    text.erase(text.find_last_not_of(' ') + 1);
    return text;
}

// Puts `text` on the clipboard two ways. The OSC 52 escape asks the terminal
// to do it, which also works over SSH, but not every terminal supports it.
// On the user's own desktop the system tools do the same; the shell picks
// the first one present and drains the input when there is none.
void copyToClipboard(const std::string_view text) {
    const std::string osc52 = concat({"\x1b]52;c;", base64Encode(text, base64), "\x07"});
    tb_send(osc52.data(), osc52.size());

    constexpr const char* copy_command =
        "{ if command -v pbcopy; then exec pbcopy;"
        " elif [ -n \"$WAYLAND_DISPLAY\" ] && command -v wl-copy; then exec wl-copy;"
        " elif [ -n \"$DISPLAY\" ] && command -v xclip; then exec xclip -selection clipboard;"
        " elif [ -n \"$DISPLAY\" ] && command -v xsel; then exec xsel --clipboard --input;"
        " else exec cat; fi; } >/dev/null 2>&1";
    // A tool that exits before reading everything must not kill the UI.
    struct sigaction ignore {};
    struct sigaction previous {};
    ignore.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ignore, &previous);
    // NOLINTNEXTLINE(cert-env33-c): runs a fixed command, never user input.
    if (FILE* tool = popen(copy_command, "w")) {
        static_cast<void>(std::fwrite(text.data(), 1, text.size(), tool));
        pclose(tool);
    }
    sigaction(SIGPIPE, &previous, nullptr);
}

bool isScrollKey(const tb_event& event) {
    return event.key == TB_KEY_PGUP || event.key == TB_KEY_PGDN || event.key == TB_KEY_MOUSE_WHEEL_UP ||
           event.key == TB_KEY_MOUSE_WHEEL_DOWN;
}

// Moves a list's selection on Up and Down, and around at the ends. Returns
// false for any other key.
bool moveSelection(std::size_t& selected, const std::size_t count, const tb_event& event) {
    if (event.key == TB_KEY_ARROW_UP) {
        selected = (selected == 0 ? count : selected) - 1;
        return true;
    }
    if (event.key == TB_KEY_ARROW_DOWN) {
        selected = (selected + 1) % count;
        return true;
    }
    return false;
}

std::expected<void, std::string> checkTerminal(const int result, const std::string_view error) {
    if (result == TB_OK) return {};
    return std::unexpected(concat({error, ": ", tb_strerror(result)}));
}

// Enables mouse input (wheel scrolling and text selection), bracketed paste,
// and 256-color output.
std::expected<void, std::string> configureTerminal() {
    tb_set_input_mode(TB_INPUT_ESC | TB_INPUT_MOUSE);
    TRY_VOID(checkTerminal(terminal::enableBracketedPaste(), "Could not enable terminal paste handling"));
    return checkTerminal(tb_set_output_mode(TB_OUTPUT_256), "Could not enable 256-color terminal output");
}

// The conversation on screen, and what keys and the worker do to it. It lives
// on one thread; the worker reaches it only through `pending_`.
class Session {
public:
    Session(CodexApiConfig config, const SlashCommandRegistry& commands)
        : commands_(commands),
          emitter_([this](const CodexEvent& event) { pending_.push(event); }),
          api_(std::move(config), emitter_),
          turn_(api_) {
        connectAgentTool(api_);
    }

    // Runs the UI until the user quits.
    std::expected<void, std::string> run();

private:
    std::expected<void, std::string> loop();

    // The transcript.
    void add(UiEntry entry);
    void addMessage(EntryKind kind, std::string_view text);
    void addNoticeOnce(EntryKind kind, std::string_view text);
    bool refuseWhileActive(std::string_view error);
    std::expected<void, std::string> addSavedItem(const SavedTurn& saved, const std::string& item);
    std::expected<void, std::string> loadHistory();
    void reloadTranscript();

    // The worker.
    void applyEvent(const CodexEvent& event);
    void applyPendingEvents();
    void refreshAgentStatus();
    void startWorker(std::string message, Work work = Work::Turn);
    void reportEndedCommand();
    void collectFinishedTurn();

    // Drawing. The parts return lines; render() puts them on screen.
    [[nodiscard]] StyledLine workingLine() const;
    [[nodiscard]] StyledLine footerLine(bool menu_open) const;
    [[nodiscard]] std::vector<StyledLine> overlayLines(int width) const;
    [[nodiscard]] Prompt promptLines(int width) const;
    void drawTranscript(int body_rows);
    void highlightSelection(int width) const;
    int render();
    [[nodiscard]] int renderWorkingFrame() const;

    // Messages and slash commands.
    void sendMessage(std::string message);
    void submitInput();
    bool runCommand(const std::string& line);
    void openPicker(OpenPicker picker, std::string_view empty);
    void openTurnPicker(bool fork);
    void openConversationPicker(const ConversationList& recent);
    bool askToRestoreFiles(std::uint64_t target, bool fork);

    // Carry out what a slash command decided, one function for each effect.
    void apply(const ShowNotice& notice) { addMessage(EntryKind::Notice, notice.text); }
    void apply(const ShowError& error) { addMessage(EntryKind::Error, error.text); }
    void apply(SetComposerText& draft) { composer_.setText(std::move(draft.text)); }
    void apply(const Quit& /*quit*/) { quitting_ = true; }
    void apply(const ResetConversation& reset);
    void apply(const CompactConversation& compact);
    void apply(const RewindConversation& rewind);
    void apply(const ResumeConversation& resume);
    void apply(const StopBackgroundCommand& stop);
    void apply(OpenPicker& picker);
    void apply(UpdateApi& update);

    // Mouse selection.
    [[nodiscard]] std::optional<TextPoint> transcriptPoint(const tb_event& event) const;
    void startSelection(const tb_event& event);
    void dragSelection(TextSelection& selection, const tb_event& event);
    void finishSelection(TextSelection& selection);
    std::string selectedText(const TextSelection& selection);
    void handleMouse(const tb_event& event);

    // Keys. Each handler returns whether the key was for it, except for the
    // open questions and picker, which take every key they get.
    void handleEvent(const tb_event& event);
    void handleKey(const tb_event& event);
    void handleQuestionKey(OpenQuestions& open, const tb_event& event);
    void answerQuestion(OpenQuestions& open);
    void handlePickerKey(OpenPicker& picker, const tb_event& event);
    bool handleCommandMenuKey(const tb_event& event);
    bool handleSessionKey(const tb_event& event);
    void handleComposerKey(const tb_event& event);
    void interruptOrClearInput();
    void recallMessage(bool older);

    const SlashCommandRegistry& commands_;
    PendingEvents pending_;
    CodexEventEmitter emitter_;
    CodexApi api_;

    Transcript transcript_;
    bool has_hooks_ = false;
    std::size_t scroll_ = 0;
    bool tool_output_expanded_ = false;
    std::optional<TextSelection> selection_;
    TranscriptView view_;

    ui::Composer composer_;
    // The transcript entry whose message Up or Down put in the composer.
    std::size_t recalled_ = 0;
    // Selected row of the command menu. The menu's entries are not stored:
    // they are recomputed from the input, so they always match the composer.
    std::size_t command_selection_ = 0;
    // The open slash-command picker. While it is set it takes the keys.
    std::optional<OpenPicker> picker_;
    // The questions of the running turn's last successful ask_user_question
    // call. They open in `question_` when the turn ends.
    std::vector<UserQuestion> asked_questions_;
    // The open ask_user_question panel. While it is set it takes the keys.
    std::optional<OpenQuestions> question_;

    // What the footer shows.
    std::string status_ = "Ready";
    std::string active_model_;
    std::string active_effort_;
    std::size_t context_percent_ = 0;
    std::size_t background_commands_ = 0;

    // What the worker does while it is active.
    Work work_ = Work::Turn;
    std::chrono::steady_clock::time_point turn_started_at_;
    int working_row_ = -1;
    // A steering message is waiting for the running turn to read it.
    bool steering_ = false;
    // The screen no longer shows the state. Every key sets it; everything
    // else that changes the state on its own sets it there.
    bool dirty_ = true;
    bool quitting_ = false;

    // Destroyed first: it joins the thread that uses the members above.
    TurnWorker turn_;
};

void Session::add(UiEntry entry) {
    transcript_.add(std::move(entry));
    if (transcript_.trim()) selection_.reset();
}

void Session::addMessage(const EntryKind kind, const std::string_view text) {
    add({.kind = kind, .text = std::string(text)});
}

void Session::addNoticeOnce(const EntryKind kind, const std::string_view text) {
    if (transcript_.entries().empty() || transcript_.entries().back().text != text) addMessage(kind, text);
}

// Shows `error` and returns true while the worker has the agent.
bool Session::refuseWhileActive(const std::string_view error) {
    if (turn_.active()) addMessage(EntryKind::Error, error);
    return turn_.active();
}

// Adds one saved response item to the transcript: a message, a tool call, or
// the output of an earlier tool call. Other item types are skipped.
std::expected<void, std::string> Session::addSavedItem(const SavedTurn& saved, const std::string& item) {
    TRY(message, responseMessage(item));
    if (message) {
        if (has_hooks_ && message->role == "developer") return {};
        const bool user = message->role == "user";
        const std::string_view notice = user ? sessionNotice(message->text) : std::string_view{};
        if (!notice.empty()) {
            add({.kind = EntryKind::Notice, .turn_id = saved.id, .text = std::string(notice)});
        } else {
            add({.kind = user ? EntryKind::User : EntryKind::Assistant,
                 .turn_id = saved.id,
                 .text = std::move(message->text)});
        }
        return {};
    }
    TRY(call, responseToolCall(item));
    if (call) {
        add({.kind = EntryKind::Tool,
             .turn_id = saved.id,
             .call_id = std::move(call->call_id),
             .title = std::move(call->name),
             .text = std::move(call->arguments),
             .finished = false});
        return {};
    }
    TRY(output, responseToolOutput(item));
    if (!output) return {};
    if (UiEntry* entry = transcript_.findTool(output->call_id); entry != nullptr) {
        const bool succeeded = !output->output.starts_with("Error:");
        transcript_.finishTool(*entry, std::move(output->output), nullptr, succeeded);
    }
    return {};
}

std::expected<void, std::string> Session::loadHistory() {
    TRY_VOID(api_.initializeConversation());
    TRY(turns, api_.readHistoryBefore(api_.savedTurnCount(), maximum_transcript_bytes));
    has_hooks_ = api_.hasHooks();
    for (const SavedTurn& saved : turns) {
        for (const std::string& item : saved.items) TRY_VOID(addSavedItem(saved, item));
    }
    scroll_ = 0;
    return {};
}

void Session::reloadTranscript() {
    transcript_.clear();
    const auto loaded = loadHistory();
    if (!loaded) addMessage(EntryKind::Error, loaded.error());
}

void Session::applyEvent(const CodexEvent& event) {
    const auto add_tool_call = [&](const std::string& arguments) {
        add({.kind = EntryKind::Tool,
             .turn_id = event.turn_id,
             .call_id = event.call_id,
             .title = event.tool_name,
             .text = arguments,
             .finished = false});
    };
    switch (event.type) {
        case CodexEventType::TurnStarted:
            status_ = "Thinking...";
            // An interrupted turn's questions must not open after the next one.
            asked_questions_.clear();
            turn_started_at_ = std::chrono::steady_clock::now();
            break;

        case CodexEventType::TextDelta: transcript_.appendAnswer(event.turn_id, event.text); break;

        case CodexEventType::ToolStarted:
            add_tool_call(event.text);
            status_ = concat({"Running ", event.tool_name, "..."});
            break;

        case CodexEventType::ToolFinished: {
            if (transcript_.findTool(event.call_id) == nullptr) add_tool_call({});
            // Keep the arguments received in ToolStarted. Codex's transcript
            // shows what was called and the result as two distinct rows.
            UiEntry& entry = *transcript_.findTool(event.call_id);
            transcript_.finishTool(entry, event.text, event.edit, event.succeeded);
            // A successful ask_user_question call has valid questions in its
            // arguments; they open when the turn ends.
            if (event.succeeded && event.tool_name == "ask_user_question") {
                if (auto questions = readUserQuestions(ToolArguments{entry.text})) {
                    asked_questions_ = std::move(*questions);
                }
            }
            status_ = event.succeeded ? "Tool completed" : "Tool failed";
            break;
        }

        case CodexEventType::TurnCompleted:
            // api.cpp turns endpoints that only provide a final message into
            // one TextDelta before emitting TurnCompleted. The queue therefore
            // omits the completion event's duplicate copy of the full answer.
            transcript_.finishAnswers(event.turn_id);
            status_ = "Ready";
            break;

        case CodexEventType::TurnInterrupted:
            transcript_.finishAnswers(event.turn_id);
            addNoticeOnce(EntryKind::Notice, event.text);
            status_ = "Turn interrupted";
            break;

        case CodexEventType::Steered:
            if (const std::string_view notice = sessionNotice(event.text); !notice.empty()) {
                addMessage(EntryKind::Notice, notice);
            } else {
                steering_ = false;
                addMessage(EntryKind::User, event.text);
            }
            break;

        case CodexEventType::HookMessage: addMessage(EntryKind::Notice, event.text); break;

        case CodexEventType::Error:
            transcript_.finishAnswers(event.turn_id);
            addNoticeOnce(EntryKind::Error, event.text);
            status_ = "Turn failed";
            break;
    }
    if (transcript_.trim()) selection_.reset();
}

void Session::applyPendingEvents() {
    const std::vector<CodexEvent> events = pending_.take();
    for (const CodexEvent& event : events) applyEvent(event);
    if (!events.empty()) {
        refreshAgentStatus();
        dirty_ = true;
    }
    if (pending_.takeDroppedFlag()) {
        status_ = "A display update was dropped (out of memory)";
        dirty_ = true;
    }
}

// Copies what the footer shows about the agent and its commands. Called after
// each event that can change it.
void Session::refreshAgentStatus() {
    active_model_ = api_.model();
    active_effort_ = api_.reasoningEffort();
    context_percent_ = api_.contextPercent();
    background_commands_ = backgroundCommands().size();
}

// All work owns the same worker slot, so quit and command refusal work the
// same for a turn, a manual compaction and the conversation list.
void Session::startWorker(std::string message, const Work work) {
    try {
        turn_.start(std::move(message), work);
        work_ = work;
        turn_started_at_ = std::chrono::steady_clock::now();
        status_ = work == Work::Turn ? "Starting turn..." : "Running command...";
    } catch (const std::exception& error) {
        status_ = work == Work::Turn ? "Could not start turn" : "Could not start the command";
        addNoticeOnce(EntryKind::Error, concat({status_, ": ", error.what()}));
    }
    dirty_ = true;
}

// While no turn runs, a background command that ended starts one, but not
// under an open picker or question.
void Session::reportEndedCommand() {
    if (turn_.active() || picker_ || question_) return;
    std::string news = api_.takeSteer({}, true);
    if (!news.empty()) startWorker(std::move(news));
}

void Session::collectFinishedTurn() {
    if (!turn_.ready()) return;

    try {
        auto result = turn_.collect();
        // All normal terminal events are emitted before sendUserMessage()
        // returns. Drain once more before deciding whether an error still
        // needs to be displayed.
        applyPendingEvents();
        if (work_ != Work::Turn) {
            status_ = "Ready";
            if (!result) {
                addMessage(EntryKind::Error, result.error());
            } else if (work_ == Work::Compaction) {
                addMessage(EntryKind::Notice, "Context compacted");
            } else {
                openConversationPicker(turn_.takeConversations());
            }
        } else if (!result) {
            asked_questions_.clear();
            addNoticeOnce(EntryKind::Error, result.error());
            if (status_ != "Turn interrupted") status_ = "Turn failed";
        }
    } catch (const std::exception& error) {
        addNoticeOnce(EntryKind::Error, std::string("Turn task failed: ") + error.what());
        status_ = "Turn failed";
    } catch (...) {
        addNoticeOnce(EntryKind::Error, "Turn task failed");
        status_ = "Turn failed";
    }

    refreshAgentStatus();
    dirty_ = true;
    // A turn that failed or was interrupted cleared its questions above.
    if (!asked_questions_.empty()) {
        OpenQuestions open{.questions = std::exchange(asked_questions_, {})};
        open.checked.assign(open.current().options.size(), false);
        question_ = std::move(open);
    }
}

StyledLine Session::workingLine() const {
    const auto elapsed = std::chrono::steady_clock::now() - turn_started_at_;
    const auto elapsed_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const bool solid_bullet = ((elapsed_milliseconds / 600) % 2) == 0;
    StyledLine line;
    appendSpan(line, solid_bullet ? "• " : "◦ ", solid_bullet ? TB_DEFAULT : muted_foreground | TB_DIM);

    std::string_view label = "Working";
    if (work_ == Work::Compaction) label = "Compacting context";
    if (work_ == Work::ConversationList) label = "Loading conversations";
    constexpr int padding = 10;
    constexpr int band_half_width = 5;
    const int period = static_cast<int>(label.size()) + (padding * 2);
    const int position = static_cast<int>((elapsed_milliseconds % 2000) * period / 2000);
    for (std::size_t index = 0; index < label.size(); ++index) {
        const int distance = std::abs(static_cast<int>(index) + padding - position);
        const uintattr_t shade = distance > band_half_width ? 242 : static_cast<uintattr_t>(255 - (distance * 2));
        appendSpan(line, label.substr(index, 1), shade | TB_BOLD);
    }

    const auto seconds = std::max<std::int64_t>(0, elapsed_milliseconds / 1000);
    appendSpan(line,
               concat({" (", std::to_string(seconds),
                       steering_ ? "s • message waiting, esc to send it now)" : "s • esc / ctrl + c to interrupt)"}),
               muted_foreground | TB_DIM);
    return line;
}

StyledLine Session::footerLine(const bool menu_open) const {
    const bool active = turn_.active();
    std::string text = "  ";
    if (!active && status_ != "Ready") text += status_ + "  ·  ";
    text += concat({active_model_, " ", active_effort_, "  ·  ", std::to_string(context_percent_), "% context  ·  "});
    if (background_commands_ != 0) text += std::to_string(background_commands_) + " running /ps  ·  ";

    std::string keys = active ? "esc / ctrl + c interrupt   ctrl + q quit"
                              : "enter send   ctrl + j newline   ctrl + r reset   ctrl + d quit";
    if (question_) {
        keys = question_->current().multi_select
                   ? "↑ / ↓ select   space toggle   enter confirm   type for other   esc dismiss"
                   : "↑ / ↓ select   enter choose   type for other   esc dismiss";
    } else if (picker_) {
        keys = "↑ / ↓ select   enter choose   esc close";
    } else if (menu_open) {
        keys = "↑ / ↓ select   tab complete   enter run";
    }
    if (scroll_ != 0) keys += "   scroll " + std::to_string(scroll_);

    StyledLine line;
    appendSpan(line, text, muted_foreground);
    appendSpan(line, keys, muted_foreground | TB_DIM);
    return line;
}

// The open questions or picker, or the commands matching the composer
// input, wrapped to the terminal width.
std::vector<StyledLine> Session::overlayLines(const int width) const {
    if (question_) return questionLines(*question_, width);
    if (picker_) return pickerLines(*picker_, width);
    const std::vector<const SlashCommand*> matches = commands_.completions(composer_.text());
    if (matches.empty()) return {};
    return commandLines(matches, std::min(command_selection_, matches.size() - 1), width);
}

Prompt Session::promptLines(const int width) const {
    const StyledLine first =
        lineWithPrefix({{.text = "›", .foreground = TB_DEFAULT | TB_BOLD}, {.text = " "}}, surface_background, true);
    const StyledLine continuation = lineWithPrefix({{.text = "  "}}, surface_background, true);
    Prompt prompt{.cursor = {.offset = composer_.cursor()}};
    prompt.lines = wrapStyledText(composer_.text(), width, first, continuation, TB_DEFAULT, &prompt.cursor);
    if (composer_.text().empty()) {
        appendSpan(prompt.lines.front(), "Ask MicroCodex to do anything", muted_foreground | TB_DIM);
    }
    return prompt;
}

// Draws the bottom of the transcript into the body rows, honoring and
// clamping the scroll offset.
void Session::drawTranscript(const int body_rows) {
    const int width = tb_width();
    const std::vector<StyledLine> lines = transcriptLines(transcript_, width, tool_output_expanded_);
    const auto visible_rows = static_cast<std::size_t>(body_rows);
    scroll_ = std::min(scroll_, lines.size() > visible_rows ? lines.size() - visible_rows : 0);

    const std::size_t end = lines.size() - scroll_;
    const std::size_t start = end > visible_rows ? end - visible_rows : 0;
    const int first_row = body_rows - static_cast<int>(end - start);
    view_ = {.first_line = start, .line_count = lines.size(), .first_row = first_row, .rows = body_rows};
    for (std::size_t index = start; index < end; ++index) {
        drawLine(first_row + static_cast<int>(index - start), lines[index], width);
    }
    highlightSelection(width);
}

// Shows the selected transcript cells in reverse video.
void Session::highlightSelection(const int width) const {
    if (!selection_ || !selection_->moved) return;
    for (int row = view_.first_row; row < view_.rows; ++row) {
        const std::size_t line = view_.first_line + static_cast<std::size_t>(row - view_.first_row);
        const auto [first_column, last_column] = selection_->columns(line);
        for (int column = first_column; column <= std::min(last_column, width - 1); ++column) {
            tb_cell* cell = nullptr;
            if (tb_get_cell(column, row, 1, &cell) == TB_OK && cell != nullptr) cell->fg |= TB_REVERSE;
        }
    }
}

int Session::render() {
    const int width = tb_width();
    const int height = tb_height();
    if (width <= 0 || height <= 0) return TB_OK;
    if (const int cleared = tb_clear(); cleared != TB_OK) return cleared;

    const Prompt prompt = promptLines(width);
    const std::vector<StyledLine> overlay = overlayLines(width);
    const ComposerLayout layout = composerLayout(prompt, height, turn_.active(), overlay.size());
    const int body_rows = std::max(0, height - layout.lowerRows());
    drawTranscript(body_rows);

    working_row_ = layout.working_rows != 0 ? body_rows + 1 : -1;
    if (working_row_ != -1) drawLine(working_row_, workingLine(), width);

    const int composer_top = body_rows + layout.working_rows + layout.composer_spacer_rows;
    const int prompt_top = composer_top + (layout.composer_padding / 2);
    const int overlay_top = composer_top + layout.composer_padding + layout.prompt_rows;
    const StyledLine shaded{.background = surface_background, .fill_background = true};
    for (int row = composer_top; row < overlay_top; ++row) drawLine(row, shaded, width);
    drawLines(prompt_top, std::span(prompt.lines).subspan(layout.prompt_start, rowCount(layout.prompt_rows)), width);
    drawLines(overlay_top, std::span(overlay).first(rowCount(layout.overlay_rows)), width);
    if (layout.footer_rows != 0) drawLine(height - 1, footerLine(!overlay.empty()), width);

    const std::size_t cursor_row = std::min(prompt.cursor.line - layout.prompt_start, rowCount(layout.prompt_rows - 1));
    tb_set_cursor(prompt.cursor.column, prompt_top + static_cast<int>(cursor_row));
    const int result = tb_present();
    if (result == TB_OK) dirty_ = false;
    return result;
}

int Session::renderWorkingFrame() const {
    if (working_row_ < 0 || working_row_ >= tb_height()) return TB_OK;
    StyledLine line = workingLine();
    line.fill_background = true;
    drawLine(working_row_, line, tb_width());
    return tb_present();
}

void Session::sendMessage(std::string message) {
    scroll_ = 0;
    addMessage(EntryKind::User, message);
    startWorker(std::move(message));
}

// Runs the composer's slash command, steers the running turn with its message,
// or starts a turn.
void Session::submitInput() {
    if (composer_.text().starts_with('/') && runCommand(composer_.message())) return;
    if (composer_.text().empty()) {
        status_ = "Enter a message first";
        return;
    }
    std::string message = composer_.message();
    if (turn_.active()) {
        // Only a turn reads messages. Otherwise the input stays in the composer.
        if (work_ != Work::Turn || !api_.steer(message)) return;
        steering_ = true;
    } else {
        sendMessage(std::move(message));
    }
    composer_.clear();
}

// Runs `line` when it names a registered command. Returns false otherwise,
// so the caller can send it as a message.
bool Session::runCommand(const std::string& line) {
    CommandSnapshot snapshot{.turn_running = turn_.active(), .agent = std::nullopt, .background = backgroundCommands()};
    if (!snapshot.turn_running) {
        if (auto status = api_.status()) snapshot.agent = std::move(*status);
    }
    std::optional<std::vector<CommandEffect>> effects = commands_.dispatch(line, snapshot);
    if (!effects) return false;
    composer_.clear();
    scroll_ = 0;
    for (CommandEffect& effect : *effects) {
        std::visit([this](auto& chosen) { apply(chosen); }, effect);
    }
    refreshAgentStatus();
    return true;
}

// Opens `picker`, or shows `empty` as an error when it has no options.
void Session::openPicker(OpenPicker picker, const std::string_view empty) {
    if (picker.options.empty()) {
        addMessage(EntryKind::Error, empty);
    } else {
        picker_ = std::move(picker);
    }
}

// Opens a picker of recent user messages; choosing one runs /rewind or /fork with its turn.
void Session::openTurnPicker(const bool fork) {
    OpenPicker picker{.title = fork ? "Fork from" : "Rewind to", .options = {}, .selected = 0};
    const auto turns = api_.readHistoryBefore(api_.savedTurnCount(), std::size_t{64} * 1024);
    for (const SavedTurn& saved : turns.value_or(std::vector<SavedTurn>{})) {
        const auto message = responseMessage(saved.items.front()).value_or(std::nullopt);
        // A background command that ended started the turn, not the user.
        if (!message || !sessionNotice(message->text).empty()) continue;
        picker.options.push_back({.label = pickerLine(message->text),
                                  .description = "turn " + std::to_string(saved.number),
                                  .command = rewindCommand(fork, saved.number)});
    }
    if (!picker.options.empty()) picker.selected = picker.options.size() - 1;
    openPicker(std::move(picker),
               fork ? "There is no earlier message to fork from" : "There is no earlier message to rewind to");
}

// Opens a picker of the conversations the worker found, except the open one;
// choosing one runs /resume with its ID.
void Session::openConversationPicker(const ConversationList& recent) {
    OpenPicker picker{.title = "Resume", .options = {}, .selected = 0};
    for (const auto& [last_used, conversation] : recent) {
        if (conversation.metadata.id == api_.conversationId()) continue;
        picker.options.push_back({.label = ageText(conversation.last_used) + " ago",
                                  .description = pickerLine(conversation.message),
                                  .command = "/resume " + conversation.metadata.id});
    }
    openPicker(std::move(picker), "There is no earlier conversation in this directory");
}

// Asks whether the files go back too, when the target turn has a workspace
// snapshot. Returns false when there is nothing to ask.
bool Session::askToRestoreFiles(const std::uint64_t target, const bool fork) {
    if (target > api_.savedTurnCount()) return false;
    const auto saved = api_.readHistoryBefore(static_cast<std::size_t>(target), 1);
    if (!saved || saved->empty() || saved->back().snapshot.empty()) return false;
    const std::string command = rewindCommand(fork, target);
    picker_ = OpenPicker{
        .title = "Files",
        .options = {{.label = "Chat and files",
                     .description = "files go back to how they were before this turn",
                     .command = command + " files"},
                    {.label = "Chat only", .description = "files stay as they are now", .command = command + " chat"}},
        .selected = 0};
    return true;
}

void Session::apply(const ResetConversation& /*reset*/) {
    if (turn_.active()) {
        status_ = "Interrupt the active turn before resetting";
        return;
    }
    if (const auto reset = api_.resetConversation(); !reset) {
        status_ = reset.error();
    } else {
        transcript_.clear();
        scroll_ = 0;
        status_ = "Conversation reset";
    }
    refreshAgentStatus();
}

void Session::apply(const CompactConversation& /*compact*/) {
    if (refuseWhileActive("Cannot compact context while a turn is running")) return;
    startWorker({}, Work::Compaction);
}

// Without a turn, opens a picker of recent user messages. With one whose
// files can be restored, asks whether they should be. Then rewinds or forks
// the agent, reloads the transcript and puts that message in the composer.
void Session::apply(const RewindConversation& rewind) {
    if (refuseWhileActive(rewind.fork ? "Cannot fork while a turn is running"
                                      : "Cannot rewind while a turn is running")) {
        return;
    }
    if (!rewind.turn) {
        openTurnPicker(rewind.fork);
        return;
    }
    const std::uint64_t target = *rewind.turn;
    if (!rewind.restore_files && askToRestoreFiles(target, rewind.fork)) return;
    const bool restore_files = rewind.restore_files.value_or(false);

    const std::optional<std::string> previous_id = api_.conversationId();
    auto text = api_.rewindConversation(target, restore_files, rewind.fork);
    if (!text) {
        addMessage(EntryKind::Error, text.error());
        return;
    }
    reloadTranscript();
    if (rewind.fork && previous_id) {
        addMessage(EntryKind::Notice,
                   concat({"Forked from conversation ", *previous_id, " at turn ", std::to_string(target),
                           ". Resume the original with: microcodex resume ", *previous_id}));
    }
    composer_.setText(std::move(*text));
    status_ = concat({rewind.fork ? "Forked at turn " : "Rewound to turn ", std::to_string(target),
                      restore_files ? ", files restored" : ""});
}

// Without an ID, has the worker list this directory's conversations for the
// picker, because that reads a file for each one.
void Session::apply(const ResumeConversation& resume) {
    if (refuseWhileActive("Cannot resume while a turn is running")) return;
    if (resume.id.empty()) {
        startWorker({}, Work::ConversationList);
    } else if (const auto resumed = api_.resumeConversation(resume.id); !resumed) {
        addMessage(EntryKind::Error, resumed.error());
    } else {
        reloadTranscript();
        status_ = "Conversation resumed";
    }
}

void Session::apply(const StopBackgroundCommand& stop) {
    if (stopBackgroundCommand(stop.pid)) return;
    addMessage(EntryKind::Error, concat({"No background command ", std::to_string(stop.pid), " is running"}));
}

void Session::apply(OpenPicker& picker) {
    if (picker.options.empty()) return;
    picker.selected = std::min(picker.selected, picker.options.size() - 1);
    picker_ = std::move(picker);
}

void Session::apply(UpdateApi& update) {
    // The worker thread owns the agent during a turn.
    if (refuseWhileActive("The agent cannot change while a turn is running")) return;
    const auto result = update.apply(api_);
    addMessage(result ? EntryKind::Notice : EntryKind::Error, result ? *result : result.error());
}

// The transcript point under the event's screen cell, clamped to the
// transcript.
std::optional<TextPoint> Session::transcriptPoint(const tb_event& event) const {
    if (view_.first_line >= view_.line_count) return std::nullopt;
    if (event.y < std::max(0, view_.first_row)) return TextPoint{.line = view_.first_line};
    if (event.y >= view_.rows) {
        return TextPoint{.line = std::min(view_.line_count, view_.endLine()) - 1,
                         .column = std::numeric_limits<int>::max()};
    }
    return TextPoint{.line = view_.first_line + rowCount(event.y - view_.first_row), .column = std::max(0, event.x)};
}

// A left press clears the old selection and, on the transcript, anchors a
// new one there.
void Session::startSelection(const tb_event& event) {
    if (selection_ && selection_->moved) dirty_ = true;
    selection_.reset();
    if (event.y >= view_.rows) return;
    if (const auto point = transcriptPoint(event)) selection_ = TextSelection{.anchor = *point, .head = *point};
}

// Moves the selection's free end. Dragging past the top or bottom of the
// transcript scrolls it by a line.
void Session::dragSelection(TextSelection& selection, const tb_event& event) {
    if (event.y <= std::max(0, view_.first_row) && view_.first_line > 0) {
        ++scroll_;
        selection.head = {.line = view_.first_line - 1};
    } else if (event.y >= view_.rows && scroll_ > 0) {
        --scroll_;
        selection.head = {.line = view_.endLine(), .column = std::numeric_limits<int>::max()};
    } else if (const auto point = transcriptPoint(event)) {
        selection.head = *point;
    }
    selection.moved = selection.moved || selection.head != selection.anchor;
    dirty_ = true;
}

// Letting go copies the selection, which stays highlighted until the next
// click or key. A click that never moved selects nothing.
void Session::finishSelection(TextSelection& selection) {
    selection.dragging = false;
    if (!selection.moved) {
        selection_.reset();
        return;
    }
    const std::string text = selectedText(selection);
    if (!text.empty()) {
        copyToClipboard(text);
        status_ = "Copied to clipboard";
    }
    dirty_ = true;
}

std::string Session::selectedText(const TextSelection& selection) {
    const std::vector<StyledLine> lines = transcriptLines(transcript_, tb_width(), tool_output_expanded_);
    const std::size_t first = selection.start().line;
    std::string text;
    for (std::size_t line = first; line <= selection.end().line && line < lines.size(); ++line) {
        if (line != first) text += '\n';
        text += lineText(lines[line], selection.columns(line));
    }
    return text;
}

// The mouse wheel scrolls; every other mouse event belongs to selection.
void Session::handleMouse(const tb_event& event) {
    if (isScrollKey(event)) {
        handleKey(event);
    } else if (event.key == TB_KEY_MOUSE_LEFT && (event.mod & TB_MOD_MOTION) == 0) {
        startSelection(event);
    } else if (selection_ && selection_->dragging) {
        if (event.key == TB_KEY_MOUSE_LEFT) dragSelection(*selection_, event);
        if (event.key == TB_KEY_MOUSE_RELEASE) finishSelection(*selection_);
    }
}

// Applies one terminal event. Keys between the bracketed-paste markers are
// collected into the pending paste instead of being handled as keys.
void Session::handleEvent(const tb_event& event) {
    if (composer_.handlePaste(event)) {
        if (event.type == terminal::paste_end_event) dirty_ = true;
    } else if (event.type == TB_EVENT_MOUSE) {
        handleMouse(event);
    } else if (event.type == TB_EVENT_KEY) {
        // Typing ends a selection, so the highlight never outlives its text.
        selection_.reset();
        handleKey(event);
    } else if (event.type == TB_EVENT_RESIZE) {
        // A new width rewraps the transcript and renumbers its lines.
        selection_.reset();
        dirty_ = true;
    }
}

void Session::handleKey(const tb_event& event) {
    dirty_ = true;
    const std::size_t input_size = composer_.text().size();
    // Open questions and pickers are modal: they take every key except
    // quitting, redrawing and scrolling.
    const bool modal = event.key != TB_KEY_CTRL_Q && event.key != TB_KEY_CTRL_L && !isScrollKey(event);
    if (modal && question_) {
        handleQuestionKey(*question_, event);
    } else if (modal && picker_) {
        handlePickerKey(*picker_, event);
    } else if (!handleCommandMenuKey(event) && !handleSessionKey(event)) {
        handleComposerKey(event);
    }
    // Editing the filter starts the command menu from its first entry.
    if (composer_.text().size() != input_size) command_selection_ = 0;
}

// Up and Down select, a digit picks its option (or toggles it with
// multi_select), any other text goes to the "Other" row, and Esc or Ctrl-C
// closes the panel so the user can write a message instead.
void Session::handleQuestionKey(OpenQuestions& open, const tb_event& event) {
    const UserQuestion& question = open.current();
    const std::size_t options = question.options.size();
    const bool on_other = open.onOther();
    if (moveSelection(open.selected, options + 1, event)) return;
    if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        question_.reset();
        status_ = "Questions dismissed";
    } else if (event.key == TB_KEY_ENTER) {
        answerQuestion(open);
    } else if (event.key == TB_KEY_BACKSPACE || event.key == TB_KEY_BACKSPACE2) {
        if (!open.other.empty()) open.other.erase(ui::previousUtf8(open.other, open.other.size()));
    } else if (question.multi_select && !on_other && event.ch == ' ') {
        open.checked[open.selected] = !open.checked[open.selected];
    } else if (!on_other && event.ch >= '1' && event.ch <= '1' + options) {
        open.selected = event.ch - '1';
        if (open.onOther()) return;
        if (question.multi_select) {
            open.checked[open.selected] = !open.checked[open.selected];
        } else {
            answerQuestion(open);
        }
    } else if (event.ch != 0 && tb_iswprint(event.ch) != 0) {
        open.selected = options;
        std::array<char, 8> bytes{};
        const int length = tb_utf8_unicode_to_char(bytes.data(), event.ch);
        open.other.append(bytes.data(), static_cast<std::size_t>(std::max(0, length)));
    }
}

// Records the answer to the current question. After the last one, closes
// the panel and sends all answers as the next user message. The composer
// keeps any draft.
void Session::answerQuestion(OpenQuestions& open) {
    const UserQuestion& question = open.current();
    std::string answer;
    if (question.multi_select) {
        for (std::size_t index = 0; index < question.options.size(); ++index) {
            if (!open.checked[index]) continue;
            if (!answer.empty()) answer += ", ";
            answer += question.options[index].label;
        }
        if (!open.other.empty()) answer += (answer.empty() ? "" : ", ") + open.other;
    } else {
        answer = open.onOther() ? open.other : question.options[open.selected].label;
    }
    if (answer.empty()) return;
    open.answers.push_back(std::move(answer));
    open.other.clear();
    open.selected = 0;
    if (open.answers.size() < open.questions.size()) {
        open.checked.assign(open.current().options.size(), false);
        return;
    }
    std::string message = "My answers to your questions:";
    for (std::size_t index = 0; index < open.questions.size(); ++index) {
        message += concat({"\n- ", open.questions[index].question, " ", open.answers[index]});
    }
    question_.reset();
    sendMessage(std::move(message));
}

void Session::handlePickerKey(OpenPicker& picker, const tb_event& event) {
    if (moveSelection(picker.selected, picker.options.size(), event)) return;
    if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        picker_.reset();
    } else if (event.key == TB_KEY_ENTER) {
        const std::string line = std::move(picker.options[picker.selected].command);
        picker_.reset();
        if (!runCommand(line)) addMessage(EntryKind::Error, concat({"Unknown command '", line, "'"}));
    }
}

// Up and Down select a command, Tab completes its name, and Enter runs it.
bool Session::handleCommandMenuKey(const tb_event& event) {
    const std::vector<const SlashCommand*> matches = commands_.completions(composer_.text());
    if (matches.empty()) return false;
    std::size_t selected = std::min(command_selection_, matches.size() - 1);
    const SlashCommand& command = *matches[selected];
    if (moveSelection(selected, matches.size(), event)) {
        command_selection_ = selected;
    } else if (event.key == TB_KEY_TAB) {
        composer_.setText(concat({"/", command.name(), command.argumentHint().empty() ? "" : " "}));
    } else if (event.key == TB_KEY_ENTER) {
        composer_.setText(concat({"/", command.name()}));
        submitInput();
    } else {
        return false;
    }
    return true;
}

// Session shortcuts, sending and scrolling run before ordinary composer edits.
bool Session::handleSessionKey(const tb_event& event) {
    // Page keys scroll by a screen, the mouse wheel by three rows.
    const auto page = static_cast<std::size_t>(std::max(1, tb_height() - 3));
    constexpr std::size_t wheel_rows = 3;
    const auto scroll_down = [this](const std::size_t rows) { scroll_ -= std::min(scroll_, rows); };
    switch (event.key) {
        case TB_KEY_CTRL_C:
        case TB_KEY_ESC: interruptOrClearInput(); return true;
        case TB_KEY_CTRL_D:
            if (turn_.active() || !composer_.text().empty()) return false;
            quitting_ = true;
            return true;
        case TB_KEY_CTRL_Q: quitting_ = true; return true;
        case TB_KEY_CTRL_R: apply(ResetConversation{}); return true;
        case TB_KEY_CTRL_L: tb_invalidate(); return true;
        case TB_KEY_CTRL_T:
            tool_output_expanded_ = !tool_output_expanded_;
            scroll_ = 0;
            return true;
        case TB_KEY_ENTER: submitInput(); return true;
        case TB_KEY_PGUP: scroll_ += page; return true;
        case TB_KEY_PGDN: scroll_down(page); return true;
        case TB_KEY_MOUSE_WHEEL_UP: scroll_ += wheel_rows; return true;
        case TB_KEY_MOUSE_WHEEL_DOWN: scroll_down(wheel_rows); return true;
        default: return false;
    }
}

void Session::handleComposerKey(const tb_event& event) {
    const std::size_t cursor = composer_.cursor();
    composer_.handleKey(event);
    const bool older = event.key == TB_KEY_ARROW_UP;
    // termbox reports a plain arrow as Shift when the terminal ignores application cursor keys.
    if ((older || event.key == TB_KEY_ARROW_DOWN) && (event.mod & TB_MOD_ALT) == 0 && composer_.cursor() == cursor) {
        recallMessage(older);
    }
}

void Session::interruptOrClearInput() {
    if (turn_.active()) {
        api_.interrupt();
        status_ = "Interrupting turn...";
    } else if (!composer_.empty()) {
        composer_.clear();
        status_ = "Input cleared";
    }
}

// Up and Down on the first and last line go through the messages of the
// conversation. Only an empty composer or an unedited message is replaced, so
// nothing the user typed is lost.
void Session::recallMessage(const bool older) {
    const auto& entries = transcript_.entries();
    const std::string_view text = composer_.text();
    std::size_t index = text.empty() ? entries.size() : recalled_;
    if (!text.empty() && (index >= entries.size() || entries[index].text != text)) return;
    // Going below zero wraps around, which ends the search too.
    const std::size_t step = older ? std::size_t{0} - 1 : 1;
    for (index += step; index < entries.size() && entries[index].kind != EntryKind::User;) index += step;
    if (index < entries.size()) {
        recalled_ = index;
        composer_.setText(entries[index].text);
    } else if (!older) {
        composer_.clear();
    }
}

std::expected<void, std::string> Session::loop() {
    while (!quitting_ && detail::end_requested == 0) {
        applyPendingEvents();
        collectFinishedTurn();
        reportEndedCommand();
        if (dirty_) TRY_VOID(checkTerminal(render(), "Could not render terminal UI"));

        const bool active = turn_.active();
        tb_event event{};
        const int polled = terminal::peekEvent(&event, active ? animation_frame_milliseconds : idle_poll_milliseconds);
        if (polled == TB_OK) {
            handleEvent(event);
        } else if (polled == TB_ERR_NO_EVENT) {
            // Only the status row changes between API updates. Redrawing
            // that row avoids re-wrapping and reallocating the transcript
            // 31 times per second just to animate seven characters.
            if (active) TRY_VOID(checkTerminal(renderWorkingFrame(), "Could not render terminal animation"));
        } else if (polled != TB_ERR_POLL || tb_last_errno() != EINTR) {
            return checkTerminal(polled, "Could not read terminal input");
        }
    }
    return {};
}

std::expected<void, std::string> Session::run() {
    TRY_VOID(loadHistory());
    refreshAgentStatus();
    TRY_VOID(checkTerminal(tb_init(), "Could not initialize terminal UI"));
    const TerminalGuard terminal;
    TRY_VOID(configureTerminal());
    detail::watchEndRequests();

    auto finished = loop();
    // Shut down before joining: a newly launched worker may not yet have
    // installed its stop source when the user quits.
    api_.shutdown();
    turn_.wait();
    return finished;
}

}  // namespace

std::expected<void, std::string> runInteractive(CodexApiConfig config, const SlashCommandRegistry& commands) {
    return Session(std::move(config), commands).run();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
