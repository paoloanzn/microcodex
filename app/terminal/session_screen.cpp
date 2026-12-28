// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/session_screen.h"

#include <stdio.h>  // NOLINT(modernize-deprecated-headers): POSIX declares popen here.

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigaction here.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/terminal/choice_lists.h"
#include "app/terminal/composer.h"
#include "app/terminal/path_mentions.h"
#include "app/terminal/styled_text.h"
#include "app/terminal/termbox.h"
#include "app/terminal/transcript.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using ui::appendSpan;
using ui::decodeCodepoint;
using ui::error_foreground;
using ui::lineWithPrefix;
using ui::muted_foreground;
using ui::pending_foreground;
using ui::StyledLine;
using ui::StyledSpan;
using ui::success_foreground;
using ui::surface_background;
using ui::textWidth;
using ui::wrapStyledText;

constexpr std::size_t maximum_tool_preview_bytes = std::size_t{16} * 1024;
constexpr int animation_frame_milliseconds = 32;
constexpr int idle_poll_milliseconds = 250;
constexpr int maximum_prompt_rows = 6;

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

// A copy of a microcodex_event, which is only valid during its callback.
struct ShownEvent {
    microcodex_event_type type;
    std::string turn_id;
    std::string call_id;
    std::string tool_name;
    std::string text;
    std::shared_ptr<const ShownEdit> edit;
    bool succeeded;
};

ShownEvent copyEvent(const microcodex_event& event) {
    return {
        .type = event.type,
        .turn_id = event.turn_id,
        .call_id = event.call_id,
        .tool_name = event.tool_name,
        .text = std::string(event.text, event.text_length),
        .edit = event.edit == nullptr ? nullptr : std::make_shared<const ShownEdit>(*event.edit),
        .succeeded = event.succeeded,
    };
}

class PendingEvents {
public:
    void push(microcodex_event event) noexcept {
        try {
            const bool is_tool_event =
                event.type == MICROCODEX_EVENT_TOOL_STARTED || event.type == MICROCODEX_EVENT_TOOL_FINISHED;
            const bool truncated = is_tool_event && event.text_length > maximum_tool_preview_bytes;
            if (truncated) event.text_length = maximum_tool_preview_bytes;
            // The answer was already streamed.
            if (event.type == MICROCODEX_EVENT_TURN_COMPLETED) event.text_length = 0;
            ShownEvent copy = copyEvent(event);
            if (truncated) copy.text += "\n[output truncated in UI]";

            const std::lock_guard lock(mutex_);
            if (copy.type == MICROCODEX_EVENT_TEXT_DELTA && !events_.empty() &&
                events_.back().type == MICROCODEX_EVENT_TEXT_DELTA && events_.back().turn_id == copy.turn_id) {
                // Model streams often contain many tiny deltas. Combining
                // adjacent ones avoids one allocation and redraw per token.
                events_.back().text += copy.text;
                return;
            }
            events_.push_back(std::move(copy));
        } catch (...) {
            // A callback of the library must not throw. Remember a dropped
            // update so the UI can report it.
            dropped_event_.store(true, std::memory_order_relaxed);
        }
    }

    std::vector<ShownEvent> take() {
        std::vector<ShownEvent> result;
        const std::lock_guard lock(mutex_);
        result.swap(events_);
        return result;
    }

    bool takeDroppedFlag() noexcept { return dropped_event_.exchange(false, std::memory_order_relaxed); }

private:
    std::mutex mutex_;
    std::vector<ShownEvent> events_;
    std::atomic<bool> dropped_event_ = false;
};

// Frees an object of the library.
template <auto Free>
struct Delete {
    void operator()(auto* object) const { Free(object); }
};

std::string takeString(char* string) {
    std::string copy = string == nullptr ? "" : string;
    microcodex_string_free(string);
    return copy;
}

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

// The session on screen, and what keys do to it. It lives on one thread; the
// worker reaches it only through `pending_`.
class TerminalUi {
public:
    // `config` must outlive the UI.
    TerminalUi(const microcodex_config* config, const volatile std::sig_atomic_t& end_requested)
        : config_(config), end_requested_(end_requested) {}

