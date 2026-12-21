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

namespace {

using microcodex::concat;

using microcodex::ui::appendSpan;
using microcodex::ui::decodeCodepoint;
using microcodex::ui::highlightShell;
using microcodex::ui::lineWithPrefix;
using microcodex::ui::renderMarkdown;
using microcodex::ui::StyledLine;
using microcodex::ui::StyledSpan;
using microcodex::ui::textWidth;
using microcodex::ui::wrapStyledSpans;
using microcodex::ui::wrapStyledText;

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
    std::string title;
    std::string text;
    std::string output;
    MarkdownRenderCache markdown_cache;
    bool finished = true;
    bool succeeded = true;
    std::shared_ptr<const microcodex::EditResult> edit;
};

// The ask_user_question panel. It walks through the questions one at a time;
// row options.size() is the "Other" row, which takes typed text.
struct OpenQuestions {
    std::vector<microcodex::UserQuestion> questions;
    std::vector<std::string> answers;
    std::vector<bool> checked;
    std::string other;
    std::size_t selected = 0;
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
};

// Where the last render put the transcript: screen rows [first_row, rows)
// show the lines from first_line on.
struct TranscriptView {
    std::size_t first_line = 0;
    std::size_t line_count = 0;
    int first_row = 0;
    int rows = 0;
};

using microcodex::detail::TurnWorker;
using microcodex::detail::Work;

struct UiState {
    bool has_hooks = false;
    std::deque<UiEntry> transcript;
    microcodex::ui::Composer composer;
    std::string status = "Ready";
    std::string active_model;
    std::string active_effort;
    std::size_t context_percent = 0;
    std::size_t background_commands = 0;
    // The transcript entry whose message Up or Down put in the composer.
    std::size_t recalled = 0;
    // The open slash-command picker. While it is set it takes the keys.
    std::optional<microcodex::OpenPicker> picker;
    // The questions of the running turn's last successful ask_user_question
    // call. They open in `question` when the turn ends.
    std::vector<microcodex::UserQuestion> asked_questions;
    // The open ask_user_question panel. While it is set it takes the keys.
    std::optional<OpenQuestions> question;
    // Selected row of the command menu. The menu's entries are not stored:
    // they are recomputed from the input, so they always match the composer.
    std::size_t command_selection = 0;
    std::size_t transcript_bytes = 0;
    std::size_t scroll = 0;
    std::optional<TextSelection> selection;
    TranscriptView transcript_view;
    std::chrono::steady_clock::time_point turn_started_at;
    int working_row = -1;
    // What the worker does while it is active.
    Work work = Work::Turn;
    // A steering message is waiting for the running turn to read it.
    bool steering = false;
    bool tool_output_expanded = false;
    bool dirty = true;
    bool quitting = false;
};

