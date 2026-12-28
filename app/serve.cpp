// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/serve.h"

#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// The protocol's name for an event, and the key its text goes under.
struct EventNames {
    std::string_view event;
    std::string_view text_key;
};

constexpr EventNames eventNames(const microcodex_event_type type) {
    switch (type) {
        case MICROCODEX_EVENT_TURN_STARTED: return {.event = "turn_started", .text_key = {}};
        case MICROCODEX_EVENT_TEXT_DELTA: return {.event = "text_delta", .text_key = "text"};
        case MICROCODEX_EVENT_TOOL_STARTED: return {.event = "tool_started", .text_key = "args"};
        case MICROCODEX_EVENT_TOOL_FINISHED: return {.event = "tool_finished", .text_key = "output"};
        case MICROCODEX_EVENT_TURN_COMPLETED: return {.event = "turn_completed", .text_key = "text"};
        case MICROCODEX_EVENT_TURN_INTERRUPTED: return {.event = "turn_interrupted", .text_key = "reason"};
        case MICROCODEX_EVENT_HOOK: return {.event = "hook", .text_key = "message"};
        case MICROCODEX_EVENT_USER_MESSAGE: return {.event = "user_message", .text_key = "text"};
        case MICROCODEX_EVENT_CONVERSATION: return {.event = "conversation", .text_key = "id"};
        case MICROCODEX_EVENT_NOTICE:
        case MICROCODEX_EVENT_PROGRESS: return {.event = "notice", .text_key = "message"};
        case MICROCODEX_EVENT_DRAFT: return {.event = "draft", .text_key = "text"};
        case MICROCODEX_EVENT_COPY: return {.event = "copy", .text_key = "text"};
        case MICROCODEX_EVENT_PULL_REQUEST: return {.event = "pull_request", .text_key = "text"};
        // Printed on their own.
        case MICROCODEX_EVENT_PICKER:
        case MICROCODEX_EVENT_QUESTIONS:
        case MICROCODEX_EVENT_BUSY_CHANGED:
        case MICROCODEX_EVENT_ERROR: break;
    }
    return {.event = "error", .text_key = "message"};
}

// Separates the elements of an array that is written piece by piece.
void nextElement(std::string& line) {
    if (line.back() != '[') line += ',';
}

void appendEdit(std::string& line, const microcodex_edit& edit) {
    json::append(line, R"(,"edit":{"path":$,"hunks":[)", edit.path);
    for (const microcodex_hunk& hunk : std::span(edit.hunks, edit.hunk_count)) {
        nextElement(line);
        json::append(line, R"({"old_start":$,"new_start":$,"lines":[)", hunk.old_start, hunk.new_start);
        for (const char* text : std::span(hunk.lines, hunk.line_count)) {
            nextElement(line);
            json::appendJsonString(line, text);
        }
        line += "]}";
    }
    line += "]}";
}

// Empty fields are left out.
std::string jsonEvent(const microcodex_event& event) {
    const EventNames names = eventNames(event.type);
    const std::string_view text(event.text, event.text_length);
    std::string line;
    json::append(line, R"({"event":$,"turn":$,"call":$,"tool":$)", names.event, json::OmitIfEmpty{event.turn_id},
                 json::OmitIfEmpty{event.call_id}, json::OmitIfEmpty{event.tool_name});
    if (!names.text_key.empty() && !text.empty()) json::append(line, ",$:$", names.text_key, text);
    if (event.type == MICROCODEX_EVENT_TOOL_FINISHED) json::append(line, R"(,"ok":$)", event.succeeded);
    if (event.edit != nullptr) appendEdit(line, *event.edit);
    return line + '}';
}

std::string pickerEvent(const microcodex_picker& picker) {
    std::string line;
    json::append(line, R"({"event":"picker","title":$,"selected":$,"options":[)", picker.title, picker.selected);
    for (const microcodex_option& option : std::span(picker.options, picker.option_count)) {
        nextElement(line);
        json::append(line, R"({"label":$,"description":$,"command":$})", option.label,
                     json::OmitIfEmpty{option.description}, option.command);
    }
    return line + "]}";
}

std::string questionsEvent(const std::span<const microcodex_question> questions) {
    std::string line = R"({"event":"questions","questions":[)";
    for (const microcodex_question& question : questions) {
        nextElement(line);
        json::append(line, R"({"question":$,"header":$,"multi_select":$,"options":[)", question.question,
                     json::OmitIfEmpty{question.header}, question.multi_select);
        for (const microcodex_option& option : std::span(question.options, question.option_count)) {
            nextElement(line);
            json::append(line, R"({"label":$,"description":$})", option.label, json::OmitIfEmpty{option.description});
        }
        line += "]}";
    }
    return line + "]}";
}

// An error of this protocol or of the session. `id` is the raw JSON id of the
// command it is about.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): most calls have no id.
std::string errorEvent(const std::string_view message, const std::string_view id = {}) {
    std::string line = R"({"event":"error")";
    if (!id.empty()) json::append(line, R"(,"id":$)", json::Raw{id});
    json::append(line, R"(,"message":$)", message);
    return line + '}';
}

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

