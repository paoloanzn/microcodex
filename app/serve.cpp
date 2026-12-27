// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/serve.h"

#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <expected>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/sessions/interactive.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/ask_user_question.h"
#include "libmicrocodex/tools/edit.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// The protocol's name for an event, and the key its text goes under.
struct EventNames {
    std::string_view event;
    std::string_view text_key;
};

constexpr EventNames eventNames(const CodexEventType type) {
    switch (type) {
        case CodexEventType::TurnStarted: return {.event = "turn_started", .text_key = {}};
        case CodexEventType::TextDelta: return {.event = "text_delta", .text_key = "text"};
        case CodexEventType::ToolStarted: return {.event = "tool_started", .text_key = "args"};
        case CodexEventType::ToolFinished: return {.event = "tool_finished", .text_key = "output"};
        case CodexEventType::TurnCompleted: return {.event = "turn_completed", .text_key = "text"};
        case CodexEventType::TurnInterrupted: return {.event = "turn_interrupted", .text_key = "reason"};
        case CodexEventType::HookMessage: return {.event = "hook", .text_key = "message"};
        case CodexEventType::UserMessage: return {.event = "user_message", .text_key = "text"};
        case CodexEventType::Conversation: return {.event = "conversation", .text_key = "id"};
        case CodexEventType::Notice:
        case CodexEventType::Status: return {.event = "notice", .text_key = "message"};
        case CodexEventType::Draft: return {.event = "draft", .text_key = "text"};
        case CodexEventType::Copy: return {.event = "copy", .text_key = "text"};
        case CodexEventType::PullRequest: return {.event = "pull_request", .text_key = "text"};
        case CodexEventType::Error: break;
    }
    return {.event = "error", .text_key = "message"};
}

// Separates the elements of an array that is written piece by piece.
void nextElement(std::string& line) {
    if (line.back() != '[') line += ',';
}

// An edit's display data. Each hunk's lines are prefixed like a unified diff.
void appendEdit(std::string& line, const EditResult& edit) {
    const auto add = [&line](const char prefix, const std::string& text) {
        nextElement(line);
        json::appendJsonString(line, prefix + text);
    };
    json::append(line, R"(,"edit":{"path":$,"hunks":[)", edit.path);
    for (const EditHunk& hunk : edit.hunks) {
        nextElement(line);
        json::append(line, R"({"old_start":$,"new_start":$,"lines":[)", hunk.old_start, hunk.new_start);
        if (const auto& before = hunk.context_before) add(' ', *before);
        for (const std::string& text : hunk.removed_lines) add('-', text);
        for (const std::string& text : hunk.added_lines) add('+', text);
        if (const auto& after = hunk.context_after) add(' ', *after);
        line += "]}";
    }
    line += "]}";
}

// Empty fields are left out. `id` is the raw JSON id of the command an error is
// about.
std::string jsonEvent(const CodexEvent& event, const std::string_view id = {}) {
    const EventNames names = eventNames(event.type);
    std::string line;
    json::append(line, R"({"event":$)", names.event);
    if (!id.empty()) json::append(line, R"(,"id":$)", json::Raw{id});
    json::append(line, R"(,"turn":$,"call":$,"tool":$)", json::OmitIfEmpty{event.turn_id},
                 json::OmitIfEmpty{event.call_id}, json::OmitIfEmpty{event.tool_name});
    if (!names.text_key.empty() && !event.text.empty()) json::append(line, ",$:$", names.text_key, event.text);
    if (event.type == CodexEventType::ToolFinished) json::append(line, R"(,"ok":$)", event.succeeded);
    if (event.edit) appendEdit(line, *event.edit);
    return line + '}';
}

// Turns run on a worker, so stdin is read, and an interrupt honored, while one
// runs. A client that stops reading stdout pauses the turn at its next event.
class Server final : public SessionView {
public:
    Server(CodexApiConfig config, const SlashCommandRegistry& commands, const volatile std::sig_atomic_t& end_requested)
        : end_requested_(end_requested), session_(std::move(config), commands, *this) {}

    int run();

    void turnEvent(const CodexEvent& event) override {
        print(jsonEvent(event));
        if (event.type != CodexEventType::TextDelta && event.type != CodexEventType::PullRequest) printStatus();
    }
    void show(const CodexEvent& event) override { print(jsonEvent(event)); }
    void openPicker(OpenPicker picker) override;
    void askQuestions(const std::vector<UserQuestion>& questions) override;
    void busyChanged() override { printStatus(); }

private:
    void print(const std::string_view line) {
        const std::lock_guard lock(output_);
        io::out() << line << '\n' << io::flush;
    }
    void printCommands();
    void printStatus();
    std::expected<void, std::string> handle(std::string_view line);