class PendingEvents {
public:
    void push(const microcodex::CodexEvent& event) noexcept {
        try {
            std::string text;
            if (event.type != microcodex::CodexEventType::TurnCompleted) {
                const bool is_tool_event = event.type == microcodex::CodexEventType::ToolStarted ||
                                           event.type == microcodex::CodexEventType::ToolFinished;
                const std::size_t length =
                    is_tool_event ? std::min(event.text.size(), maximum_tool_preview_bytes) : event.text.size();
                text.assign(event.text, 0, length);
                if (length != event.text.size()) {
                    text += "\n[output truncated in UI]";
                }
            }

            microcodex::CodexEvent copy{
                .type = event.type,
                .turn_id = event.turn_id,
                .call_id = event.call_id,
                .tool_name = event.tool_name,
                .text = std::move(text),
                .edit = event.edit,
                .succeeded = event.succeeded,
            };

            const std::lock_guard lock(mutex_);
            if (copy.type == microcodex::CodexEventType::TextDelta && !events_.empty() &&
                events_.back().type == microcodex::CodexEventType::TextDelta &&
                events_.back().turn_id == copy.turn_id) {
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

    std::vector<microcodex::CodexEvent> take() {
        std::vector<microcodex::CodexEvent> result;
        const std::lock_guard lock(mutex_);
        result.swap(events_);
        return result;
    }

    bool takeDroppedFlag() noexcept { return dropped_event_.exchange(false, std::memory_order_relaxed); }

private:
    std::mutex mutex_;
    std::vector<microcodex::CodexEvent> events_;
    std::atomic<bool> dropped_event_ = false;
};

struct TerminalGuard {
    TerminalGuard() = default;
    TerminalGuard(const TerminalGuard&) = delete;
    TerminalGuard& operator=(const TerminalGuard&) = delete;
    TerminalGuard(TerminalGuard&&) = delete;
    TerminalGuard& operator=(TerminalGuard&&) = delete;
    ~TerminalGuard() {
        microcodex::terminal::disableBracketedPaste();
        tb_shutdown();
    }
};

struct WrappedText {
    std::vector<std::string> lines;
    std::size_t cursor_line = 0;
    int cursor_column = 0;
};

std::size_t editBytes(const std::shared_ptr<const microcodex::EditResult>& edit) {
    if (!edit) return 0;
    std::size_t bytes = edit->path.size();
    for (const microcodex::EditHunk& hunk : edit->hunks) {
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

void trimTranscript(UiState& state) {
    while (state.transcript_bytes > maximum_transcript_bytes && state.transcript.size() > 1) {
        state.transcript_bytes -= entryBytes(state.transcript.front());
        state.transcript.pop_front();
        // Dropping the oldest entry renumbers every line after it.
        state.selection.reset();
    }
}

UiEntry& addEntry(UiState& state, UiEntry entry) {
    state.transcript_bytes += entryBytes(entry);
    state.transcript.push_back(std::move(entry));
    trimTranscript(state);
    return state.transcript.back();
}

void replaceEntryOutput(UiState& state, UiEntry& entry, std::string output) {
    state.transcript_bytes -= entry.output.size();
    entry.output = std::move(output);
    state.transcript_bytes += entry.output.size();
}

void replaceEntryEdit(UiState& state, UiEntry& entry, std::shared_ptr<const microcodex::EditResult> edit) {
    state.transcript_bytes -= editBytes(entry.edit);
    entry.edit = std::move(edit);
    state.transcript_bytes += editBytes(entry.edit);
}

void appendEntryText(UiState& state, UiEntry& entry, const std::string_view text) {
    entry.text.append(text);
    state.transcript_bytes += text.size();
}

UiEntry* findToolEntry(UiState& state, const std::string_view call_id) {
    for (auto& entry : std::ranges::reverse_view(state.transcript)) {
        if (entry.kind == EntryKind::Tool && entry.call_id == call_id) {
            return &entry;
        }
    }
    return nullptr;
}
// Adds one saved response item to the transcript: a message, a tool call, or
// the output of an earlier tool call. Other item types are skipped.
// The notice in a message that the session wrote to the model in the user's
// place. Empty for a message from the user.
std::string_view sessionNotice(const std::string_view message) {
    if (!message.starts_with("<turn_aborted>\n") && !message.starts_with("<background_command>\n")) return {};
    const std::size_t start = message.find('\n') + 1;
    return message.substr(start, message.rfind('\n') - start);
}

std::expected<void, std::string> addSavedItem(UiState& state, const microcodex::SavedTurn& turn,
                                              const std::string& item) {
    auto message = microcodex::responseMessage(item);
    if (!message) return std::unexpected(message.error());
    if (auto& value = *message; value) {
        if (state.has_hooks && value->role == "developer") return {};
        const bool user = value->role == "user";
        EntryKind kind = user ? EntryKind::User : EntryKind::Assistant;
        if (const std::string_view notice = sessionNotice(value->text); user && !notice.empty()) {
            kind = EntryKind::Notice;
            value->text = std::string(notice);
        }
        addEntry(state, {
                            .kind = kind,
                            .turn_id = turn.id,
                            .call_id = {},
                            .title = user ? "you" : "codex",
                            .text = std::move(value->text),
                            .output = {},
                            .markdown_cache = {},
                            .edit = {},
                        });
        return {};
    }

    auto call = microcodex::responseToolCall(item);
    if (!call) return std::unexpected(call.error());
    if (auto& value = *call; value) {
        addEntry(state, {
                            .kind = EntryKind::Tool,
                            .turn_id = turn.id,
                            .call_id = std::move(value->call_id),
                            .title = std::move(value->name),
                            .text = std::move(value->arguments),
                            .output = {},
                            .markdown_cache = {},
                            .finished = false,
                            .edit = {},
                        });
        return {};
    }

    auto output = microcodex::responseToolOutput(item);
    if (!output) return std::unexpected(output.error());
    if (auto& value = *output; value) {
        UiEntry* entry = findToolEntry(state, value->call_id);
        if (entry != nullptr) {
            replaceEntryOutput(state, *entry, std::move(value->output));
            entry->finished = true;
            entry->succeeded = !entry->output.starts_with("Error:");
        }
    }
    return {};
}

std::expected<void, std::string> loadSavedHistory(UiState& state, microcodex::CodexApi& api) {
    auto initialized = api.initializeConversation();
    if (!initialized) return std::unexpected(initialized.error());

    auto turns = api.readHistoryBefore(api.savedTurnCount(), maximum_transcript_bytes);
    if (!turns) return std::unexpected(turns.error());
    state.has_hooks = api.hasHooks();
    for (const microcodex::SavedTurn& turn : *turns) {
        for (const std::string& item : turn.items) {
            auto added = addSavedItem(state, turn, item);
            if (!added) return added;
        }
    }
    state.scroll = 0;
    state.dirty = true;
    return {};
}

void finishAssistantEntries(UiState& state, const std::string_view turn_id) {
    for (UiEntry& entry : state.transcript) {
        if (entry.kind == EntryKind::Assistant && entry.turn_id == turn_id) {
            entry.finished = true;
        }
    }
}

void addMessage(UiState& state, const EntryKind kind, const std::string_view text) {
    addEntry(state, {
                        .kind = kind,
                        .turn_id = {},
                        .call_id = {},
                        .title = kind == EntryKind::Error ? "error" : "notice",
                        .text = std::string(text),
                        .output = {},
                        .markdown_cache = {},
                        .edit = {},
                    });
}

void addNoticeOnce(UiState& state, const EntryKind kind, const std::string_view text) {
    if (!state.transcript.empty() && state.transcript.back().text == text) {
        return;
    }
    addMessage(state, kind, text);
}

void applyEvent(UiState& state, const microcodex::CodexEvent& event) {
    using microcodex::CodexEventType;

    switch (event.type) {
        case CodexEventType::TurnStarted:
            state.status = "Thinking...";
            // An interrupted turn's questions must not open after the next one.
            state.asked_questions.clear();
            state.turn_started_at = std::chrono::steady_clock::now();
            break;

        case CodexEventType::TextDelta:
            if (!state.transcript.empty() && state.transcript.back().kind == EntryKind::Assistant &&
                state.transcript.back().turn_id == event.turn_id && !state.transcript.back().finished) {
                appendEntryText(state, state.transcript.back(), event.text);
            } else {
                addEntry(state, {
                                    .kind = EntryKind::Assistant,
                                    .turn_id = event.turn_id,
                                    .call_id = {},
                                    .title = "codex",
                                    .text = event.text,
                                    .output = {},
                                    .markdown_cache = {},
                                    .finished = false,
                                    .edit = {},
                                });
            }
            break;

        case CodexEventType::ToolStarted:
            addEntry(state, {
                                .kind = EntryKind::Tool,
                                .turn_id = event.turn_id,
                                .call_id = event.call_id,
                                .title = event.tool_name,
                                .text = event.text,
                                .output = {},
                                .markdown_cache = {},
                                .finished = false,
                                .edit = {},
                            });
            state.status = concat({"Running ", event.tool_name, "..."});
            break;

        case CodexEventType::ToolFinished: {
            UiEntry* entry = findToolEntry(state, event.call_id);
            if (entry == nullptr) {
                entry = &addEntry(state, {
                                             .kind = EntryKind::Tool,
                                             .turn_id = event.turn_id,
                                             .call_id = event.call_id,
                                             .title = event.tool_name,
                                             .text = {},
                                             .output = {},
                                             .markdown_cache = {},
                                             .finished = false,
                                             .edit = {},
                                         });
            }
            // Keep the arguments received in ToolStarted. Codex's transcript
            // shows what was called and the result as two distinct rows.
            replaceEntryOutput(state, *entry, event.text);
            replaceEntryEdit(state, *entry, event.edit);
            entry->finished = true;
            entry->succeeded = event.succeeded;
            // A successful ask_user_question call has valid questions in its
            // arguments; they open when the turn ends.
            if (event.succeeded && event.tool_name == "ask_user_question") {
                if (auto questions = microcodex::readUserQuestions(microcodex::ToolArguments{entry->text})) {
                    state.asked_questions = std::move(*questions);
                }
            }
            state.status = event.succeeded ? "Tool completed" : "Tool failed";
            break;
        }

        case CodexEventType::TurnCompleted:
            // api.cpp turns endpoints that only provide a final message into
            // one TextDelta before emitting TurnCompleted. The queue therefore
            // omits the completion event's duplicate copy of the full answer.
            finishAssistantEntries(state, event.turn_id);
            state.status = "Ready";
            break;

        case CodexEventType::TurnInterrupted:
            finishAssistantEntries(state, event.turn_id);
            addNoticeOnce(state, EntryKind::Notice, event.text);
            state.status = "Turn interrupted";
            break;

        case CodexEventType::Steered: {
            const std::string_view notice = sessionNotice(event.text);
            if (notice.empty()) state.steering = false;
            addMessage(state, notice.empty() ? EntryKind::User : EntryKind::Notice,
                       notice.empty() ? event.text : notice);
            break;
        }

        case CodexEventType::HookMessage: addMessage(state, EntryKind::Notice, event.text); break;

        case CodexEventType::Error:
            finishAssistantEntries(state, event.turn_id);
            addNoticeOnce(state, EntryKind::Error, event.text);
            state.status = "Turn failed";
            break;
    }

    trimTranscript(state);
    state.dirty = true;
}

// Copies what the footer shows about the agent and its commands. Called after
// each event that can change it.
void refreshAgentStatus(UiState& state, microcodex::CodexApi& api) {
    state.active_model = api.model();
    state.active_effort = api.reasoningEffort();
    state.context_percent = api.contextPercent();
    state.background_commands = microcodex::backgroundCommands().size();
}

void applyPendingEvents(UiState& state, microcodex::CodexApi& api, PendingEvents& pending) {
    const std::vector<microcodex::CodexEvent> events = pending.take();
    for (const microcodex::CodexEvent& event : events) {
        applyEvent(state, event);
    }
    if (!events.empty()) refreshAgentStatus(state, api);
    if (pending.takeDroppedFlag()) {
        state.status = "A display update was dropped (out of memory)";
        state.dirty = true;
    }
}

// Tab stops are every four columns.
constexpr int tab_width = 4;

// Wraps composer text into terminal rows and records the row and column of
// the cursor. Each row starts from a prefix, and wrapping happens only once a
// row holds content beyond that prefix.
class TextWrapper {
public:
    TextWrapper(const std::string_view first_prefix, const int width, const std::string_view continuation_prefix)
        : width_(width),
          continuation_prefix_(continuation_prefix),
          line_(first_prefix),
          column_(textWidth(first_prefix)),
          content_start_(column_) {}

    WrappedText wrap(const std::string_view text, const std::size_t cursor) && {
        for (std::size_t offset = 0; offset < text.size();) {
            if (cursor == offset) {
                recordCursor();
            }

            auto [codepoint, length] = decodeCodepoint(text, offset);
            if (length == 0) {
                break;
            }
            appendCodepoint(codepoint, cursor == offset);
            offset += length;
        }

        if (cursor == text.size()) {
            recordCursor();
        }
        result_.lines.push_back(std::move(line_));
        return std::move(result_);
    }

private:
    void recordCursor() {
        if (!cursor_recorded_) {
            result_.cursor_line = result_.lines.size();
            result_.cursor_column = std::min(column_, std::max(0, width_ - 1));
            cursor_recorded_ = true;
        }
    }

    void startContinuation() {
        result_.lines.push_back(std::move(line_));
        line_.assign(continuation_prefix_);
        column_ = textWidth(continuation_prefix_);
        content_start_ = column_;
    }

    void appendTab() {
        const int spaces = tab_width - (column_ % tab_width);
        for (int index = 0; index < spaces; ++index) {
            if (column_ >= width_ && column_ > content_start_) {
                startContinuation();
            }
            line_ += ' ';
            ++column_;
        }
    }

    void appendCodepoint(std::uint32_t codepoint, const bool cursor_before) {
        if (codepoint == '\r') {
            return;
        }
        if (codepoint == '\n') {
            startContinuation();
            return;
        }
        if (codepoint == '\t') {
            appendTab();
            return;
        }

        int codepoint_width = tb_wcwidth(codepoint);
        if (codepoint_width < 0) {
            codepoint = 0xfffd;
            codepoint_width = 1;
        }
        if (codepoint_width > 0 && column_ + codepoint_width > width_ && column_ > content_start_) {
            startContinuation();
            if (cursor_before) {
                // A cursor before the character belongs on the wrapped
                // line, not beyond the right edge of the previous one.
                cursor_recorded_ = false;
                recordCursor();
            }
        }

        std::array<char, 7> utf8{};
        const int encoded = tb_utf8_unicode_to_char(utf8.data(), codepoint);
        if (encoded > 0) {
            line_.append(utf8.data(), static_cast<std::size_t>(encoded));
        }
        column_ += std::max(0, codepoint_width);
    }

    int width_;
    std::string_view continuation_prefix_;
    WrappedText result_;
    std::string line_;
    int column_ = 0;
    int content_start_ = 0;
    bool cursor_recorded_ = false;
};

WrappedText wrapText(const std::string_view text, const int width, const std::string_view first_prefix,
                     const std::string_view continuation_prefix, const std::size_t cursor = std::string_view::npos) {
    return TextWrapper(first_prefix, width, continuation_prefix).wrap(text, cursor);
}

void appendLines(std::vector<StyledLine>& destination, std::vector<StyledLine> source) {
    for (StyledLine& line : source) {
        destination.push_back(std::move(line));
    }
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
        if (auto questions = microcodex::readUserQuestions(microcodex::ToolArguments{entry.text})) {
            std::string asked = "Asked: ";
            for (const microcodex::UserQuestion& question : *questions) {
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
    auto command = microcodex::ToolArguments(entry.text).string("command");
    if (!command) {
        return std::nullopt;
    }
    return std::move(*command);
}

// One line of an edit diff: ' ' for context, '-' for removed, '+' for added.
struct DiffLine {
    std::string_view text;
    std::size_t number;
    char marker;
};

struct DiffColors {
    uintattr_t foreground = TB_DEFAULT;
    uintattr_t background = TB_DEFAULT;
};

DiffColors diffColors(const char marker) {
    if (marker == '+') return {.foreground = success_foreground, .background = added_background};
    if (marker == '-') return {.foreground = error_foreground, .background = removed_background};
    return {};
}

void appendDiffLine(std::vector<StyledLine>& lines, const std::size_t number_width, const DiffLine& line,
                    const int width) {
    const bool changed = line.marker == '+' || line.marker == '-';
    const DiffColors colors = diffColors(line.marker);
    std::string number = std::to_string(line.number);
    number.insert(0, number_width - number.size(), ' ');
    const StyledLine first = lineWithPrefix(
        {
            {.text = "    ", .foreground = TB_DEFAULT},
            {.text = number + " ", .foreground = muted_foreground | TB_DIM},
            {.text = std::string(1, line.marker), .foreground = colors.foreground},
        },
        colors.background, changed);
    const StyledLine continuation = lineWithPrefix(
        {
            {.text = std::string(4 + number_width + 2, ' '), .foreground = TB_DEFAULT},
        },
        colors.background, changed);
    appendLines(lines, wrapStyledText(line.text, width, first, continuation, colors.foreground));
}

void appendEditLines(std::vector<StyledLine>& lines, const microcodex::EditResult& edit, const int width) {
    std::size_t added = 0;
    std::size_t removed = 0;
    std::size_t maximum_line = 1;
    for (const microcodex::EditHunk& hunk : edit.hunks) {
        added += hunk.added_lines.size();
        removed += hunk.removed_lines.size();
        if (!hunk.removed_lines.empty()) {
            maximum_line = std::max(maximum_line, hunk.old_start + hunk.removed_lines.size() - 1);
        }
        if (!hunk.added_lines.empty()) {
            maximum_line = std::max(maximum_line, hunk.new_start + hunk.added_lines.size() - 1);
        }
        if (hunk.context_after) {
            maximum_line = std::max(maximum_line, hunk.new_start + hunk.added_lines.size());
        }
    }
    const std::size_t number_width = std::to_string(maximum_line).size();

    StyledLine header;
    appendSpan(header, "• ", muted_foreground | TB_DIM);
    appendSpan(header, "Edited ", TB_DEFAULT | TB_BOLD);
    appendSpan(header, edit.path);
    appendSpan(header, " (");
    appendSpan(header, "+" + std::to_string(added), success_foreground);
    appendSpan(header, " ");
    appendSpan(header, "-" + std::to_string(removed), error_foreground);
    appendSpan(header, ")");
    appendLines(lines, wrapStyledSpans(header.spans, width, StyledLine{},
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}})));

    for (std::size_t hunk_index = 0; hunk_index < edit.hunks.size(); ++hunk_index) {
        const microcodex::EditHunk& hunk = edit.hunks[hunk_index];
        if (hunk_index != 0) {
            StyledLine separator;
            appendSpan(separator, std::string(5 + number_width, ' '));
            appendSpan(separator, "⋮", muted_foreground | TB_DIM);
            lines.push_back(std::move(separator));
        }
        if (hunk.context_before) {
            appendDiffLine(lines, number_width,
                           {.text = *hunk.context_before, .number = hunk.new_start - 1, .marker = ' '}, width);
        }
        for (std::size_t index = 0; index < hunk.removed_lines.size(); ++index) {
            appendDiffLine(lines, number_width,
                           {.text = hunk.removed_lines[index], .number = hunk.old_start + index, .marker = '-'}, width);
        }
        for (std::size_t index = 0; index < hunk.added_lines.size(); ++index) {
            appendDiffLine(lines, number_width,
                           {.text = hunk.added_lines[index], .number = hunk.new_start + index, .marker = '+'}, width);
        }
        if (hunk.context_after) {
            appendDiffLine(
                lines, number_width,
                {.text = *hunk.context_after, .number = hunk.new_start + hunk.added_lines.size(), .marker = ' '},
                width);
        }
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

        StyledLine line{
            .spans = {},
            .background = source.background,
            .fill_background = source.fill_background,
        };
        appendSpan(line, first_content_line ? "• " : "  ", first_content_line ? muted_foreground | TB_DIM : TB_DEFAULT);
        first_content_line = false;
        for (const StyledSpan& span : source.spans) {
            appendSpan(line, span.text, span.foreground);
        }
        lines.push_back(std::move(line));
    }
}

std::vector<StyledLine> transcriptLines(UiState& state, const int width) {
    std::vector<StyledLine> lines;
    const UiEntry* previous_entry = nullptr;
    for (UiEntry& entry : state.transcript) {
        if (previous_entry != nullptr && previous_entry->kind == EntryKind::Tool && entry.kind == EntryKind::Tool) {
            // Tool output can be visually dense. Codex leaves a little
            // more air between consecutive calls than between other cells.
            lines.push_back({});
        }
        switch (entry.kind) {
            case EntryKind::User: {
                lines.push_back({
                    .spans = {},
                    .background = surface_background,
                    .fill_background = true,
                });
                const StyledLine first = lineWithPrefix({{.text = "› ", .foreground = TB_DEFAULT | TB_BOLD | TB_DIM}},
                                                        surface_background, true);
                const StyledLine continuation =
                    lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}, surface_background, true);
                appendLines(lines, wrapStyledText(entry.text, width, first, continuation));
                lines.push_back({
                    .spans = {},
                    .background = surface_background,
                    .fill_background = true,
                });
                lines.push_back({});
                break;
            }
            case EntryKind::Assistant:
                appendAssistantLines(lines, entry, width);
                lines.push_back({});
                break;
            case EntryKind::Tool:
                appendToolLines(lines, entry, width, state.tool_output_expanded);
                lines.push_back({});
                break;
            case EntryKind::Error:
                appendLines(lines, wrapStyledText(
                                       entry.text, width,
                                       lineWithPrefix({{.text = "✗ ", .foreground = error_foreground | TB_BOLD}}),
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}), error_foreground));
                lines.push_back({});
                break;
            case EntryKind::Notice:
                appendLines(lines, wrapStyledText(
                                       entry.text, width,
                                       lineWithPrefix({{.text = "• ", .foreground = muted_foreground | TB_DIM}}),
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}), muted_foreground));
                lines.push_back({});
                break;
        }
        previous_entry = &entry;
    }
    if (!lines.empty() && lines.back().spans.empty() && lines.back().background == TB_DEFAULT) {
        lines.pop_back();
    }
    return lines;
}