// Turns run on a worker, so stdin is read, and an interrupt honored, while one
// runs. A client that stops reading stdout pauses the turn at its next event.
class Server {
public:
    explicit Server(const volatile std::sig_atomic_t& end_requested) : end_requested_(end_requested) {}

    int run(const microcodex_config* config);

private:
    void show(const microcodex_event& event);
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
    std::unique_ptr<microcodex_session, Delete<microcodex_session_free>> session_;
};

// Called by this thread, and during a turn by the one that runs it.
void Server::show(const microcodex_event& event) {
    switch (event.type) {
        case MICROCODEX_EVENT_PICKER: print(pickerEvent(*event.picker)); break;
        case MICROCODEX_EVENT_QUESTIONS: print(questionsEvent({event.questions, event.question_count})); break;
        case MICROCODEX_EVENT_BUSY_CHANGED: printStatus(); break;
        default: print(jsonEvent(event)); break;
    }
}

void Server::printCommands() {
    std::string line = R"({"event":"commands","commands":[)";
    std::size_t count = 0;
    const microcodex_command* const commands = microcodex_session_commands(session_.get(), &count);
    for (const microcodex_command& command : std::span(commands, count)) {
        nextElement(line);
        json::append(line, R"({"name":$,"description":$,"arguments":$,"during_turn":$})", command.name,
                     command.description, json::OmitIfEmpty{command.arguments}, command.during_turn);
    }
    print(line + "]}");
}

void Server::printStatus() {
    const std::unique_ptr<microcodex_status, Delete<microcodex_status_free>> status(
        microcodex_session_status(session_.get()));
    const std::string line = json::object(
        R"({"event":"status","busy":$,"model":$,"effort":$,"fast":$,"context_percent":$,"background_commands":$,)"
        R"("context_tokens":$,"context_limit_tokens":$,"context_window_tokens":$})",
        microcodex_session_busy(session_.get()), status->model, status->reasoning_effort, status->fast_mode,
        status->context_percent, status->background_commands, status->context_tokens, status->context_limit_tokens,
        status->context_window_tokens);
    if (line == status_) return;
    status_ = line;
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
        unsigned number = 0;
        std::string tags;
        for (const std::string_view element : command.array("images")) {
            char* error = nullptr;
            const std::string path = json::string(element).value_or("");
            tags += takeString(microcodex_image(path.c_str(), ++number, &error)) + ' ';
            if (error != nullptr) return std::unexpected(takeString(error));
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
        microcodex_session_interrupt(session_.get());
    } else if (op == "answer") {
        std::vector<const char*> given;
        given.reserve(answers.size());
        for (const std::string& answer : answers) given.push_back(answer.c_str());
        char* error = nullptr;
        if (!microcodex_session_answer(session_.get(), given.data(), given.size(), &error)) {
            return std::unexpected(takeString(error));
        }
    } else if (op == "command") {
        if (!microcodex_session_run_command(session_.get(), text.c_str()))
            return std::unexpected(concat({"Unknown command '", text, "'"}));
        printStatus();
    } else if (text.empty()) {
        return std::unexpected("Expected the op send with a text, command, answer or interrupt");
    } else if (!microcodex_session_send(session_.get(), text.c_str())) {
        return std::unexpected("The message cannot be sent while a command is running");
    }
    return {};
}

int Server::run(const microcodex_config* config) {
    char* error = nullptr;
    session_.reset(microcodex_session_new(
        config, [](void* server, const microcodex_event* event) { static_cast<Server*>(server)->show(*event); },
        [](void* server, const microcodex_event* event) {
            static_cast<Server*>(server)->show(*event);
            if (event->type != MICROCODEX_EVENT_TEXT_DELTA && event->type != MICROCODEX_EVENT_PULL_REQUEST) {
                static_cast<Server*>(server)->printStatus();
            }
        },
        this, &error));
    if (session_) printCommands();
    if (!session_ || !microcodex_session_open(session_.get(), &error)) {
        print(errorEvent(takeString(error)));
        return 1;
    }
    printStatus();
    io::LineReader input(io::File::borrow(STDIN_FILENO));
    std::string line;
    while (!microcodex_session_ended(session_.get()) && end_requested_ == 0) {
        microcodex_session_update(session_.get(), true);
        if (!input.ready(microcodex_session_busy(session_.get()) ? 50 : 250)) continue;
        if (!input.getline(line)) break;
        const auto handled = handle(line);
        if (handled) continue;
        const auto id = json::findJsonMember(line, "id");
        print(errorEvent(handled.error(), id ? id->value_or(std::string_view()) : std::string_view()));
    }
    return 0;
}

}  // namespace

int runServe(const microcodex_config* config, const volatile std::sig_atomic_t& end_requested) {
    return Server(end_requested).run(config);
}

}  // namespace microcodex

MICROCODEX_SIZE_END
