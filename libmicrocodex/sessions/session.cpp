// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/sessions/session.h"

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares SIGHUP here.

#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "app/terminal/composer.h"
#include "libmicrocodex/concat.h"
#include "libmicrocodex/conversations/jsonl-file.h"
#include "libmicrocodex/conversations/workspace-snapshot.h"
#include "libmicrocodex/sessions/slash-command.h"
#include "libmicrocodex/size-policy.h"
#include "libmicrocodex/tools/ask-user-question.h"
#include "libmicrocodex/tools/bash.h"
#include "libmicrocodex/tools/coding-tools.h"
#include "libmicrocodex/tools/tool.h"
#include "libmicrocodex/turns/api.h"
#include "libmicrocodex/turns/event-emitter.h"
#include "libmicrocodex/turns/response-item.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// How much of a conversation open() shows.
constexpr std::size_t maximum_history_bytes = std::size_t{512} * 1024;

// Set when SIGHUP or SIGTERM asks the session to end. The main loop then
// returns normally, which stops the background commands. The commands would
// outlive a session that the signal killed.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): a signal handler can reach nothing else.
volatile std::sig_atomic_t end_requested = 0;

void watchEndRequests() {
    for (const int signal_number : {SIGHUP, SIGTERM}) {
        // A signal ignored on entry, as SIGHUP is under nohup, stays ignored.
        if (std::signal(signal_number, [](int /*signal*/) { end_requested = 1; }) == SIG_IGN) {
            static_cast<void>(std::signal(signal_number, SIG_IGN));
        }
    }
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

// The state of the current branch's pull request, for example "PR #7 ✓ approved".
// What needs attention first wins. A check that still runs has no conclusion.
constexpr std::string_view pull_request_filter =
    R"jq([.statusCheckRollup[]? | .conclusion + .state // ""] as $checks | "PR #\(.number) " +
if .state != "OPEN" then .state | ascii_downcase
elif any($checks[]; test("FAIL|ERR|CANC|TIMED|ACTION")) then "✗ checks failed"
elif .reviewDecision == "CHANGES_REQUESTED" then "✗ changes requested"
elif any($checks[]; test("SUCC|NEUT|SKIP") | not) then "• checks running"
elif .isDraft then "draft"
elif .reviewDecision == "APPROVED" then "✓ approved"
elif $checks == [] then "open"
else "✓ checks passed" end)jq";

}  // namespace

Session::Session(CodexApiConfig config, const SlashCommandRegistry& commands, SessionView& view)
    : commands_(commands),
      view_(view),
      events_([this](const CodexEvent& event) { handleTurnEvent(event); }),
      api_(std::move(config), events_) {
    connectAgentTool(api_);
}

Session::~Session() {
    // Before the join in worker_'s destructor: a worker that has just started
    // may not have installed its stop source yet.
    api_.shutdown();
}

bool Session::ended() const { return quit_ || end_requested != 0; }

Session::Status Session::status() {
    return {.model = api_.model(),
            .effort = api_.reasoningEffort(),
            .context = api_.contextUsage(),
            .background_commands = backgroundCommands().size()};
}

void Session::show(const CodexEventType type, std::string text) { view_.show({.type = type, .text = std::move(text)}); }

// --- The conversation ----------------------------------------------------------

std::expected<void, std::string> Session::open() {
    watchEndRequests();
    TRY_VOID(api_.initializeConversation());
    questions_.clear();
    show(CodexEventType::Conversation, api_.conversationId().value_or(""));
    TRY(turns, api_.readHistoryBefore(api_.savedTurnCount(), maximum_history_bytes));
    for (const SavedTurn& turn : turns) {
        for (const std::string& item : turn.items) TRY_VOID(showSavedItem(turn.id, item));
        view_.show({.type = CodexEventType::TurnCompleted, .turn_id = turn.id});
    }
    return {};
}

// Asks GitHub's CLI about the pull request. Outside a git repository or without
// that program, checking_ stays set, so there is no further check. When it fails
// or hangs, nothing is shown rather than an old state.
void Session::checkPullRequest(const std::stop_token& stop) {
    if (!gitRootDepth()) return;
    std::string variable = "GH_PROMPT_DISABLED=1";
    const auto result =
        runProgram({"gh", "pr", "view", "--json", "number,state,isDraft,reviewDecision,statusCheckRollup", "--jq",
                    std::string(pull_request_filter)},
                   stop, {&variable, 1}, 30);
    if (stop.stop_requested() || (result && result->error_code == 127)) return;
    std::string text;
    if (result && result->error_code == 0) text = result->output.substr(0, result->output.find('\n'));
    if (text != pull_request_) {
        pull_request_ = text;
        view_.turnEvent({.type = CodexEventType::PullRequest, .text = std::move(text)});
    }
    checking_ = false;
}