StyledLine workingLine(const UiState& state) {
    const auto elapsed = std::chrono::steady_clock::now() - state.turn_started_at;
    const auto elapsed_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const bool solid_bullet = ((elapsed_milliseconds / 600) % 2) == 0;
    StyledLine line;
    appendSpan(line, solid_bullet ? "• " : "◦ ", solid_bullet ? TB_DEFAULT : muted_foreground | TB_DIM);

    std::string_view label = "Working";
    if (state.work == Work::Compaction) label = "Compacting context";
    if (state.work == Work::ConversationList) label = "Loading conversations";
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
    appendSpan(
        line,
        concat({" (", std::to_string(seconds),
                state.steering ? "s • message waiting, esc to send it now)" : "s • esc / ctrl + c to interrupt)"}),
        muted_foreground | TB_DIM);
    return line;
}

// What the rows between the composer and the footer show.
enum class Overlay : std::uint8_t {
    None,
    CommandMenu,
    Picker,
    Question,
};

StyledLine footerLine(const UiState& state, const bool turn_active, const Overlay overlay) {
    StyledLine line;
    if (!turn_active && state.status != "Ready") {
        appendSpan(line, concat({"  ", state.status, "  ·  "}), muted_foreground);
    } else {
        appendSpan(line, "  ", muted_foreground);
    }
    appendSpan(line,
               concat({state.active_model, " ", state.active_effort, "  ·  ", std::to_string(state.context_percent),
                       "% context  ·  "}),
               muted_foreground);
    if (state.background_commands != 0) {
        appendSpan(line, std::to_string(state.background_commands) + " running /ps  ·  ", muted_foreground);
    }
    std::string_view keys = turn_active ? "esc / ctrl + c interrupt   ctrl + q quit"
                                        : "enter send   ctrl + j newline   ctrl + r reset   ctrl + d quit";
    if (overlay == Overlay::CommandMenu) {
        keys = "↑ / ↓ select   tab complete   enter run";
    } else if (overlay == Overlay::Picker) {
        keys = "↑ / ↓ select   enter choose   esc close";
    } else if (overlay == Overlay::Question && state.question) {
        const bool multi = state.question->questions[state.question->answers.size()].multi_select;
        keys = multi ? "↑ / ↓ select   space toggle   enter confirm   type for other   esc dismiss"
                     : "↑ / ↓ select   enter choose   type for other   esc dismiss";
    }
    appendSpan(line, keys, muted_foreground | TB_DIM);
    if (state.scroll != 0) {
        appendSpan(line, "   scroll " + std::to_string(state.scroll), muted_foreground | TB_DIM);
    }
    return line;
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

// Index of the first of `rows` visible entries, chosen to keep the selected
// entry on screen.
std::size_t overlayWindowStart(const std::size_t selected, const std::size_t rows) {
    return selected >= rows ? selected - rows + 1 : 0;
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

void appendOverlayRow(std::vector<StyledLine>& lines, const bool selected, const std::string_view label,
                      const std::size_t label_width, const std::string_view description, const int width) {
    StyledLine prefix;
    appendSpan(prefix, selected ? "› " : "  ", selected ? TB_DEFAULT | TB_BOLD : muted_foreground);
    std::string padded(label);
    padded.resize(std::max(label_width, label.size()) + 3, ' ');
    appendSpan(prefix, padded, selected ? TB_DEFAULT | TB_BOLD : TB_DEFAULT);
    const StyledSpan text{.text = std::string(description), .foreground = muted_foreground};
    appendWrappedAfter(lines, prefix, {&text, 1}, width);
}

// The question being answered, its options and the "Other" row.
std::vector<StyledLine> questionLines(const OpenQuestions& open, const int width) {
    std::vector<StyledLine> lines;
    const microcodex::UserQuestion& question = open.questions[open.answers.size()];
    StyledLine prefix;
    if (!question.header.empty())
        appendSpan(prefix, concat({"  [", question.header, "]"}), question_foreground | TB_BOLD);
    appendSpan(prefix, "  ", TB_DEFAULT);
    StyledLine text;
    appendSpan(text, question.question, TB_DEFAULT | TB_BOLD);
    if (open.questions.size() > 1) {
        appendSpan(
            text,
            concat({"  (", std::to_string(open.answers.size() + 1), "/", std::to_string(open.questions.size()), ")"}),
            muted_foreground);
    }
    appendWrappedAfter(lines, prefix, text.spans, width);
    std::size_t label_width = 0;
    for (const microcodex::QuestionOption& option : question.options) {
        label_width = std::max(label_width, option.label.size());
    }
    for (std::size_t index = 0; index < question.options.size(); ++index) {
        std::string label = std::to_string(index + 1) + ". ";
        if (question.multi_select) label += open.checked[index] ? "[x] " : "[ ] ";
        label += question.options[index].label;
        appendOverlayRow(lines, index == open.selected, label, label_width + (question.multi_select ? 7 : 3),
                         question.options[index].description, width);
    }
    const bool on_other = open.selected == question.options.size();
    StyledLine other;
    appendSpan(other, on_other ? "› " : "  ", on_other ? TB_DEFAULT | TB_BOLD : muted_foreground);
    appendSpan(other,
               std::to_string(question.options.size() + 1) + ". Other: ", on_other ? TB_DEFAULT | TB_BOLD : TB_DEFAULT);
    const StyledSpan answer{
        .text = open.other.empty() ? "type your own answer" : open.other + (on_other ? "▏" : ""),
        .foreground = static_cast<uintattr_t>(open.other.empty() ? muted_foreground | TB_DIM : TB_DEFAULT)};
    appendWrappedAfter(lines, other, {&answer, 1}, width);
    return lines;
}

// The open questions or picker, or the commands matching the composer
// input, wrapped to the terminal width.
std::vector<StyledLine> overlayLines(const UiState& state, const microcodex::SlashCommandRegistry& commands,
                                     const int width) {
    if (state.question) return questionLines(*state.question, width);
    std::vector<StyledLine> lines;
    if (state.picker) {
        const microcodex::OpenPicker& picker = *state.picker;
        const StyledSpan title{.text = picker.title, .foreground = TB_DEFAULT | TB_BOLD};
        appendWrappedAfter(lines, lineWithPrefix({{.text = "  "}}), {&title, 1}, width);
        std::size_t label_width = 0;
        for (const microcodex::PickerOption& option : picker.options) {
            label_width = std::max(label_width, option.label.size());
        }
        const std::size_t rows = std::min(picker.options.size(), maximum_overlay_rows);
        const std::size_t start = overlayWindowStart(picker.selected, rows);
        for (std::size_t index = start; index < start + rows; ++index) {
            const microcodex::PickerOption& option = picker.options[index];
            appendOverlayRow(lines, index == picker.selected, option.label, label_width, option.description, width);
        }
        return lines;
    }

    const std::vector<const microcodex::SlashCommand*> matches = commands.completions(state.composer.text());
    if (matches.empty()) return lines;
    std::vector<std::string> labels;
    std::size_t label_width = 0;
    for (const microcodex::SlashCommand* command : matches) {
        std::string label = "/" + std::string(command->name());
        if (!command->argumentHint().empty()) label += " " + std::string(command->argumentHint());
        label_width = std::max(label_width, label.size());
        labels.push_back(std::move(label));
    }
    const std::size_t selected = std::min(state.command_selection, matches.size() - 1);
    const std::size_t rows = std::min(matches.size(), maximum_overlay_rows);
    const std::size_t start = overlayWindowStart(selected, rows);
    for (std::size_t index = start; index < start + rows; ++index) {
        appendOverlayRow(lines, index == selected, labels[index], label_width, matches[index]->description(), width);
    }
    return lines;
}

int renderWorkingFrame(const UiState& state) {
    if (state.working_row < 0 || state.working_row >= tb_height()) {
        return TB_OK;
    }
    StyledLine line = workingLine(state);
    line.fill_background = true;
    drawLine(state.working_row, line, tb_width());
    return tb_present();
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

ComposerLayout composerLayout(const WrappedText& prompt, const int height, const bool turn_active,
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
        layout.prompt_start = std::min(prompt.cursor_line, last_start);
        if (prompt.cursor_line >= layout.prompt_start + prompt_rows) {
            layout.prompt_start = prompt.cursor_line - prompt_rows + 1;
        }
    }
    // The overlay takes what is left, keeping one transcript row.
    const int free_rows = std::max(0, height - layout.lowerRows() - 1);
    layout.overlay_rows = static_cast<int>(std::min(overlay_lines, static_cast<std::size_t>(free_rows)));
    return layout;
}

// Shows the selected transcript cells in reverse video.
void highlightSelection(const UiState& state, const int width) {
    if (!state.selection || !state.selection->moved) return;
    const TranscriptView& view = state.transcript_view;
    const TextPoint start = state.selection->start();
    const TextPoint end = state.selection->end();
    for (int row = std::max(0, view.first_row); row < view.rows; ++row) {
        const std::size_t line = view.first_line + static_cast<std::size_t>(row - view.first_row);
        if (line < start.line || line > end.line) continue;
        const int first_column = line == start.line ? start.column : 0;
        const int last_column = line == end.line ? std::min(end.column, width - 1) : width - 1;
        for (int column = first_column; column <= last_column; ++column) {
            tb_cell* cell = nullptr;
            if (tb_get_cell(column, row, 1, &cell) == TB_OK && cell != nullptr) cell->fg |= TB_REVERSE;
        }
    }
}

// Draws the bottom of the transcript into the body rows, honoring and
// clamping the scroll offset.
void drawTranscript(const int body_rows, UiState& state, const int width) {
    const std::vector<StyledLine> transcript = transcriptLines(state, width);
    const auto visible_rows = static_cast<std::size_t>(body_rows);
    const std::size_t maximum_scroll = transcript.size() > visible_rows ? transcript.size() - visible_rows : 0;
    state.scroll = std::min(state.scroll, maximum_scroll);

    const std::size_t transcript_end = transcript.size() - state.scroll;
    const std::size_t transcript_start = transcript_end > visible_rows ? transcript_end - visible_rows : 0;
    const int first_row = body_rows - static_cast<int>(transcript_end - transcript_start);
    state.transcript_view = {
        .first_line = transcript_start,
        .line_count = transcript.size(),
        .first_row = first_row,
        .rows = body_rows,
    };
    int row = first_row;
    for (std::size_t index = transcript_start; index < transcript_end; ++index, ++row) {
        if (row >= 0) {
            drawLine(row, transcript[index], width);
        }
    }
    highlightSelection(state, width);
}

void drawPrompt(const UiState& state, const WrappedText& prompt, const ComposerLayout& layout, const int prompt_top,
                const int width) {
    for (int prompt_row = 0; prompt_row < layout.prompt_rows; ++prompt_row) {
        const std::size_t index = layout.prompt_start + static_cast<std::size_t>(prompt_row);
        StyledLine line{
            .spans = {},
            .background = surface_background,
            .fill_background = true,
        };
        if (index == 0 && prompt.lines[index].starts_with("›")) {
            appendSpan(line, "›", TB_DEFAULT | TB_BOLD);
            appendSpan(line, std::string_view(prompt.lines[index]).substr(3));
        } else {
            appendSpan(line, prompt.lines[index]);
        }
        if (state.composer.text().empty() && index == 0) {
            appendSpan(line, "Ask MicroCodex to do anything", muted_foreground | TB_DIM);
        }
        drawLine(prompt_top + prompt_row, line, width);
    }
}

int render(UiState& state, const microcodex::SlashCommandRegistry& commands, const bool turn_active) {
    const int width = tb_width();
    const int height = tb_height();
    if (width <= 0 || height <= 0) {
        return TB_OK;
    }

    int result = tb_clear();
    if (result != TB_OK) {
        return result;
    }

    const WrappedText prompt = wrapText(state.composer.text(), width, "› ", "  ", state.composer.cursor());
    const std::vector<StyledLine> overlay = overlayLines(state, commands, width);
    const ComposerLayout layout = composerLayout(prompt, height, turn_active, overlay.size());
    const int body_rows = std::max(0, height - layout.lowerRows());
    drawTranscript(body_rows, state, width);

    if (layout.working_rows != 0) {
        state.working_row = body_rows + 1;
        drawLine(state.working_row, workingLine(state), width);
    } else {
        state.working_row = -1;
    }

    const int composer_top = body_rows + layout.working_rows + layout.composer_spacer_rows;
    for (int composer_row = 0; composer_row < layout.composer_padding + layout.prompt_rows; ++composer_row) {
        drawLine(composer_top + composer_row, {.spans = {}, .background = surface_background, .fill_background = true},
                 width);
    }
    const int prompt_top = composer_top + (layout.composer_padding / 2);
    drawPrompt(state, prompt, layout, prompt_top, width);

    const int overlay_top = composer_top + layout.composer_padding + layout.prompt_rows;
    for (int overlay_row = 0; overlay_row < layout.overlay_rows; ++overlay_row) {
        drawLine(overlay_top + overlay_row, overlay[static_cast<std::size_t>(overlay_row)], width);
    }

    if (layout.footer_rows != 0) {
        Overlay shown = Overlay::None;
        if (state.question) {
            shown = Overlay::Question;
        } else if (state.picker) {
            shown = Overlay::Picker;
        } else if (!overlay.empty()) {
            shown = Overlay::CommandMenu;
        }
        drawLine(height - 1, footerLine(state, turn_active, shown), width);
    }

    const std::size_t visible_cursor_line = prompt.cursor_line - layout.prompt_start;
    tb_set_cursor(
        prompt.cursor_column,
        prompt_top + static_cast<int>(std::min(visible_cursor_line, static_cast<std::size_t>(layout.prompt_rows - 1))));
    result = tb_present();
    if (result == TB_OK) {
        state.dirty = false;
    }
    return result;
}

void setComposerText(UiState& state, std::string text) {
    state.composer.setText(std::move(text));
    state.dirty = true;
}

// All work owns the same worker slot, so quit and command refusal work the
// same for a turn, a manual compaction and the conversation list.
void startWorker(UiState& state, TurnWorker& turn, std::string message, const Work work = Work::Turn) {
    try {
        turn.start(std::move(message), work);
        state.work = work;
        state.turn_started_at = std::chrono::steady_clock::now();
        state.status = work == Work::Turn ? "Starting turn..." : "Running command...";
    } catch (const std::exception& error) {
        state.status = work == Work::Turn ? "Could not start turn" : "Could not start the command";
        addNoticeOnce(state, EntryKind::Error, concat({state.status, ": ", error.what()}));
    }
    state.dirty = true;
}

void sendMessage(UiState& state, TurnWorker& turn, std::string message);

// Starts a turn with the composer's message, or steers the running one.
void startTurn(UiState& state, microcodex::CodexApi& api, TurnWorker& turn) {
    state.dirty = true;
    if (state.composer.text().empty()) {
        state.status = "Enter a message first";
        return;
    }

    std::string message = state.composer.message();
    if (turn.active()) {
        // Only a turn reads messages. Otherwise the input stays in the composer.
        if (state.work != Work::Turn || !api.steer(message)) return;
        state.steering = true;
    } else {
        sendMessage(state, turn, std::move(message));
    }
    state.composer.clear();
}

void sendMessage(UiState& state, TurnWorker& turn, std::string message) {
    state.scroll = 0;
    addMessage(state, EntryKind::User, message);
    startWorker(state, turn, std::move(message));
}

// While no turn runs, a background command that ended starts one, but not
// under an open picker or question.
void reportEndedCommand(UiState& state, microcodex::CodexApi& api, TurnWorker& turn) {
    if (turn.active() || state.picker || state.question) return;
    std::string news = api.takeSteer({}, true);
    if (!news.empty()) startWorker(state, turn, std::move(news));
}

void openConversationPicker(UiState& state, const microcodex::CodexApi& api,
                            const microcodex::ConversationList& recent);

void collectFinishedTurn(UiState& state, microcodex::CodexApi& api, PendingEvents& pending, TurnWorker& turn) {
    if (!turn.ready()) {
        return;
    }

    try {
        auto result = turn.collect();
        // All normal terminal events are emitted before sendUserMessage()
        // returns. Drain once more before deciding whether an error still
        // needs to be displayed.
        applyPendingEvents(state, api, pending);
        if (state.work != Work::Turn) {
            state.status = "Ready";
            if (!result) {
                addMessage(state, EntryKind::Error, result.error());
            } else if (state.work == Work::Compaction) {
                addMessage(state, EntryKind::Notice, "Context compacted");
            } else {
                openConversationPicker(state, api, turn.takeConversations());
            }
        } else if (!result) {
            state.asked_questions.clear();
            addNoticeOnce(state, EntryKind::Error, result.error());
            if (state.status != "Turn interrupted") {
                state.status = "Turn failed";
            }
        }
    } catch (const std::exception& error) {
        addNoticeOnce(state, EntryKind::Error, std::string("Turn task failed: ") + error.what());
        state.status = "Turn failed";
    } catch (...) {
        addNoticeOnce(state, EntryKind::Error, "Turn task failed");
        state.status = "Turn failed";
    }

    refreshAgentStatus(state, api);
    state.dirty = true;
    // A turn that failed or was interrupted cleared its questions above.
    if (!state.asked_questions.empty()) {
        OpenQuestions open{.questions = std::move(state.asked_questions)};
        state.asked_questions.clear();
        open.checked.assign(open.questions.front().options.size(), false);
        state.question = std::move(open);
    }
}

void resetConversation(UiState& state, microcodex::CodexApi& api, const TurnWorker& turn) {
    if (turn.active()) {
        state.status = "Interrupt the active turn before resetting";
        state.dirty = true;
        return;
    }

    auto reset = api.resetConversation();
    if (!reset) {
        state.status = reset.error();
    } else {
        state.transcript.clear();
        state.transcript_bytes = 0;
        state.scroll = 0;
        state.status = "Conversation reset";
    }
    refreshAgentStatus(state, api);
    state.dirty = true;
}

// The start of a message, as shown in a picker.
std::string pickerLine(const std::string_view message) {
    constexpr std::size_t maximum_bytes = 100;
    std::string line(message.substr(0, message.find('\n')));
    if (line.size() > maximum_bytes) line.resize(microcodex::ui::previousUtf8(line, maximum_bytes));
    return line;
}

// Opens `picker`, or shows `empty` as an error when it has no options.
void openPicker(UiState& state, microcodex::OpenPicker picker, const std::string_view empty) {
    if (picker.options.empty()) {
        addMessage(state, EntryKind::Error, empty);
    } else {
        state.picker = std::move(picker);
    }
}

// Opens a picker of recent user messages; choosing one runs /rewind or /fork with its turn.
void openTurnPicker(UiState& state, const microcodex::CodexApi& api, const bool fork) {
    auto turns = api.readHistoryBefore(api.savedTurnCount(), std::size_t{64} * 1024);
    microcodex::OpenPicker picker{.title = fork ? "Fork from" : "Rewind to", .options = {}, .selected = 0};
    if (turns) {
        for (const microcodex::SavedTurn& saved : *turns) {
            auto message = microcodex::responseMessage(saved.items.front());
            if (!message) continue;
            const std::optional<microcodex::ResponseMessage>& value = *message;
            // A background command that ended started the turn, not the user.
            if (!value || !sessionNotice(value->text).empty()) continue;
            picker.options.push_back({.label = pickerLine(value->text),
                                      .description = "turn " + std::to_string(saved.number),
                                      .command = (fork ? "/fork " : "/rewind ") + std::to_string(saved.number)});
        }
    }
    if (!picker.options.empty()) picker.selected = picker.options.size() - 1;
    openPicker(state, std::move(picker),
               fork ? "There is no earlier message to fork from" : "There is no earlier message to rewind to");
}

// Asks whether the files go back too, when saved turn `turn` has a workspace
// snapshot. Returns false when there is nothing to ask.
bool askToRestoreFiles(UiState& state, const microcodex::CodexApi& api, const std::uint64_t turn, const bool fork) {
    if (turn > api.savedTurnCount()) return false;
    auto saved = api.readHistoryBefore(static_cast<std::size_t>(turn), 1);
    if (!saved || saved->empty() || saved->back().snapshot.empty()) return false;
    const std::string command = (fork ? "/fork " : "/rewind ") + std::to_string(turn);
    state.picker = microcodex::OpenPicker{
        .title = "Files",
        .options = {{.label = "Chat and files",
                     .description = "files go back to how they were before this turn",
                     .command = command + " files"},
                    {.label = "Chat only", .description = "files stay as they are now", .command = command + " chat"}},
        .selected = 0};
    return true;
}

void reloadTranscript(UiState& state, microcodex::CodexApi& api) {
    state.transcript.clear();
    state.transcript_bytes = 0;
    auto loaded = loadSavedHistory(state, api);
    if (!loaded) addMessage(state, EntryKind::Error, loaded.error());
}

// Opens a picker of the conversations the worker found, except the open one;
// choosing one runs /resume with its ID.
void openConversationPicker(UiState& state, const microcodex::CodexApi& api,
                            const microcodex::ConversationList& recent) {
    microcodex::OpenPicker picker{.title = "Resume", .options = {}, .selected = 0};
    for (const auto& [last_used, conversation] : recent) {
        if (conversation.metadata.id == api.conversationId()) continue;
        std::time_t age = (std::time(nullptr) - conversation.last_used) / 60;
        char unit = 'm';
        if (age >= 60) {
            age /= 60;
            unit = 'h';
            if (age >= 24) {
                age /= 24;
                unit = 'd';
            }
        }
        picker.options.push_back({.label = std::to_string(age) + unit + " ago",
                                  .description = pickerLine(conversation.message),
                                  .command = "/resume " + conversation.metadata.id});
    }
    openPicker(state, std::move(picker), "There is no earlier conversation in this directory");
}

// Without an ID, has the worker list this directory's conversations for the
// picker, because that reads a file for each one.
void resumeConversation(UiState& state, microcodex::CodexApi& api, TurnWorker& turn, const std::string& id) {
    if (turn.active()) {
        addMessage(state, EntryKind::Error, "Cannot resume while a turn is running");
        return;
    }
    if (id.empty()) {
        startWorker(state, turn, {}, Work::ConversationList);
        return;
    }
    auto resumed = api.resumeConversation(id);
    if (!resumed) {
        addMessage(state, EntryKind::Error, resumed.error());
        return;
    }
    reloadTranscript(state, api);
    state.status = "Conversation resumed";
}

// Without a turn, opens a picker of recent user messages. With one whose
// files can be restored, asks whether they should be. Then rewinds or forks
// the agent, reloads the transcript and puts that message in the composer.
void rewindConversation(UiState& state, microcodex::CodexApi& api, const TurnWorker& turn,
                        const microcodex::RewindConversation& rewind) {
    if (turn.active()) {
        addMessage(state, EntryKind::Error,
                   rewind.fork ? "Cannot fork while a turn is running" : "Cannot rewind while a turn is running");
        return;
    }
    if (!rewind.turn) {
        openTurnPicker(state, api, rewind.fork);
        return;
    }
    const std::uint64_t target = *rewind.turn;
    if (!rewind.restore_files && askToRestoreFiles(state, api, target, rewind.fork)) return;
    const bool restore_files = rewind.restore_files.value_or(false);

    const std::optional<std::string> previous_id = api.conversationId();
    auto text = api.rewindConversation(target, restore_files, rewind.fork);
    if (!text) {
        addMessage(state, EntryKind::Error, text.error());
        return;
    }
    reloadTranscript(state, api);
    if (rewind.fork && previous_id) {
        addMessage(state, EntryKind::Notice,
                   concat({"Forked from conversation ", *previous_id, " at turn ", std::to_string(target),
                           ". Resume the original with: microcodex resume ", *previous_id}));
    }
    setComposerText(state, std::move(*text));
    state.status = (rewind.fork ? "Forked at turn " : "Rewound to turn ") + std::to_string(target) +
                   (restore_files ? ", files restored" : "");
}

template <typename... Handlers>
struct Overloaded : Handlers... {
    using Handlers::operator()...;
};

// The only place slash-command effects are carried out.
void applyCommandEffect(UiState& state, microcodex::CodexApi& api, TurnWorker& turn, microcodex::CommandEffect effect) {
    std::visit(Overloaded{
                   [&state](microcodex::ShowNotice& notice) { addMessage(state, EntryKind::Notice, notice.text); },
                   [&state](microcodex::ShowError& error) { addMessage(state, EntryKind::Error, error.text); },
                   [&state](microcodex::SetComposerText& draft) { setComposerText(state, std::move(draft.text)); },
                   [&](microcodex::ResetConversation& /*reset*/) { resetConversation(state, api, turn); },
                   [&](microcodex::CompactConversation& /*compact*/) {
                       if (turn.active()) {
                           addMessage(state, EntryKind::Error, "Cannot compact context while a turn is running");
                           return;
                       }
                       startWorker(state, turn, {}, Work::Compaction);
                   },
                   [&](microcodex::RewindConversation& rewind) { rewindConversation(state, api, turn, rewind); },
                   [&](microcodex::ResumeConversation& resume) { resumeConversation(state, api, turn, resume.id); },
                   [&state](microcodex::StopBackgroundCommand& stop) {
                       if (!microcodex::stopBackgroundCommand(stop.pid)) {
                           addMessage(state, EntryKind::Error,
                                      concat({"No background command ", std::to_string(stop.pid), " is running"}));
                       }
                   },
                   [&state](microcodex::Quit& /*quit*/) { state.quitting = true; },
                   [&state](microcodex::OpenPicker& picker) {
                       if (picker.options.empty()) return;
                       picker.selected = std::min(picker.selected, picker.options.size() - 1);
                       state.picker = std::move(picker);
                   },
                   [&](microcodex::UpdateApi& update) {
                       // The worker thread owns the agent during a turn.
                       if (turn.active()) {
                           addMessage(state, EntryKind::Error, "The agent cannot change while a turn is running");
                           return;
                       }
                       auto result = update.apply(api);
                       addMessage(state, result ? EntryKind::Notice : EntryKind::Error,
                                  result ? *result : result.error());
                   },
               },
               effect);
}

microcodex::CommandSnapshot commandSnapshot(const microcodex::CodexApi& api, const TurnWorker& turn) {
    microcodex::CommandSnapshot snapshot{
        .turn_running = turn.active(), .agent = std::nullopt, .background = microcodex::backgroundCommands()};
    if (!snapshot.turn_running) {
        if (auto status = api.status()) snapshot.agent = std::move(*status);
    }
    return snapshot;
}

// Runs `line` when it names a registered command. Returns false otherwise,
// so the caller can send it as a message.
bool runCommand(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                const microcodex::SlashCommandRegistry& commands, const std::string& line) {
    std::optional<std::vector<microcodex::CommandEffect>> effects = commands.dispatch(line, commandSnapshot(api, turn));
    if (!effects) return false;
    state.composer.clear();
    state.scroll = 0;
    for (microcodex::CommandEffect& effect : *effects) {
        applyCommandEffect(state, api, turn, std::move(effect));
    }
    refreshAgentStatus(state, api);
    state.dirty = true;
    return true;
}

void submitInput(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                 const microcodex::SlashCommandRegistry& commands) {
    if (state.composer.text().starts_with('/') && runCommand(state, api, turn, commands, state.composer.message())) {
        return;
    }
    startTurn(state, api, turn);
}

// The selected part of the transcript line at `index`.
std::string lineText(const StyledLine& line, const TextSelection& selection, const std::size_t index) {
    const TextPoint start = selection.start();
    const TextPoint end = selection.end();
    const int first_column = index == start.line ? start.column : 0;
    const int last_column = index == end.line ? end.column : std::numeric_limits<int>::max();
    std::string text;
    int column = 0;
    for (const StyledSpan& span : line.spans) {
        for (std::size_t offset = 0; offset < span.text.size() && column <= last_column;) {
            const auto [codepoint, length] = microcodex::ui::decodeCodepoint(span.text, offset);
            if (length == 0) break;
            if (column >= first_column) text.append(span.text, offset, length);
            column += std::max(0, tb_wcwidth(codepoint));
            offset += length;
        }
    }
    // The terminal pads rows with spaces; a copy should not keep them.
    text.erase(text.find_last_not_of(' ') + 1);
    return text;
}

std::string selectedText(UiState& state, const TextSelection& selection) {
    const std::vector<StyledLine> transcript = transcriptLines(state, tb_width());
    const TextPoint start = selection.start();
    const TextPoint end = selection.end();
    std::string text;
    for (std::size_t line = start.line; line <= end.line && line < transcript.size(); ++line) {
        if (line != start.line) text += '\n';
        text += lineText(transcript[line], selection, line);
    }
    return text;
}

std::string base64(const std::string_view bytes) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const std::size_t count = std::min<std::size_t>(3, bytes.size() - index);
        std::uint32_t group = 0;
        for (std::size_t byte = 0; byte < 3; ++byte) {
            group <<= 8U;
            if (byte < count) group |= static_cast<unsigned char>(bytes[index + byte]);
        }
        for (std::size_t digit = 0; digit < 4; ++digit) {
            encoded += digit <= count ? alphabet[(group >> (18 - (6 * digit))) & 63U] : '=';
        }
    }
    return encoded;
}