    // Runs the UI until the user quits.
    std::expected<void, std::string> run();

private:
    std::expected<void, std::string> loop();

    // What the session shows. A turn's events wait in `pending_` for this thread.
    void handleSessionEvent(const microcodex_event& event);
    void show(const ShownEvent& event);
    void openPicker(const microcodex_picker& picker);
    void askQuestions(std::span<const microcodex_question> questions);
    void busyChanged();
    void addMessage(EntryKind kind, std::string_view text);
    void addNoticeOnce(EntryKind kind, std::string_view text);
    void applyPendingEvents();
    void refreshAgentStatus();
    void updateDictation();

    // Drawing. The parts return lines; render() puts them on screen.
    [[nodiscard]] StyledLine workingLine() const;
    [[nodiscard]] std::string_view footerKeys(bool menu_open) const;
    [[nodiscard]] StyledLine footerLine(bool menu_open) const;
    [[nodiscard]] std::vector<StyledLine> overlayLines(int width) const;
    [[nodiscard]] Prompt promptLines(int width) const;
    void drawTranscript(int body_rows);
    void highlightSelection(int width) const;
    int render();
    [[nodiscard]] int renderWorkingFrame() const;

    // Messages and slash commands.
    [[nodiscard]] bool busy() const { return microcodex_session_busy(session_.get()); }
    [[nodiscard]] std::vector<microcodex_command> matchingCommands() const;
    void submitInput();
    bool runCommand(const std::string& line);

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
    void handlePickerKey(Picker& picker, const tb_event& event);
    bool handleCommandMenuKey(const tb_event& event);
    bool handleMentionKey(const tb_event& event);
    void findSkills();
    bool handleSkillKey(const tb_event& event);
    void dismissMentions();
    bool handleSessionKey(const tb_event& event);
    void handleComposerKey(const tb_event& event);
    void interruptOrClearInput();
    void recallMessage(bool older);

    PendingEvents pending_;
    Transcript transcript_;
    std::size_t scroll_ = 0;
    bool tool_output_expanded_ = false;
    std::optional<TextSelection> selection_;
    TranscriptView view_;

    ui::Composer composer_;
    // The transcript entry whose message Up or Down put in the composer.
    std::size_t recalled_ = 0;
    // Selected row of the command menu, or of the list for an `@` or `$`
    // mention. The menu's entries are not stored: they are recomputed from the
    // input, so they always match the composer.
    std::size_t command_selection_ = 0;
    // The paths for the `@` mention at the cursor.
    PathMentions mentions_;
    // The skills for the `$` mention at the cursor, and where it starts. Null
    // without one, and when Esc has closed its list.
    std::unique_ptr<microcodex_skills, Delete<microcodex_skills_free>> skills_;
    std::size_t skill_start_ = 0;
    bool skills_dismissed_ = false;
    // The open slash-command picker. While it is set it takes the keys.
    std::optional<Picker> picker_;
    // The open ask_user_question panel. While it is set it takes the keys.
    std::optional<OpenQuestions> question_;

    // The recording or transcription that runs. Its text goes to the composer.
    std::unique_ptr<microcodex_dictation, Delete<microcodex_dictation_free>> dictation_;
    const microcodex_config* config_;

    // What the footer shows.
    std::string status_ = "Ready";
    std::string pull_request_;
    std::unique_ptr<microcodex_status, Delete<microcodex_status_free>> agent_;

    std::chrono::steady_clock::time_point turn_started_at_;
    int working_row_ = -1;
    // A steering message is waiting for the running turn to read it.
    bool steering_ = false;
    // The screen no longer shows the state. Every key sets it; everything
    // else that changes the state on its own sets it there.
    bool dirty_ = true;

    const volatile std::sig_atomic_t& end_requested_;

    // Destroyed first: its worker uses the members above.
    std::unique_ptr<microcodex_session, Delete<microcodex_session_free>> session_;
};

void TerminalUi::addMessage(const EntryKind kind, const std::string_view text) {
    transcript_.add({.kind = kind, .text = std::string(text)});
}