// Shows a saved message, tool call or tool output. Other items are skipped, and
// so are the messages that hooks add for the model.
std::expected<void, std::string> Session::showSavedItem(const std::string& turn_id, const std::string& item) {
    TRY(message, responseMessage(item));
    if (message) {
        if (message->role == "user") {
            view_.show(userMessageEvent(turn_id, message->text));
        } else if (message->role == "assistant") {
            view_.show({.type = CodexEventType::TextDelta, .turn_id = turn_id, .text = std::move(message->text)});
        }
        return {};
    }
    TRY(call, responseToolCall(item));
    if (call) {
        view_.show({.type = CodexEventType::ToolStarted,
                    .turn_id = turn_id,
                    .call_id = std::move(call->call_id),
                    .tool_name = std::move(call->name),
                    .text = std::move(call->arguments)});
        return {};
    }
    TRY(output, responseToolOutput(item));
    if (output) {
        const bool succeeded = !output->output.starts_with("Error:");
        view_.show({.type = CodexEventType::ToolFinished,
                    .turn_id = turn_id,
                    .call_id = std::move(output->call_id),
                    .text = std::move(output->output),
                    .succeeded = succeeded});
    }
    return {};
}

void Session::reopen() {
    if (auto opened = open(); !opened) show(CodexEventType::Error, std::move(opened.error()));
}

// --- The worker ----------------------------------------------------------------

void Session::handleTurnEvent(const CodexEvent& event) {
    switch (event.type) {
        case CodexEventType::TurnStarted:
        case CodexEventType::TurnInterrupted:
        case CodexEventType::Error: asked_.clear(); break;
        case CodexEventType::ToolStarted:
            if (event.tool_name == "ask_user_question") question_call_ = event;
            break;
        case CodexEventType::ToolFinished:
            used_tools_ = true;
            // A background command that has started has no exit code yet, and
            // one that the user interrupted did not fail.
            if (event.tool_name == "bash" && !event.text.ends_with(R"("exit_code":0})") &&
                !event.text.starts_with(R"({"pid":)") && !event.text.ends_with(" interrupted")) {
                ++failed_commands_;
            }
            // A call that succeeded has valid questions in its arguments.
            if (event.succeeded && event.call_id == question_call_.call_id) {
                asked_ = readUserQuestions(ToolArguments{question_call_.text}).value_or(asked_);
            }
            break;
        default: break;
    }
    view_.turnEvent(event);
    if (event.type == CodexEventType::TurnCompleted || event.type == CodexEventType::TurnInterrupted ||
        event.type == CodexEventType::Error) {
        showReceipt(event.turn_id);
    }
}

// Tells the user what the turn did, from what MicroCodex saw instead of what the
// model says. The model does not get it. Shown only after a turn that changed
// files or had a command fail.
void Session::showReceipt(const std::string& turn_id) {
    const std::size_t failed = std::exchange(failed_commands_, 0);
    if (!std::exchange(used_tools_, false)) return;
    const TurnRecord& turn = api_.turnRecord();
    std::string text;
    if (!turn.snapshot.empty()) text = workspaceChanges(turn.snapshot, stopping_);
    if (!text.empty()) text.erase(0, 1);  // git starts the line with a space
    const auto add = [&text](const std::size_t count, const std::string_view what) {
        text += concat({text.empty() ? "" : " · ", std::to_string(count), what});
    };
    if (failed != 0) add(failed, failed == 1 ? " command failed" : " commands failed");
    if (text.empty()) return;
    const std::size_t tokens = turn.new_tokens;
    if (tokens != 0) add(tokens < 1000 ? tokens : tokens / 1000, tokens < 1000 ? " new tokens" : "k new tokens");
    view_.turnEvent({.type = CodexEventType::Notice, .turn_id = turn_id, .text = std::move(text)});
}