// Puts `text` on the clipboard two ways. The OSC 52 escape asks the terminal
// to do it, which also works over SSH, but not every terminal supports it.
// On the user's own desktop the system tools do the same; the shell picks
// the first one present and drains the input when there is none.
void copyToClipboard(const std::string_view text) {
    const std::string osc52 = concat({"\x1b]52;c;", base64(text), "\x07"});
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

// The transcript point under screen cell (x, y), clamped to the transcript.
std::optional<TextPoint> transcriptPoint(const UiState& state, const int x, const int y) {
    const TranscriptView& view = state.transcript_view;
    if (view.line_count == 0 || view.first_line >= view.line_count) return std::nullopt;
    if (y < std::max(0, view.first_row)) return TextPoint{.line = view.first_line, .column = 0};
    const std::size_t last_line =
        std::min(view.line_count, view.first_line + static_cast<std::size_t>(view.rows - view.first_row)) - 1;
    if (y >= view.rows) return TextPoint{.line = last_line, .column = std::numeric_limits<int>::max()};
    return TextPoint{.line = view.first_line + static_cast<std::size_t>(y - view.first_row), .column = std::max(0, x)};
}

// A left press clears the old selection and, on the transcript, anchors a
// new one there.
void startSelection(UiState& state, const tb_event& event) {
    if (state.selection && state.selection->moved) state.dirty = true;
    state.selection.reset();
    if (event.y >= state.transcript_view.rows) return;
    if (auto point = transcriptPoint(state, event.x, event.y)) {
        state.selection = TextSelection{.anchor = *point, .head = *point};
    }
}

// Moves the selection's free end. Dragging past the top or bottom of the
// transcript scrolls it by a line.
void dragSelection(UiState& state, TextSelection& selection, const tb_event& event) {
    const TranscriptView& view = state.transcript_view;
    if (event.y <= std::max(0, view.first_row) && view.first_line > 0) {
        ++state.scroll;
        selection.head = {.line = view.first_line - 1, .column = 0};
    } else if (event.y >= view.rows && state.scroll > 0) {
        --state.scroll;
        selection.head = {.line = view.first_line + static_cast<std::size_t>(view.rows - view.first_row),
                          .column = std::numeric_limits<int>::max()};
    } else if (auto point = transcriptPoint(state, event.x, event.y)) {
        selection.head = *point;
    }
    selection.moved = selection.moved || selection.head != selection.anchor;
    state.dirty = true;
}

// Letting go copies the selection, which stays highlighted until the next
// click or key. A click that never moved selects nothing.
void finishSelection(UiState& state, TextSelection& selection) {
    selection.dragging = false;
    if (!selection.moved) {
        state.selection.reset();
        return;
    }
    const std::string text = selectedText(state, selection);
    if (!text.empty()) {
        copyToClipboard(text);
        state.status = "Copied to clipboard";
    }
    state.dirty = true;
}

// The mouse wheel scrolls; every other mouse event belongs to selection.
bool handleMouseSelection(UiState& state, const tb_event& event) {
    if (event.key == TB_KEY_MOUSE_WHEEL_UP || event.key == TB_KEY_MOUSE_WHEEL_DOWN) return false;
    const bool motion = (event.mod & TB_MOD_MOTION) != 0;
    if (event.key == TB_KEY_MOUSE_LEFT && !motion) {
        startSelection(state, event);
    } else if (state.selection && state.selection->dragging) {
        if (event.key == TB_KEY_MOUSE_LEFT) dragSelection(state, *state.selection, event);
        if (event.key == TB_KEY_MOUSE_RELEASE) finishSelection(state, *state.selection);
    }
    return true;
}

bool isScrollKey(const tb_event& event) {
    return event.key == TB_KEY_PGUP || event.key == TB_KEY_PGDN || event.key == TB_KEY_MOUSE_WHEEL_UP ||
           event.key == TB_KEY_MOUSE_WHEEL_DOWN;
}

// Records the answer to the current question. After the last one, closes
// the panel and sends all answers as the next user message. The composer
// keeps any draft.
void answerQuestion(UiState& state, OpenQuestions& open, TurnWorker& turn) {
    const microcodex::UserQuestion& question = open.questions[open.answers.size()];
    std::string answer;
    if (question.multi_select) {
        for (std::size_t index = 0; index < question.options.size(); ++index) {
            if (!open.checked[index]) continue;
            if (!answer.empty()) answer += ", ";
            answer += question.options[index].label;
        }
        if (!open.other.empty()) answer += (answer.empty() ? "" : ", ") + open.other;
    } else if (open.selected < question.options.size()) {
        answer = question.options[open.selected].label;
    } else {
        answer = open.other;
    }
    if (answer.empty()) return;
    open.answers.push_back(std::move(answer));
    open.other.clear();
    open.selected = 0;
    if (open.answers.size() < open.questions.size()) {
        open.checked.assign(open.questions[open.answers.size()].options.size(), false);
        return;
    }
    std::string message = "My answers to your questions:";
    for (std::size_t index = 0; index < open.questions.size(); ++index) {
        message += "\n- " + open.questions[index].question + " " + open.answers[index];
    }
    state.question.reset();
    sendMessage(state, turn, std::move(message));
}

// The open questions are modal like a picker. Up and Down select, a digit
// picks its option (or toggles it with multiSelect), any other text goes to
// the "Other" row, and Esc or Ctrl-C closes the panel so the user can write
// a message instead.
bool handleQuestionKey(UiState& state, TurnWorker& turn, const tb_event& event) {
    if (!state.question || event.key == TB_KEY_CTRL_Q || event.key == TB_KEY_CTRL_L || isScrollKey(event)) {
        return false;
    }
    OpenQuestions& open = *state.question;
    const microcodex::UserQuestion& question = open.questions[open.answers.size()];
    const std::size_t options = question.options.size();
    const bool on_other = open.selected == options;
    const bool digit = !on_other && event.ch >= '1' && event.ch <= '1' + options;
    if (event.key == TB_KEY_ARROW_UP) {
        open.selected = open.selected == 0 ? options : open.selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        open.selected = open.selected == options ? 0 : open.selected + 1;
    } else if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        state.question.reset();
        state.status = "Questions dismissed";
    } else if (event.key == TB_KEY_ENTER) {
        answerQuestion(state, open, turn);
    } else if (event.key == TB_KEY_BACKSPACE || event.key == TB_KEY_BACKSPACE2) {
        if (!open.other.empty()) open.other.erase(microcodex::ui::previousUtf8(open.other, open.other.size()));
    } else if (question.multi_select && !on_other && event.ch == ' ') {
        open.checked[open.selected] = !open.checked[open.selected];
    } else if (digit) {
        open.selected = event.ch - '1';
        if (open.selected < options && question.multi_select) {
            open.checked[open.selected] = !open.checked[open.selected];
        } else if (open.selected < options) {
            answerQuestion(state, open, turn);
        }
    } else if (event.ch != 0 && tb_iswprint(event.ch) != 0) {
        open.selected = options;
        std::array<char, 8> bytes{};
        const int length = tb_utf8_unicode_to_char(bytes.data(), event.ch);
        open.other.append(bytes.data(), static_cast<std::size_t>(std::max(0, length)));
    }
    state.dirty = true;
    return true;
}