void TerminalUi::addNoticeOnce(const EntryKind kind, const std::string_view text) {
    if (transcript_.entries().empty() || transcript_.entries().back().text != text) addMessage(kind, text);
}

void TerminalUi::handleSessionEvent(const microcodex_event& event) {
    switch (event.type) {
        case MICROCODEX_EVENT_PICKER: openPicker(*event.picker); break;
        case MICROCODEX_EVENT_QUESTIONS: askQuestions({event.questions, event.question_count}); break;
        case MICROCODEX_EVENT_BUSY_CHANGED: busyChanged(); break;
        default: show(copyEvent(event)); break;
    }
}

void TerminalUi::show(const ShownEvent& event) {
    const auto add_tool_call = [&](const std::string& arguments) {
        transcript_.add({.kind = EntryKind::Tool,
                         .turn_id = event.turn_id,
                         .call_id = event.call_id,
                         .title = event.tool_name,
                         .text = arguments,
                         .finished = false});
    };
    switch (event.type) {
        case MICROCODEX_EVENT_TURN_STARTED:
            status_ = "Thinking...";
            question_.reset();
            turn_started_at_ = std::chrono::steady_clock::now();
            break;

        case MICROCODEX_EVENT_TEXT_DELTA: transcript_.appendAnswer(event.turn_id, event.text); break;

        case MICROCODEX_EVENT_TOOL_STARTED:
            add_tool_call(event.text);
            status_ = concat({"Running ", event.tool_name, "..."});
            break;

        case MICROCODEX_EVENT_TOOL_FINISHED: {
            if (transcript_.findTool(event.call_id) == nullptr) add_tool_call({});
            // Keep the arguments received in ToolStarted. Codex's transcript
            // shows what was called and the result as two distinct rows.
            UiEntry& entry = *transcript_.findTool(event.call_id);
            transcript_.finishTool(entry, event.text, event.edit, event.succeeded);
            status_ = event.succeeded ? "Tool completed" : "Tool failed";
            break;
        }

        case MICROCODEX_EVENT_TURN_COMPLETED:
            // The library turns endpoints that only provide a final message into
            // one TextDelta before emitting TurnCompleted. The queue therefore
            // omits the completion event's duplicate copy of the full answer.
            transcript_.finishAnswers(event.turn_id);
            status_ = "Ready";
            break;

        case MICROCODEX_EVENT_TURN_INTERRUPTED:
            transcript_.finishAnswers(event.turn_id);
            addNoticeOnce(EntryKind::Notice, event.text);
            status_ = "Turn interrupted";
            break;

        case MICROCODEX_EVENT_USER_MESSAGE:
            steering_ = false;
            addMessage(EntryKind::User, event.text);
            break;

        case MICROCODEX_EVENT_HOOK:
        case MICROCODEX_EVENT_NOTICE: addMessage(EntryKind::Notice, event.text); break;

        case MICROCODEX_EVENT_CONVERSATION:
            transcript_.clear();
            scroll_ = 0;
            break;

        case MICROCODEX_EVENT_PROGRESS: status_ = event.text; break;
        case MICROCODEX_EVENT_DRAFT:
            composer_.setText(event.text);
            dismissMentions();
            break;
        case MICROCODEX_EVENT_COPY:
            copyToClipboard(event.text);
            status_ = "Copied to clipboard";
            break;
        case MICROCODEX_EVENT_PULL_REQUEST: pull_request_ = event.text; break;

        case MICROCODEX_EVENT_ERROR:
            transcript_.finishAnswers(event.turn_id);
            addNoticeOnce(EntryKind::Error, event.text);
            status_ = "Turn failed";
            break;

        // handleSessionEvent() has handled these.
        case MICROCODEX_EVENT_PICKER:
        case MICROCODEX_EVENT_QUESTIONS:
        case MICROCODEX_EVENT_BUSY_CHANGED: break;
    }
    if (transcript_.trim()) selection_.reset();
}