    const volatile std::sig_atomic_t& end_requested_;
    std::mutex output_;
    // The last status line, to print only changes. The session's thread and
    // the worker never print one at the same time.
    std::string status_;
    // Destroyed first: its worker prints.
    Session session_;
};

void Server::openPicker(const OpenPicker picker) {
    std::string line;
    json::append(line, R"({"event":"picker","title":$,"selected":$,"options":[)", picker.title, picker.selected);
    for (const PickerOption& option : picker.options) {
        nextElement(line);
        json::append(line, R"({"label":$,"description":$,"command":$})", option.label,
                     json::OmitIfEmpty{option.description}, option.command);
    }
    print(line + "]}");
}

void Server::askQuestions(const std::vector<UserQuestion>& questions) {
    std::string line = R"({"event":"questions","questions":[)";
    for (const UserQuestion& question : questions) {
        nextElement(line);
        json::append(line, R"({"question":$,"header":$,"multi_select":$,"options":[)", question.question,
                     json::OmitIfEmpty{question.header}, question.multi_select);
        for (const QuestionOption& option : question.options) {
            nextElement(line);
            json::append(line, R"({"label":$,"description":$})", option.label, json::OmitIfEmpty{option.description});
        }
        line += "]}";
    }
    print(line + "]}");
}

void Server::printCommands() {
    std::string line = R"({"event":"commands","commands":[)";
    for (const SlashCommand* command : session_.commands().completions("/")) {
        nextElement(line);
        json::append(line, R"({"name":$,"description":$,"arguments":$,"during_turn":$})", command->name,
                     command->description, json::OmitIfEmpty{command->hint}, command->during_turn);
    }
    print(line + "]}");
}

void Server::printStatus() {
    const Session::Status status = session_.status();
    const auto& context = status.context;
    std::string line =
        json::object(R"({"event":"status","busy":$,"model":$,"effort":$,"context_percent":$,"background_commands":$,)"
                     R"("context_tokens":$,"context_limit_tokens":$,"context_window_tokens":$})",
                     session_.busy(), status.model, status.effort, context.percent, status.background_commands,
                     context.tokens, context.limit, context.window);
    if (line == status_) return;
    status_ = std::move(line);
    print(status_);
}

// Carries out one command of the client.
std::expected<void, std::string> Server::handle(const std::string_view line) {
    json::Reader command(line);
    const std::string op = command.optionalString("op").value_or("");
    std::string text;
    std::vector<std::string> answers;
    if (op == "send" || op == "command") text = command.string("text");
    if (op == "send" && command.optionalValue("images")) {
        std::size_t number = 0;
        std::string tags;
        for (const std::string_view element : command.array("images")) {
            TRY(tag, imageTag(json::string(element).value_or(""), ++number));
            tags += tag + ' ';
        }
        text.insert(0, tags);
    }
    if (op == "answer") {
        for (const std::string_view element : command.array("answers")) {
            const auto answer = json::string(element);
            command.require(answer.has_value(), "JSON member 'answers' is not an array of strings");
            answers.push_back(answer.value_or(""));
        }
    }
    if (command.failed()) return std::unexpected("Invalid command: " + command.error().error());

    if (op == "interrupt") {
        session_.interrupt();
    } else if (op == "answer") {
        return session_.answer(answers);
    } else if (op == "command") {
        if (!session_.runCommand(text)) return std::unexpected(concat({"Unknown command '", text, "'"}));
        printStatus();
    } else if (text.empty()) {
        return std::unexpected("Expected the op send with a text, command, answer or interrupt");
    } else if (!session_.send(std::move(text))) {
        return std::unexpected("The message cannot be sent while a command is running");
    }
    return {};
}

int Server::run() {
    printCommands();
    if (auto opened = session_.open(); !opened) {
        show({.type = CodexEventType::Error, .text = std::move(opened.error())});
        return 1;
    }
    printStatus();
    io::LineReader input(io::File::borrow(STDIN_FILENO));
    std::string line;
    while (!session_.ended() && end_requested_ == 0) {
        session_.update(true);
        if (!input.ready(session_.busy() ? 50 : 250)) continue;
        if (!input.getline(line)) break;
        auto handled = handle(line);
        if (handled) continue;
        const auto id = json::findJsonMember(line, "id");
        print(jsonEvent({.type = CodexEventType::Error, .text = std::move(handled.error())},
                        id ? id->value_or(std::string_view()) : std::string_view()));
    }
    return 0;
}

}  // namespace

int runServe(CodexApiConfig config, const SlashCommandRegistry& commands,
             const volatile std::sig_atomic_t& end_requested) {
    return Server(std::move(config), commands, end_requested).run();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