// An open picker is modal: it takes every key except quitting, redrawing
// and scrolling.
bool handlePickerKey(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                     const microcodex::SlashCommandRegistry& commands, const tb_event& event) {
    if (!state.picker || event.key == TB_KEY_CTRL_Q || event.key == TB_KEY_CTRL_L || isScrollKey(event)) {
        return false;
    }
    microcodex::OpenPicker& picker = *state.picker;
    if (event.key == TB_KEY_ARROW_UP) {
        picker.selected = picker.selected == 0 ? picker.options.size() - 1 : picker.selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        picker.selected = (picker.selected + 1) % picker.options.size();
    } else if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        state.picker.reset();
    } else if (event.key == TB_KEY_ENTER) {
        const std::string line = std::move(picker.options[picker.selected].command);
        state.picker.reset();
        if (!runCommand(state, api, turn, commands, line)) {
            addMessage(state, EntryKind::Error, concat({"Unknown command '", line, "'"}));
        }
    }
    state.dirty = true;
    return true;
}

// Up and Down select a command, Tab completes its name, and Enter runs it.
bool handleCommandMenuKey(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                          const microcodex::SlashCommandRegistry& commands, const tb_event& event) {
    const std::vector<const microcodex::SlashCommand*> matches = commands.completions(state.composer.text());
    if (matches.empty()) return false;
    const std::size_t selected = std::min(state.command_selection, matches.size() - 1);
    const microcodex::SlashCommand& command = *matches[selected];
    if (event.key == TB_KEY_ARROW_UP) {
        state.command_selection = selected == 0 ? matches.size() - 1 : selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        state.command_selection = (selected + 1) % matches.size();
    } else if (event.key == TB_KEY_TAB) {
        const bool takes_arguments = !command.argumentHint().empty();
        setComposerText(state, "/" + std::string(command.name()) + (takes_arguments ? " " : ""));
    } else if (event.key == TB_KEY_ENTER) {
        setComposerText(state, "/" + std::string(command.name()));
        submitInput(state, api, turn, commands);
    } else {
        return false;
    }
    state.dirty = true;
    return true;
}