void TerminalUi::applyPendingEvents() {
    const std::vector<ShownEvent> events = pending_.take();
    for (const ShownEvent& event : events) show(event);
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
void TerminalUi::refreshAgentStatus() { agent_.reset(microcodex_session_status(session_.get())); }

// Puts a finished transcript in the composer, for the user to edit and send.
void TerminalUi::updateDictation() {
    if (!dictation_) return;
    const bool recording = microcodex_dictation_recording(dictation_.get());
    const bool done = microcodex_dictation_done(dictation_.get());
    // A recording can also end on its own.
    if (microcodex_dictation_recording(dictation_.get()) != recording) dirty_ = true;
    if (!done) return;
    char* error = nullptr;
    char* heard = microcodex_dictation_text(dictation_.get(), &error);
    const bool succeeded = heard != nullptr;
    const std::string text = takeString(succeeded ? heard : error);
    dictation_.reset();
    dirty_ = true;
    if (!succeeded) {
        addMessage(EntryKind::Error, text);
    } else if (text.empty()) {
        status_ = "No speech heard";
    } else {
        const std::string_view before = composer_.text().substr(0, composer_.cursor());
        if (!before.empty() && !isSpace(before.back())) composer_.insertText(" ");
        composer_.insertText(text);
    }
}

void TerminalUi::busyChanged() {
    applyPendingEvents();
    const bool turn = microcodex_session_work(session_.get()) == MICROCODEX_WORK_TURN;
    if (busy()) {
        turn_started_at_ = std::chrono::steady_clock::now();
        status_ = turn ? "Starting turn..." : "Running command...";
    } else if (!turn) {
        status_ = "Ready";
    }
    refreshAgentStatus();
    dirty_ = true;
}

void TerminalUi::openPicker(const microcodex_picker& picker) {
    if (picker.option_count == 0) return;
    picker_ = Picker{.title = picker.title,
                     .choices = copyChoices({picker.options, picker.option_count}),
                     .selected = std::min(picker.selected, picker.option_count - 1)};
}

void TerminalUi::askQuestions(const std::span<const microcodex_question> questions) {
    question_.emplace();
    for (const microcodex_question& question : questions) {
        question_->questions.push_back({.text = question.question,
                                        .header = question.header,
                                        .choices = copyChoices({question.options, question.option_count}),
                                        .multi_select = question.multi_select});
    }
    question_->checked.assign(question_->current().choices.size(), false);
}

StyledLine TerminalUi::workingLine() const {
    const auto elapsed = std::chrono::steady_clock::now() - turn_started_at_;
    const auto elapsed_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const bool solid_bullet = ((elapsed_milliseconds / 600) % 2) == 0;
    StyledLine line;
    appendSpan(line, solid_bullet ? "• " : "◦ ", solid_bullet ? TB_DEFAULT : muted_foreground | TB_DIM);

    std::string_view label = "Working";
    const microcodex_work work = microcodex_session_work(session_.get());
    if (work == MICROCODEX_WORK_COMPACTION) label = "Compacting context";
    if (work == MICROCODEX_WORK_LISTING) label = "Loading conversations";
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

// The settings and usage in the footer.
std::string agentSummary(const microcodex_status& agent) {
    std::string text = concat({agent.model, " ", agent.reasoning_effort, agent.fast_mode ? " fast" : "", "  ·  ",
                               std::to_string(agent.context_percent), "% context  ·  "});
    if (agent.background_commands != 0) text += std::to_string(agent.background_commands) + " running /ps  ·  ";
    return text;
}

// The keys that work right now.
std::string_view TerminalUi::footerKeys(const bool menu_open) const {
    if (question_) {
        return question_->current().multi_select
                   ? "↑ / ↓ select   space toggle   enter confirm   type for other   esc dismiss"
                   : "↑ / ↓ select   enter choose   type for other   esc dismiss";
    }
    if (picker_) return "↑ / ↓ select   enter choose   esc close";
    if (mentions_.size() != 0) return "↑ / ↓ select   tab open folder   enter insert   esc close";
    if (skills_) return "↑ / ↓ select   enter insert   esc close";
    if (menu_open) return "↑ / ↓ select   tab complete   enter run";
    if (dictation_)
        return microcodex_dictation_recording(dictation_.get()) ? "ctrl + g finish   esc discard" : "esc discard";
    return busy() ? "esc / ctrl + c interrupt   ctrl + q quit"
                  : "enter send   ctrl + j newline   ctrl + r reset   ctrl + d quit";
}

StyledLine TerminalUi::footerLine(const bool menu_open) const {
    const bool active = busy();
    std::string text = "  ";
    if (!active && status_ != "Ready") text += status_ + "  ·  ";
    text += agentSummary(*agent_);

    std::string keys(footerKeys(menu_open));
    if (scroll_ != 0) keys += "   scroll " + std::to_string(scroll_);

    StyledLine line;
    if (dictation_) {
        const bool recording = microcodex_dictation_recording(dictation_.get());
        appendSpan(line, recording ? "  ● Recording" : "  Transcribing...",
                   recording ? error_foreground : muted_foreground);
    }
    appendSpan(line, text, muted_foreground);
    if (!pull_request_.empty()) {
        uintattr_t color = muted_foreground;
        if (pull_request_.contains("✓")) color = success_foreground;
        if (pull_request_.contains("✗")) color = error_foreground;
        if (pull_request_.contains("•")) color = pending_foreground;
        appendSpan(line, pull_request_, color);
        appendSpan(line, "  ·  ", muted_foreground);
    }
    appendSpan(line, keys, muted_foreground | TB_DIM);
    return line;
}

// The commands whose name starts with what follows the '/' in the composer.
std::vector<microcodex_command> TerminalUi::matchingCommands() const {
    const std::string_view input = composer_.text();
    if (!input.starts_with('/')) return {};
    std::size_t count = 0;
    const microcodex_command* const commands = microcodex_session_commands(session_.get(), &count);
    std::vector<microcodex_command> matches;
    for (const microcodex_command& command : std::span(commands, count)) {
        if (std::string_view(command.name).starts_with(input.substr(1))) matches.push_back(command);
    }
    return matches;
}

// The open questions or picker, or the paths, skills or commands matching the
// composer input, wrapped to the terminal width.
std::vector<StyledLine> TerminalUi::overlayLines(const int width) const {
    if (question_) return questionLines(*question_, width);
    if (picker_) return pickerLines(*picker_, width);
    if (mentions_.size() != 0) {
        Picker paths = mentions_.list(width);
        paths.selected = command_selection_;
        return pickerLines(paths, width);
    }
    if (skills_) {
        Picker skills = skillPicker({skills_->items, skills_->count}, width);
        skills.selected = command_selection_;
        return pickerLines(skills, width);
    }
    const std::vector<microcodex_command> matches = matchingCommands();
    if (matches.empty()) return {};
    return commandLines(matches, std::min(command_selection_, matches.size() - 1), width);
}

Prompt TerminalUi::promptLines(const int width) const {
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
void TerminalUi::drawTranscript(const int body_rows) {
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
void TerminalUi::highlightSelection(const int width) const {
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

int TerminalUi::render() {
    const int width = tb_width();
    const int height = tb_height();
    if (width <= 0 || height <= 0) return TB_OK;
    if (const int cleared = tb_clear(); cleared != TB_OK) return cleared;

    const Prompt prompt = promptLines(width);
    const std::vector<StyledLine> overlay = overlayLines(width);
    const ComposerLayout layout = composerLayout(prompt, height, busy(), overlay.size());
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

int TerminalUi::renderWorkingFrame() const {
    if (working_row_ < 0 || working_row_ >= tb_height()) return TB_OK;
    StyledLine line = workingLine();
    line.fill_background = true;
    drawLine(working_row_, line, tb_width());
    return tb_present();
}

// Runs the composer's slash command, steers the running turn with its message,
// or starts a turn.
void TerminalUi::submitInput() {
    const std::string message = composer_.message();
    if (message.starts_with('/') && runCommand(message)) return;
    if (composer_.text().empty()) {
        status_ = "Enter a message first";
        return;
    }
    // Showing the message, because it started a turn or was read, clears this.
    steering_ = busy();
    if (!microcodex_session_send(session_.get(), message.c_str())) {
        // Only a turn reads messages. The input stays in the composer.
        steering_ = false;
        return;
    }
    if (!steering_) scroll_ = 0;
    composer_.clear();
}

// Runs `line` when it names a slash command, which can fill the composer again.
bool TerminalUi::runCommand(const std::string& line) {
    ui::Composer input = std::exchange(composer_, {});
    if (!microcodex_session_run_command(session_.get(), line.c_str())) {
        composer_ = std::move(input);
        return false;
    }
    scroll_ = 0;
    refreshAgentStatus();
    return true;
}

// The transcript point under the event's screen cell, clamped to the
// transcript.
std::optional<TextPoint> TerminalUi::transcriptPoint(const tb_event& event) const {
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
void TerminalUi::startSelection(const tb_event& event) {
    if (selection_ && selection_->moved) dirty_ = true;
    selection_.reset();
    if (event.y >= view_.rows) return;
    if (const auto point = transcriptPoint(event)) selection_ = TextSelection{.anchor = *point, .head = *point};
}

// Moves the selection's free end. Dragging past the top or bottom of the
// transcript scrolls it by a line.
void TerminalUi::dragSelection(TextSelection& selection, const tb_event& event) {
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
void TerminalUi::finishSelection(TextSelection& selection) {
    selection.dragging = false;
    if (!selection.moved) {
        selection_.reset();
        return;
    }
    if (std::string text = selectedText(selection); !text.empty()) {
        show({.type = MICROCODEX_EVENT_COPY, .text = std::move(text), .succeeded = true});
    }
    dirty_ = true;
}

std::string TerminalUi::selectedText(const TextSelection& selection) {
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
void TerminalUi::handleMouse(const tb_event& event) {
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
void TerminalUi::handleEvent(const tb_event& event) {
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

void TerminalUi::handleKey(const tb_event& event) {
    dirty_ = true;
    const std::size_t input_size = composer_.text().size();
    // Open questions and pickers are modal: they take every key except
    // quitting, redrawing and scrolling.
    const bool modal = event.key != TB_KEY_CTRL_Q && event.key != TB_KEY_CTRL_L && !isScrollKey(event);
    if (modal && question_) {
        handleQuestionKey(*question_, event);
    } else if (modal && picker_) {
        handlePickerKey(*picker_, event);
    } else if (!handleCommandMenuKey(event) && !handleMentionKey(event) && !handleSkillKey(event) &&
               !handleSessionKey(event)) {
        handleComposerKey(event);
    }
    // Editing the filter starts the command menu from its first entry.
    if (composer_.text().size() != input_size) command_selection_ = 0;
}

// Up and Down select, a digit picks its option (or toggles it with
// multi_select), any other text goes to the "Other" row, and Esc or Ctrl-C
// closes the panel so the user can write a message instead.
void TerminalUi::handleQuestionKey(OpenQuestions& open, const tb_event& event) {
    const Question& question = open.current();
    const std::size_t options = question.choices.size();
    const bool on_other = open.onOther();
    if (moveSelection(open.selected, options + 1, event)) return;
    if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        question_.reset();
        status_ = "Questions dismissed";
    } else if (event.key == TB_KEY_ENTER) {
        answerQuestion(open);
    } else if (event.key == TB_KEY_BACKSPACE || event.key == TB_KEY_BACKSPACE2) {
        if (!open.other.empty()) open.other.erase(previousUtf8(open.other, open.other.size()));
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
void TerminalUi::answerQuestion(OpenQuestions& open) {
    const Question& question = open.current();
    std::string answer;
    if (question.multi_select) {
        for (std::size_t index = 0; index < question.choices.size(); ++index) {
            if (!open.checked[index]) continue;
            if (!answer.empty()) answer += ", ";
            answer += question.choices[index].label;
        }
        if (!open.other.empty()) answer += (answer.empty() ? "" : ", ") + open.other;
    } else {
        answer = open.onOther() ? open.other : question.choices[open.selected].label;
    }
    if (answer.empty()) return;
    open.answers.push_back(std::move(answer));
    open.other.clear();
    open.selected = 0;
    if (open.answers.size() < open.questions.size()) {
        open.checked.assign(open.current().choices.size(), false);
        return;
    }
    const std::vector<std::string> answers = std::move(open.answers);
    std::vector<const char*> given;
    given.reserve(answers.size());
    for (const std::string& text : answers) given.push_back(text.c_str());
    question_.reset();
    scroll_ = 0;
    char* error = nullptr;
    if (!microcodex_session_answer(session_.get(), given.data(), given.size(), &error)) {
        addMessage(EntryKind::Error, takeString(error));
    }
}

void TerminalUi::handlePickerKey(Picker& picker, const tb_event& event) {
    if (moveSelection(picker.selected, picker.choices.size(), event)) return;
    if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        picker_.reset();
    } else if (event.key == TB_KEY_ENTER) {
        const std::string line = std::move(picker.choices[picker.selected].command);
        picker_.reset();
        runCommand(line);
    }
}

// Up and Down select a command, Tab completes its name, and Enter runs it.
bool TerminalUi::handleCommandMenuKey(const tb_event& event) {
    const std::vector<microcodex_command> matches = matchingCommands();
    if (matches.empty()) return false;
    std::size_t selected = std::min(command_selection_, matches.size() - 1);
    const microcodex_command& command = matches[selected];
    if (moveSelection(selected, matches.size(), event)) {
        command_selection_ = selected;
    } else if (event.key == TB_KEY_TAB) {
        composer_.setText(concat({"/", command.name, *command.arguments == '\0' ? "" : " "}));
    } else if (event.key == TB_KEY_ENTER) {
        composer_.setText(concat({"/", command.name}));
        submitInput();
    } else {
        return false;
    }
    return true;
}

// Up and Down select a path, Enter inserts it, and Tab inserts it but keeps a
// folder open. Enter on a path that is already typed in full sends the message.
bool TerminalUi::handleMentionKey(const tb_event& event) {
    if (mentions_.size() == 0) return false;
    if (moveSelection(command_selection_, mentions_.size(), event)) return true;
    if (event.key == TB_KEY_ESC) {
        mentions_.dismiss();
        return true;
    }
    if (event.key != TB_KEY_TAB && event.key != TB_KEY_ENTER) return false;
    return mentions_.insert(composer_, command_selection_, event.key == TB_KEY_ENTER);
}

// Lists the skills for the `$` mention that ends at the cursor, if any, when
// something has changed.
void TerminalUi::findSkills() {
    if (!dirty_) return;
    skills_.reset();
    const std::string_view text = composer_.text();
    const std::string_view before = text.substr(0, composer_.cursor());
    skill_start_ = before.find_last_of(all_whitespace) + 1;
    const std::string_view typed = before.substr(skill_start_);
    if (!typed.starts_with('$') || (before.size() < text.size() && !isSpace(text[before.size()]))) {
        skills_dismissed_ = false;
        return;
    }
    if (skills_dismissed_) return;
    skills_.reset(microcodex_session_find_skills(session_.get(), std::string(typed.substr(1)).c_str()));
    if (skills_->count == 0) skills_.reset();
    // Pasting and moving the cursor change the list without starting it over.
    if (skills_ && command_selection_ >= skills_->count) command_selection_ = 0;
}

// Up and Down select a skill, and Enter or Tab inserts what calls it. Enter on
// one that is already typed in full sends the message.
bool TerminalUi::handleSkillKey(const tb_event& event) {
    if (!skills_) return false;
    if (moveSelection(command_selection_, skills_->count, event)) return true;
    if (event.key == TB_KEY_ESC) {
        dismissMentions();
        return true;
    }
    if (event.key != TB_KEY_TAB && event.key != TB_KEY_ENTER) return false;
    const std::string_view mention = std::span(skills_->items, skills_->count)[command_selection_].mention;
    const std::string_view typed = composer_.text().substr(skill_start_, composer_.cursor() - skill_start_);
    if (event.key == TB_KEY_ENTER && typed == mention) return false;
    composer_.replaceBeforeCursor(skill_start_, mention);
    composer_.insertText(" ");
    return true;
}

// Keeps the lists of mentions closed until the cursor leaves this one.
void TerminalUi::dismissMentions() {
    mentions_.dismiss();
    skills_.reset();
    skills_dismissed_ = true;
}

// Session shortcuts, sending and scrolling run before ordinary composer edits.
bool TerminalUi::handleSessionKey(const tb_event& event) {
    // Page keys scroll by a screen, the mouse wheel by three rows.
    const auto page = static_cast<std::size_t>(std::max(1, tb_height() - 3));
    constexpr std::size_t wheel_rows = 3;
    const auto scroll_down = [this](const std::size_t rows) { scroll_ -= std::min(scroll_, rows); };
    switch (event.key) {
        case TB_KEY_CTRL_C:
        case TB_KEY_ESC: interruptOrClearInput(); return true;
        case TB_KEY_CTRL_G:
            if (dictation_) {
                microcodex_dictation_finish(dictation_.get());
            } else {
                dictation_.reset(microcodex_dictation_start(config_));
            }
            return true;
        case TB_KEY_CTRL_D:
            if (busy() || !composer_.text().empty()) return false;
            [[fallthrough]];
        case TB_KEY_CTRL_Q: microcodex_session_run_command(session_.get(), "/quit"); return true;
        case TB_KEY_CTRL_R:
            microcodex_session_run_command(session_.get(), "/new");
            refreshAgentStatus();
            return true;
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

void TerminalUi::handleComposerKey(const tb_event& event) {
    const std::size_t cursor = composer_.cursor();
    composer_.handleKey(event);
    const bool older = event.key == TB_KEY_ARROW_UP;
    // termbox reports a plain arrow as Shift when the terminal ignores application cursor keys.
    if ((older || event.key == TB_KEY_ARROW_DOWN) && (event.mod & TB_MOD_ALT) == 0 && composer_.cursor() == cursor) {
        recallMessage(older);
    }
}

void TerminalUi::interruptOrClearInput() {
    if (dictation_) {
        dictation_.reset();
    } else if (busy()) {
        microcodex_session_interrupt(session_.get());
        status_ = "Interrupting turn...";
    } else if (!composer_.empty()) {
        composer_.clear();
        status_ = "Input cleared";
    }
}

// Up and Down on the first and last line go through the messages of the
// conversation. Only an empty composer or an unedited message is replaced, so
// nothing the user typed is lost.
void TerminalUi::recallMessage(const bool older) {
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
        // Up and Down go on to the next message.
        dismissMentions();
    } else if (!older) {
        composer_.clear();
    }
}

std::expected<void, std::string> TerminalUi::loop() {
    while (!microcodex_session_ended(session_.get()) && end_requested_ == 0) {
        applyPendingEvents();
        microcodex_session_update(session_.get(), !picker_ && !question_);
        updateDictation();
        if (mentions_.update(composer_, dirty_, command_selection_)) dirty_ = true;
        findSkills();
        if (dirty_) TRY_VOID(checkTerminal(render(), "Could not render terminal UI"));

        const bool active = busy();
        tb_event event{};
        const bool waiting = active || mentions_.searching();
        const int polled = terminal::peekEvent(&event, waiting ? animation_frame_milliseconds : idle_poll_milliseconds);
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

std::expected<void, std::string> TerminalUi::run() {
    char* error = nullptr;
    session_.reset(microcodex_session_new(
        config_,
        [](void* ui, const microcodex_event* event) { static_cast<TerminalUi*>(ui)->handleSessionEvent(*event); },
        [](void* ui, const microcodex_event* event) { static_cast<TerminalUi*>(ui)->pending_.push(*event); }, this,
        &error));
    if (!session_ || !microcodex_session_open(session_.get(), &error)) return std::unexpected(takeString(error));
    refreshAgentStatus();
    TRY_VOID(checkTerminal(tb_init(), "Could not initialize terminal UI"));
    const TerminalGuard terminal;
    TRY_VOID(configureTerminal());
    return loop();
}

}  // namespace

std::expected<void, std::string> runInteractive(const microcodex_config* config,
                                                const volatile std::sig_atomic_t& end_requested) {
    return TerminalUi(config, end_requested).run();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