// All work owns the same thread, so commands are refused the same way during a
// turn, a manual compaction and the conversation list.
void Session::start(const Work work, std::string message) {
    work_ = work;
    done_ = false;
    busy_ = true;
    view_.busyChanged();
    const auto fail = [this](const std::string_view what, const std::exception& error) {
        result_ = std::unexpected(concat({what, ": ", error.what()}));
        done_ = true;
    };
    try {
        worker_ = std::jthread([this, fail, message = std::move(message)](std::stop_token stopping) {
            stopping_ = std::move(stopping);
            try {
                result_ = run(message);
                done_ = true;
            } catch (const std::exception& error) {
                fail("The worker failed", error);
            }
        });
    } catch (const std::exception& error) {
        fail("Could not start the worker", error);
    }
}

// Waits for work that has only just started, which nothing reaches yet. Not
// part of start(), which would hold up the terminal UI's next frame.
void Session::awaitStart() const {
    while (busy_ && work_ != Work::Listing && !done_ && !api_.turnInProgress()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::expected<void, std::string> Session::run(const std::string& message) {
    if (work_ == Work::Compaction) return api_.compactConversation();
    if (work_ == Work::Listing) {
        // Here because it reads a file for each conversation.
        TRY(recent, listConversations(true));
        conversations_ = std::move(recent);
        return {};
    }
    // A steering message the turn ended without reading starts the next one.
    // The last event of a turn reports how it ended, so its result is not needed.
    for (std::string next = message; !next.empty(); next = api_.takeSteer()) {
        [[maybe_unused]] const auto ended = api_.sendUserMessage(next);
    }
    return {};
}

void Session::finish() {
    if (worker_.joinable()) worker_.join();
    busy_ = false;
    next_check_ = {};  // the turn may have pushed
    view_.busyChanged();
    if (!result_) {
        show(CodexEventType::Error, std::move(result_.error()));
    } else if (work_ == Work::Compaction) {
        show(CodexEventType::Notice, "Context compacted");
    } else if (work_ == Work::Listing) {
        openConversationPicker();
    } else if (!asked_.empty()) {
        questions_ = std::exchange(asked_, {});
        view_.askQuestions(questions_);
    }
}

void Session::update(const bool may_start) {
    if (busy_ && done_) finish();
    if (const auto now = std::chrono::steady_clock::now(); now >= next_check_ && !checking_) {
        next_check_ = now + std::chrono::minutes(1);
        checking_ = true;
        try {
            checker_ = std::jthread([this](const std::stop_token& stop) { checkPullRequest(stop); });
            // NOLINTNEXTLINE(bugprone-empty-catch): a session without this thread works as well.
        } catch (const std::exception&) {}
    }
    if (busy_ || !may_start) return;
    std::string news = api_.takeSteer({}, true);
    if (!news.empty()) start(Work::Turn, std::move(news));
}

// --- Messages and slash commands -----------------------------------------------

bool Session::send(std::string message) {
    if (busy_) {
        if (work_ != Work::Turn) return false;
        awaitStart();
        if (api_.steer(message)) return true;
        // The turn reads no more messages, so it is about to end.
        finish();
    }
    view_.show(userMessageEvent({}, message));
    start(Work::Turn, std::move(message));
    return true;
}

void Session::interrupt() {
    awaitStart();
    api_.interrupt();
}

std::expected<void, std::string> Session::answer(const std::vector<std::string>& answers) {
    if (questions_.empty()) return std::unexpected("There are no questions to answer");
    if (answers.size() != questions_.size()) {
        return std::unexpected(concat({"Expected ", std::to_string(questions_.size()), " answers"}));
    }
    std::string message = "My answers to your questions:";
    for (std::size_t index = 0; index < answers.size(); ++index) {
        message += concat({"\n- ", questions_[index].question, " ", answers[index]});
    }
    if (busy_ && work_ != Work::Turn) return std::unexpected("The answers cannot be sent while a command is running");
    // First, because sending can finish a turn that asked new ones.
    questions_.clear();
    static_cast<void>(send(std::move(message)));
    return {};
}

bool Session::runCommand(const std::string_view line) {
    CommandSnapshot snapshot{.turn_running = busy_, .agent = std::nullopt, .background = backgroundCommands()};
    if (!busy_) {
        if (auto status = api_.status()) snapshot.agent = std::move(*status);
    }
    std::optional<std::vector<CommandEffect>> effects = commands_.dispatch(line, snapshot);
    if (!effects) return false;
    for (CommandEffect& effect : *effects) {
        std::visit([this](auto& chosen) { apply(chosen); }, effect);
    }
    return true;
}

// Opens `picker`, or shows `empty` as an error when it has no options.
void Session::openPicker(OpenPicker picker, const std::string_view empty) {
    if (picker.options.empty()) {
        show(CodexEventType::Error, std::string(empty));
    } else {
        view_.openPicker(std::move(picker));
    }
}

// Opens a picker of recent user messages; choosing one runs /rewind or /fork with its turn.
void Session::openTurnPicker(const bool fork) {
    OpenPicker picker{.title = fork ? "Fork from" : "Rewind to"};
    const auto turns = api_.readHistoryBefore(api_.savedTurnCount(), std::size_t{64} * 1024);
    for (const SavedTurn& saved : turns.value_or(std::vector<SavedTurn>{})) {
        const auto message = responseMessage(saved.items.front()).value_or(std::nullopt);
        // A background command that ended started the turn, not the user.
        if (!message || userMessageEvent({}, message->text).type != CodexEventType::UserMessage) continue;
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
void Session::openConversationPicker() {
    OpenPicker picker{.title = "Resume"};
    for (const auto& [last_used, conversation] : std::exchange(conversations_, {})) {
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
    view_.openPicker(
        {.title = "Files",
         .options = {{.label = "Chat and files",
                      .description = "files go back to how they were before this turn",
                      .command = command + " files"},
                     {.label = "Chat only", .description = "files stay as they are now", .command = command + " chat"}},
         .selected = 0});
    return true;
}

void Session::apply(const ResetConversation& /*reset*/) {
    if (auto reset = api_.resetConversation(); !reset) {
        show(CodexEventType::Error, std::move(reset.error()));
        return;
    }
    reopen();
    show(CodexEventType::Status, "Conversation reset");
}

// Without a turn, opens a picker of recent user messages. With one whose
// files can be restored, asks whether they should be. Then rewinds or forks
// the agent, shows the shorter history and drafts that message again.
void Session::apply(const RewindConversation& rewind) {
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
        show(CodexEventType::Error, std::move(text.error()));
        return;
    }
    reopen();
    if (rewind.fork && previous_id) {
        show(CodexEventType::Notice,
             concat({"Forked from conversation ", *previous_id, " at turn ", std::to_string(target),
                     ". Resume the original with: microcodex resume ", *previous_id}));
    }
    show(CodexEventType::Draft, std::move(*text));
    show(CodexEventType::Status, concat({rewind.fork ? "Forked at turn " : "Rewound to turn ", std::to_string(target),
                                         restore_files ? ", files restored" : ""}));
}

void Session::apply(const ResumeConversation& resume) {
    if (resume.id.empty()) {
        start(Work::Listing);
    } else if (auto resumed = api_.resumeConversation(resume.id); !resumed) {
        show(CodexEventType::Error, std::move(resumed.error()));
    } else {
        reopen();
        show(CodexEventType::Status, "Conversation resumed");
    }
}

// Copies the newest saved answer as the model wrote it, so it has neither the
// screen's line breaks nor its indentation. Turns without one are passed over.
void Session::apply(const CopyAnswer& /*copy*/) {
    std::string answer;
    for (std::size_t turn = api_.savedTurnCount(); turn > 0 && answer.empty(); --turn) {
        const auto saved = api_.readHistoryBefore(turn, 1);
        if (!saved || saved->empty()) break;
        for (const std::string& item : saved->back().items) {
            auto message = responseMessage(item).value_or(std::nullopt);
            if (message && message->role == "assistant" && !message->text.empty()) answer = std::move(message->text);
        }
    }
    const bool found = !answer.empty();
    if (!found) answer = "There is no answer to copy";
    show(found ? CodexEventType::Copy : CodexEventType::Error, std::move(answer));
}

void Session::apply(const StopBackgroundCommand& stop) {
    if (stopBackgroundCommand(stop.pid)) return;
    show(CodexEventType::Error, concat({"No background command ", std::to_string(stop.pid), " is running"}));
}

void Session::apply(UpdateApi& update) {
    // The worker thread owns the agent during a turn.
    if (busy_) {
        show(CodexEventType::Error, "The agent cannot change while a turn is running");
        return;
    }
    auto result = update.apply(api_);
    show(result ? CodexEventType::Notice : CodexEventType::Error, std::move(result ? *result : result.error()));
}

}  // namespace microcodex

MICROCODEX_SIZE_END