void interruptOrClearInput(UiState& state, microcodex::CodexApi& api, const TurnWorker& turn) {
    if (turn.active()) {
        api.interrupt();
        state.status = "Interrupting turn...";
    } else if (!state.composer.empty()) {
        state.composer.clear();
        state.status = "Input cleared";
    }
    state.dirty = true;
}

// Session shortcuts run before ordinary composer edits.
bool handleControlKey(UiState& state, microcodex::CodexApi& api, const TurnWorker& turn, const tb_event& event) {
    if (event.key == TB_KEY_CTRL_C || event.key == TB_KEY_ESC) {
        interruptOrClearInput(state, api, turn);
        return true;
    }
    if (event.key == TB_KEY_CTRL_Q || (event.key == TB_KEY_CTRL_D && !turn.active() && state.composer.text().empty())) {
        state.quitting = true;
        return true;
    }
    if (event.key == TB_KEY_CTRL_R) {
        resetConversation(state, api, turn);
        return true;
    }
    return false;
}

// Redraw, tool output expansion and sending.
bool handleEditKey(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                   const microcodex::SlashCommandRegistry& commands, const tb_event& event) {
    if (event.key == TB_KEY_CTRL_L) {
        tb_invalidate();
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_CTRL_T) {
        state.tool_output_expanded = !state.tool_output_expanded;
        state.scroll = 0;
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_ENTER) {
        submitInput(state, api, turn, commands);
        return true;
    }
    return false;
}

// Page keys scroll by a screen, the mouse wheel by three rows.
bool handleScrollKey(UiState& state, const tb_event& event) {
    const auto page = static_cast<std::size_t>(std::max(1, tb_height() - 3));
    if (event.key == TB_KEY_PGUP || event.key == TB_KEY_MOUSE_WHEEL_UP) {
        const std::size_t amount = event.key == TB_KEY_MOUSE_WHEEL_UP ? 3 : page;
        state.scroll += amount;
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_PGDN || event.key == TB_KEY_MOUSE_WHEEL_DOWN) {
        const std::size_t amount = event.key == TB_KEY_MOUSE_WHEEL_DOWN ? 3 : page;
        state.scroll = state.scroll > amount ? state.scroll - amount : 0;
        state.dirty = true;
        return true;
    }
    return false;
}

// Up and Down on the first and last line go through the messages of the
// conversation. Only an empty composer or an unedited message is replaced, so
// nothing the user typed is lost.
void recallMessage(UiState& state, const bool older) {
    const auto& entries = state.transcript;
    const std::string_view text = state.composer.text();
    std::size_t index = text.empty() ? entries.size() : state.recalled;
    if (!text.empty() && (index >= entries.size() || entries[index].text != text)) return;
    // Going below zero wraps around, which ends the search too.
    const std::size_t step = older ? std::size_t{0} - 1 : 1;
    for (index += step; index < entries.size() && entries[index].kind != EntryKind::User;) index += step;
    if (index < entries.size()) {
        state.recalled = index;
        setComposerText(state, entries[index].text);
    } else if (!older) {
        state.composer.clear();
    }
}

void handleKey(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
               const microcodex::SlashCommandRegistry& commands, const tb_event& event) {
    const std::size_t input_size = state.composer.text().size();
    const bool handled = handleQuestionKey(state, turn, event) || handlePickerKey(state, api, turn, commands, event) ||
                         handleCommandMenuKey(state, api, turn, commands, event) ||
                         handleControlKey(state, api, turn, event) ||
                         handleEditKey(state, api, turn, commands, event) || handleScrollKey(state, event);
    if (!handled) {
        const std::size_t cursor = state.composer.cursor();
        if (state.composer.handleKey(event)) state.dirty = true;
        const bool older = event.key == TB_KEY_ARROW_UP;
        // termbox reports a plain arrow as Shift when the terminal ignores application cursor keys.
        if ((older || event.key == TB_KEY_ARROW_DOWN) && (event.mod & TB_MOD_ALT) == 0 &&
            state.composer.cursor() == cursor) {
            recallMessage(state, older);
        }
    }
    // Editing the filter starts the command menu from its first entry.
    if (state.composer.text().size() != input_size) state.command_selection = 0;
}

// Applies one terminal event. Keys between the bracketed-paste markers are
// collected into the pending paste instead of being handled as keys.
void handleEvent(UiState& state, microcodex::CodexApi& api, TurnWorker& turn,
                 const microcodex::SlashCommandRegistry& commands, const tb_event& event) {
    if (state.composer.handlePaste(event)) {
        if (event.type == microcodex::terminal::paste_end_event) state.dirty = true;
    } else if (event.type == TB_EVENT_MOUSE) {
        if (!handleMouseSelection(state, event)) handleKey(state, api, turn, commands, event);
    } else if (event.type == TB_EVENT_KEY) {
        // Typing ends a selection, so the highlight never outlives its text.
        if (state.selection) {
            state.selection.reset();
            state.dirty = true;
        }
        handleKey(state, api, turn, commands, event);
    } else if (event.type == TB_EVENT_RESIZE) {
        // A new width rewraps the transcript and renumbers its lines.
        state.selection.reset();
        state.dirty = true;
    }
}

// Enables mouse input (wheel scrolling and text selection), bracketed paste,
// and 256-color output.
std::expected<void, std::string> configureTerminal() {
    tb_set_input_mode(TB_INPUT_ESC | TB_INPUT_MOUSE);
    const int paste_mode = microcodex::terminal::enableBracketedPaste();
    if (paste_mode != TB_OK) {
        return std::unexpected("Could not enable terminal paste handling: " + std::string(tb_strerror(paste_mode)));
    }
    const int output_mode = tb_set_output_mode(TB_OUTPUT_256);
    if (output_mode != TB_OK) {
        return std::unexpected("Could not enable 256-color terminal output: " + std::string(tb_strerror(output_mode)));
    }
    return {};
}

}  // namespace

namespace microcodex {

std::expected<void, std::string> runInteractive(CodexApiConfig config, const SlashCommandRegistry& commands) {
    PendingEvents pending;
    CodexEventEmitter emitter([&pending](const CodexEvent& event) { pending.push(event); });
    UiState state;
    CodexApi api(std::move(config), emitter);
    connectAgentTool(api);
    TurnWorker turn(api);

    auto history = loadSavedHistory(state, api);
    if (!history) return std::unexpected(history.error());
    refreshAgentStatus(state, api);

    const int initialized = tb_init();
    if (initialized != TB_OK) {
        return std::unexpected("Could not initialize terminal UI: " + std::string(tb_strerror(initialized)));
    }
    const TerminalGuard terminal;
    auto configured = configureTerminal();
    if (!configured) return configured;

    detail::watchEndRequests();

    std::string terminal_error;
    while (!state.quitting && detail::end_requested == 0) {
        applyPendingEvents(state, api, pending);
        collectFinishedTurn(state, api, pending, turn);
        reportEndedCommand(state, api, turn);

        if (state.dirty) {
            const int rendered = render(state, commands, turn.active());
            if (rendered != TB_OK) {
                terminal_error = "Could not render terminal UI: " + std::string(tb_strerror(rendered));
                break;
            }
        }

        tb_event event{};
        const int polled = microcodex::terminal::peekEvent(
            &event, turn.active() ? animation_frame_milliseconds : idle_poll_milliseconds);
        if (polled == TB_OK) {
            handleEvent(state, api, turn, commands, event);
        } else if (polled == TB_ERR_NO_EVENT && turn.active()) {
            // Only the status row changes between API updates. Redrawing
            // that row avoids re-wrapping and reallocating the transcript
            // 31 times per second just to animate seven characters.
            const int animated = renderWorkingFrame(state);
            if (animated != TB_OK) {
                terminal_error = "Could not render terminal animation: " + std::string(tb_strerror(animated));
                break;
            }
        } else if (polled != TB_ERR_NO_EVENT && (polled != TB_ERR_POLL || tb_last_errno() != EINTR)) {
            terminal_error = "Could not read terminal input: " + std::string(tb_strerror(polled));
            break;
        }
    }

    // Shut down before joining: a newly launched worker may not yet have
    // installed its stop source when the user quits.
    api.shutdown();
    turn.wait();
    if (!terminal_error.empty()) {
        return std::unexpected(std::move(terminal_error));
    }
    return {};
}

}  // namespace microcodex

MICROCODEX_SIZE_END
