// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#ifdef MICROCODEX_STATIC_RUNTIME
#include <exception>
#include <new>
#endif

#include "agent.h"
#include "api.h"
#include "concat.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "io.h"
#include "json.h"
#include "model-catalog.h"
#include "oauth.h"
#include "response-item.h"
#include "size-policy.h"
#include "slash-command.h"
#include "turn-worker.h"
#include "ui.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

constexpr std::string_view default_model = "gpt-6.3-astra";

using Status = std::expected<void, std::string>;

void printUsage(const std::string_view executable) {
    io::out() << "Usage:\n";
    for (const std::string_view arguments : {
             "login [--device-auth]",
             "logout",
             "list",
             "show ID",
             "[--model MODEL] [--effort EFFORT] resume ID [PROMPT]",
             "[--model MODEL] [--effort EFFORT] --continue [PROMPT]",
             "[--model MODEL] [--effort EFFORT] serve [resume ID]",
             "[--model MODEL] [--effort EFFORT]",
             "[--model MODEL] [--effort EFFORT] PROMPT",
         }) {
        io::out() << "  " << executable << ' ' << arguments << '\n';
    }
    io::out() << "\nEffort values: " << reasoningEffortList() << " (default: medium)\n"
              << "  MICROCODEX_EFFORT selects the effort when --effort is absent.\n";
}

// The command line, read from the front.
class Arguments {
public:
    explicit Arguments(const std::span<char* const> words) : rest_(words) {}

    [[nodiscard]] std::size_t size() const { return rest_.size(); }
    // The next word, or an empty view at the end.
    std::string_view next() {
        if (rest_.empty()) return {};
        const std::string_view word = rest_.front();
        rest_ = rest_.subspan(1);
        return word;
    }
    // Moves past the next word when it is `word`.
    bool take(const std::string_view word) {
        if (rest_.empty() || rest_.front() != word) return false;
        next();
        return true;
    }

private:
    std::span<char* const> rest_;
};

struct AgentRequest {
    std::optional<std::string> model;
    std::optional<std::string> reasoning_effort;
    bool serve = false;
    // Empty for --continue, until prepareResume() finds the conversation.
    std::optional<std::string> resume_id;
    std::optional<std::string> prompt;
};

std::expected<AgentRequest, std::string> parseAgentRequest(Arguments arguments) {
    AgentRequest request;
    for (;;) {
        if (arguments.take("--model")) {
            request.model = arguments.next();
            // An option-looking token is not a model name; --model is
            // still missing its value.
            if (request.model->empty() || request.model->starts_with("--")) {
                return std::unexpected("--model requires a model name");
            }
        } else if (arguments.take("--effort")) {
            request.reasoning_effort = arguments.next();
            TRY_VOID(validateReasoningEffort(*request.reasoning_effort, "--effort"));
        } else if (arguments.take("--continue")) {
            request.resume_id.emplace();
        } else {
            break;
        }
    }

    request.serve = arguments.take("serve");
    if (arguments.take("resume")) {
        request.resume_id = arguments.next();
        if (request.resume_id->empty()) return std::unexpected("resume requires a conversation ID");
    }

    std::string prompt;
    while (arguments.size() != 0) {
        if (!prompt.empty()) prompt += ' ';
        prompt += arguments.next();
    }
    if (request.serve && !prompt.empty()) return std::unexpected("serve does not take a prompt");
    if (!prompt.empty()) request.prompt = std::move(prompt);
    return request;
}

Status listSavedConversations() {
    TRY(conversations, listConversations(false));
    for (const auto& [created_at, conversation] : conversations) {
        const ConversationMetadata& metadata = conversation.metadata;
        io::out() << metadata.id << '\t' << created_at << '\t' << metadata.model << '\t' << metadata.working_directory
                  << '\n';
    }
    return {};
}

Status printSavedItem(const std::string_view item) {
    TRY(message, responseMessage(item));
    if (message) io::out() << message->role << ": " << message->text << '\n';
    TRY(call, responseToolCall(item));
    if (call) io::out() << "tool " << call->name << ": " << call->arguments << '\n';
    TRY(output, responseToolOutput(item));
    if (output) io::out() << "tool output " << output->call_id << ": " << output->output << '\n';
    return {};
}

Status showSavedConversation(const std::string_view id) {
    TRY(path, conversationPath(id));
    TRY(file, ConversationFile::openReadOnly(path));
    TRY_VOID(file.resume());
    TRY(turns, file.readTurnsBefore(file.turnCount(), std::numeric_limits<std::size_t>::max()));
    for (const SavedTurn& turn : turns) {
        for (const std::string& item : turn.items) TRY_VOID(printSavedItem(item));
    }
    return {};
}

Status completeLogin(const std::expected<OAuthCredentials, std::string>& credentials) {
    if (!credentials) return std::unexpected("Login failed: " + credentials.error());
    const auto saved = saveOAuthCredentials(*credentials);
    if (!saved) return std::unexpected("Login succeeded, but credentials could not be saved: " + saved.error());
    io::out() << "Logged in.\n";
    return {};
}

Status browserLogin() {
    auto login = OAuthLogin::start();
    if (!login) return std::unexpected("Login failed: " + login.error());
    io::out() << "Open this URL to log in:\n"
              << login->authorizationUrl() << "\n\n"
              << "Waiting for the browser callback on port " << login->callbackPort() << "...\n"
              << "On a remote machine? Run 'microcodex login --device-auth' instead.\n";
    return completeLogin(login->finish());
}

Status deviceLogin() {
    const auto login = startOAuthDeviceLogin();
    if (!login) return std::unexpected("Login failed: " + login.error());
    io::out() << "Open this URL in your browser:\n"
              << login->verification_url << "\n\n"
              << "Enter this one-time code (expires in 15 minutes):\n"
              << login->user_code << "\n\n"
              << "Continue only if you started this login in MicroCodex.\n"
              << "Waiting for authorization...\n";
    return completeLogin(finishOAuthDeviceLogin(*login));
}

Status logout() {
    const auto logged_out = logoutOAuth();
    if (!logged_out) return std::unexpected("Logout failed: " + logged_out.error());
    io::out() << (*logged_out ? "Logged out.\n" : "Already logged out.\n");
    return {};
}

// Turns SIGINT, SIGTERM and SIGHUP during a headless turn into
// CodexApi::interrupt(), so the turn stops its tools and their commands before
// MicroCodex exits, instead of leaving them running. This is also how a parent
// agent stops a sub-agent. A second signal exits at once. A signal ignored on entry, as
// SIGINT is in a background job, stays ignored.
class HeadlessInterrupts {
public:
    // Must run before any other thread starts, so every thread blocks the
    // signals and only the watcher receives them.
    explicit HeadlessInterrupts(CodexApi& agent) {
        sigemptyset(&signals_);
        for (const int signal_number : {SIGINT, SIGTERM, SIGHUP}) {
            struct sigaction action {};
            if (sigaction(signal_number, nullptr, &action) == 0 && action.sa_handler != SIG_IGN) {
                sigaddset(&signals_, signal_number);
                wake_signal_ = signal_number;
            }
        }
        if (wake_signal_ == 0) return;
        pthread_sigmask(SIG_BLOCK, &signals_, nullptr);
        watcher_ = std::thread([this, &agent] {
            for (bool interrupted = false;; interrupted = true) {
                int signal_number = 0;
                if (sigwait(&signals_, &signal_number) != 0 || done_) return;
                if (interrupted) std::_Exit(128 + signal_number);
                agent.interrupt();
            }
        });
    }

    ~HeadlessInterrupts() {
        if (!watcher_.joinable()) return;
        done_ = true;
        // Wakes sigwait(), which then sees done_. It must be a signal the
        // watcher waits for: macOS discards an ignored one even when blocked.
        pthread_kill(watcher_.native_handle(), wake_signal_);
        watcher_.join();
        pthread_sigmask(SIG_UNBLOCK, &signals_, nullptr);
    }

    HeadlessInterrupts(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts& operator=(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts(HeadlessInterrupts&&) = delete;
    HeadlessInterrupts& operator=(HeadlessInterrupts&&) = delete;

private:
    sigset_t signals_{};
    int wake_signal_ = 0;
    std::atomic<bool> done_{false};
    std::thread watcher_;
};

int runPrompt(CodexApiConfig config, const std::string_view prompt) {
    bool received_text = false;
    CodexEventEmitter events([&received_text](const CodexEvent& event) {
        switch (event.type) {
            case CodexEventType::TextDelta:
                io::out() << event.text << io::flush;
                received_text = true;
                break;
            case CodexEventType::HookMessage: io::err() << "[hook] " << event.text << '\n'; break;
            case CodexEventType::ToolStarted:
                io::err() << "\n[tool " << event.tool_name << "] " << event.text << '\n';
                break;
            case CodexEventType::ToolFinished:
                io::err() << "[tool " << event.tool_name << (event.succeeded ? " completed]" : " failed]") << ' '
                          << event.text << '\n';
                break;
            default: break;
        }
    });

    config.instructions += "\n\nThis session ends with your turn, and background commands stop with it.";
    CodexApi agent(std::move(config), events);
    connectAgentTool(agent);
    std::expected<CodexApiResponse, std::string> response;
    {
        const HeadlessInterrupts interrupts(agent);
        response = agent.sendUserMessage(prompt);
    }
    if (response) {
        if (!received_text) io::out() << response->text;
        if (received_text || !response->text.empty()) io::out() << '\n';
    } else {
        io::err() << "Agent failed: " << response.error() << '\n';
    }
    // A sub-agent's parent reads the ID from this last line of stderr.
    if (const std::optional<std::string> id = agent.conversationId(); id && isSubAgent()) {
        io::err() << "[conversation " << *id << "]\n";
    }
    return response ? 0 : 1;
}

// The serve protocol's name for an event, and the key its text goes under.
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
        case CodexEventType::Steered: return {.event = "steered", .text_key = "text"};
        case CodexEventType::Error: break;
    }
    return {.event = "error", .text_key = "message"};
}

// An edit's display data. Each hunk's lines are prefixed like a unified diff.
void appendEdit(std::string& line, const EditResult& edit) {
    const auto add = [&line](const char prefix, const std::string& text) {
        if (line.back() != '[') line += ',';
        json::appendJsonString(line, prefix + text);
    };
    json::append(line, R"(,"edit":{"path":$,"hunks":[)", edit.path);
    for (const EditHunk& hunk : edit.hunks) {
        if (line.back() != '[') line += ',';
        json::append(line, R"({"old_start":$,"new_start":$,"lines":[)", hunk.old_start, hunk.new_start);
        if (const auto& before = hunk.context_before) add(' ', *before);
        for (const std::string& text : hunk.removed_lines) add('-', text);
        for (const std::string& text : hunk.added_lines) add('+', text);
        if (const auto& after = hunk.context_after) add(' ', *after);
        line += "]}";
    }
    line += "]}";
}

// One line of the serve protocol. Empty fields are left out. `id` is the raw
// JSON id of the command an error is about.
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

void startServedTurn(const CodexApi& agent, detail::TurnWorker& turn, std::string message) {
    turn.start(std::move(message));
    // Until the turn runs, so that an interrupt sent right after the send reaches it.
    while (!agent.turnInProgress() && !turn.ready()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Waits for the next line of stdin. Meanwhile, while no turn runs, a
// background command that ended starts one. Returns false when the session is
// to end.
bool nextCommand(io::LineReader& input, CodexApi& agent, detail::TurnWorker& turn, std::string& line) {
    while (detail::end_requested == 0) {
        if (input.ready(250)) return input.getline(line);
        if (turn.active() && !turn.ready()) continue;
        std::string news = agent.takeSteer({}, true);
        if (!news.empty()) startServedTurn(agent, turn, std::move(news));
    }
    return false;
}

// Serves one conversation as JSON lines: commands on stdin, events on stdout.
// Turns run on a worker, so stdin is read, and an interrupt honored, while one
// runs. A client that stops reading stdout pauses the turn at its next event.
// Closing stdin interrupts a running turn and ends the session.
int runServe(CodexApiConfig config) {
    std::mutex output;
    const auto print = [&output](const CodexEvent& event, const std::string_view id = {}) {
        const std::lock_guard lock(output);
        io::out() << jsonEvent(event, id) << '\n' << io::flush;
    };
    CodexEventEmitter events([&print](const CodexEvent& event) { print(event); });
    CodexApi agent(std::move(config), events);
    connectAgentTool(agent);
    if (auto ready = agent.initializeConversation(); !ready) {
        print({.type = CodexEventType::Error, .text = std::move(ready.error())});
        return 1;
    }
    io::out() << json::object(R"({"event":"conversation","id":$})", agent.conversationId().value_or("")) << '\n'
              << io::flush;

    // A turn's result needs no reply: its last event already reports it.
    detail::TurnWorker turn(agent);
    io::LineReader input(io::File::borrow(STDIN_FILENO));
    detail::watchEndRequests();
    for (std::string line; nextCommand(input, agent, turn, line);) {
        const auto op = json::jsonStringMember(line, "op");
        const auto text = json::jsonStringMember(line, "text");
        std::string error;
        if (!op || !text) {
            error = "Invalid command: " + (op ? text.error() : op.error());
        } else if (*op == "interrupt") {
            agent.interrupt();
        } else if (*op != "send" || text->value_or("").empty()) {
            error = R"(Expected {"op":"send","text":"..."} or {"op":"interrupt"})";
        } else if (turn.ready() || !agent.steer(text->value_or(""))) {
            startServedTurn(agent, turn, text->value_or(""));
        }
        if (error.empty()) continue;
        const auto id = json::findJsonMember(line, "id");
        print({.type = CodexEventType::Error, .text = std::move(error)},
              id ? id->value_or(std::string_view()) : std::string_view());
    }
    agent.shutdown();
    return 0;  // turn's destructor waits for a running turn to end.
}

// A number from the environment, or nothing when the variable is unset or empty.
std::expected<std::optional<std::size_t>, std::string> sizeSetting(const char* name) {
    const std::string_view text = io::environmentValue(name);
    if (text.empty()) return std::nullopt;
    const std::optional<std::size_t> value = json::unsignedInteger<std::size_t>(text);
    if (!value) return std::unexpected(concat({name, " must be an unsigned integer"}));
    return value;
}

std::expected<void, std::string> applyEnvironment(CodexApiConfig& config) {
    TRY(compact_at, sizeSetting("MICROCODEX_COMPACT_AT_TOKENS"));
    if (compact_at) {
        config.compaction.compact_at_tokens = *compact_at;
        // Kept as an override too, so /model does not replace it with the new
        // model's catalog threshold.
        config.compact_at_tokens_override = compact_at;
    }
    TRY(retained, sizeSetting("MICROCODEX_RETAINED_CONTEXT_TOKENS"));
    config.compaction.retained_context_tokens = retained.value_or(config.compaction.retained_context_tokens);
    // A sub-agent works on its parent's files, which the parent's turn
    // snapshot already holds.
    config.sub_agent = isSubAgent();
    config.workspace_snapshots = !config.sub_agent && io::environmentValue("MICROCODEX_WORKSPACE_SNAPSHOTS") != "0";

    TRY(tool_timeout, sizeSetting("MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS"));
    config.tool_execution_timeout_seconds = tool_timeout.value_or(config.tool_execution_timeout_seconds);
    // Zero disables the timeout. Anything above a year is almost certainly
    // a mistake, and it would overflow std::chrono::seconds' signed
    // representation, silently disabling the timeout instead of erroring.
    constexpr std::size_t one_year_seconds = std::size_t{365} * 24 * 60 * 60;
    if (config.tool_execution_timeout_seconds > one_year_seconds) {
        return std::unexpected(
            "MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS must not exceed 31536000 (one year); use 0 to disable the "
            "timeout");
    }
    return {};
}

std::expected<void, std::string> applyModelContextLimits(CodexApiConfig& config) {
    for (bool renewed = false;; renewed = true) {
        auto models = fetchModelContextLimits(config.endpoint, config.access_token, config.account_id);
        if (models) {
            // Kept even when it does not list the starting model, so /model can
            // still switch to a model it does list.
            config.models = std::move(*models);
            break;
        }
        const bool expired = !renewed && models.error().contains("HTTP 401");
        if (!expired || !renewAccessToken(config)) return std::unexpected(std::move(models.error()));
    }
    const ModelContextLimits* model = findModelContextLimits(config.models, config.model);
    if (model == nullptr)
        return std::unexpected(concat({"Models API did not return metadata for '", config.model, "'"}));
    config.compaction = compactionConfigForModel(*model, config.compaction.retained_context_tokens);
    return {};
}

// For a resumed conversation, restore its newest model (unless --model was
// given) and its working directory, and return the path of its file.
std::expected<std::optional<std::filesystem::path>, std::string> prepareResume(AgentRequest& request) {
    std::optional<std::string>& resume_id = request.resume_id;
    if (!resume_id) return std::nullopt;
    if (resume_id->empty()) {
        TRY(recent, listConversations(true));
        if (recent.empty()) return std::unexpected("There is no conversation to continue in this directory");
        resume_id = std::move(recent.begin()->second.metadata.id);
    }

    TRY(path, conversationPath(*resume_id));
    // resume() checks every record and reports the newest model record as
    // the metadata's model.
    TRY(file, ConversationFile::openReadOnly(path));
    TRY(resumed, file.resume());
    if (!request.model) request.model = std::move(resumed.metadata.model);

    std::error_code error;
    std::filesystem::current_path(resumed.metadata.working_directory, error);
    if (error) {
        return std::unexpected("Could not restore conversation working directory: " + error.message());
    }
    return std::move(path);
}

// Build the agent configuration from the request, the saved credentials and
// the environment. A missing model catalog only prints a warning.
std::expected<CodexApiConfig, std::string> configureAgent(AgentRequest& request,
                                                          std::optional<std::filesystem::path> resume_path,
                                                          const OAuthCredentials& credentials) {
    // Only the terminal UI has a user to answer ask_user_question.
    const bool interactive = !request.serve && !request.prompt;
    auto config = makeCodingAgentConfig(std::move(request.model).value_or(std::string(default_model)), interactive);
    config.resume_conversation = std::move(resume_path);
    applyOAuthCredentials(config, credentials);
    // Validate the effort before any network attempt so a bad value fails
    // with its own clear error instead of following a models-API warning.
    // An explicit --effort flag wins over the environment.
    if (request.reasoning_effort) {
        config.reasoning_effort = std::move(*request.reasoning_effort);
    } else if (const char* effort = std::getenv("MICROCODEX_EFFORT"); effort != nullptr) {
        TRY_VOID(validateReasoningEffort(effort, "MICROCODEX_EFFORT"));
        config.reasoning_effort = effort;
    }
    // Keep transport selection at the executable boundary so black-box tests
    // can exercise the real CLI against a deterministic loopback server. The
    // default remains the production Codex endpoint.
    if (const std::string_view endpoint = io::environmentValue("MICROCODEX_API_ENDPOINT"); !endpoint.empty()) {
        config.endpoint = endpoint;
    }
    if (const auto applied = applyModelContextLimits(config); !applied) {
        io::err() << "Warning: " << applied.error() << ". Using built-in context limits.\n";
    }
    TRY_VOID(applyEnvironment(config));
    return config;
}

// Runs the command line and returns the exit status. An error is one line for
// the user.
std::expected<int, std::string> run(Arguments arguments, const std::string_view executable) {
    const auto done = [](const Status& status) -> std::expected<int, std::string> {
        TRY_VOID(status);
        return 0;
    };
    Arguments command = arguments;
    if (command.take("--help") || command.take("-h")) {
        printUsage(executable);
        return 0;
    }
    if (command.take("login")) {
        if (command.size() == 0) return done(browserLogin());
        if (command.size() == 1 && command.take("--device-auth")) return done(deviceLogin());
        printUsage(executable);
        return 1;
    }
    if (command.take("logout")) return done(logout());
    if (command.take("list")) return done(listSavedConversations());
    if (command.take("show")) {
        if (command.size() != 1) return std::unexpected("show requires one conversation ID");
        return done(showSavedConversation(command.next()));
    }

    auto request = parseAgentRequest(arguments);
    if (!request) {
        io::err() << request.error() << '\n';
        printUsage(executable);
        return 1;
    }
    TRY(resume_path, prepareResume(*request));
    const auto credentials = loadOAuthCredentials();
    if (!credentials) return std::unexpected("Could not load saved credentials: " + credentials.error());
    const std::optional<OAuthCredentials>& saved = *credentials;
    if (!saved) return std::unexpected(concat({"Not logged in. Run '", executable, " login' first."}));

    TRY(config, configureAgent(*request, std::move(resume_path), *saved));
    if (request->serve) return runServe(std::move(config));
    if (const std::optional<std::string>& prompt = request->prompt) return runPrompt(std::move(config), *prompt);
    TRY(commands, makeBuiltinSlashCommands());
    return done(runInteractive(std::move(config), commands));
}

}  // namespace
}  // namespace microcodex

int main(const int argc, char* argv[]) {
    const std::span<char* const> arguments(argv, static_cast<std::size_t>(argc));
    const std::string_view executable = arguments.empty() ? std::string_view("microcodex") : arguments.front();
    const auto status =
        microcodex::run(microcodex::Arguments(arguments.subspan(arguments.empty() ? 0 : 1)), executable);
    if (status) return *status;
    microcodex::io::err() << status.error() << '\n';
    return 1;
}

MICROCODEX_SIZE_END

#ifdef MICROCODEX_STATIC_RUNTIME
// Size, static build only: libc++abi's default terminate handler names the
// uncaught exception's type, which links its whole C++ demangler (about
// 90 KiB). Defining the handler variables and their setters here, as
// libc++abi's cxa_handlers.cpp does, keeps that object out of the link. An
// uncaught exception still prints its message and aborts.
namespace {

[[noreturn]] void terminateWithoutDemangling() noexcept {
    std::string message = "microcodex: terminating due to an uncaught exception";
    if (const std::exception_ptr exception = std::current_exception()) {
        try {
            std::rethrow_exception(exception);
        } catch (const std::exception& error) {
            message += std::string(": ") + error.what();
        } catch (...) {
            message += " of an unknown type";
        }
    }
    message += '\n';
    static_cast<void>(::write(STDERR_FILENO, message.data(), message.size()));
    std::abort();
}

}  // namespace

// NOLINTBEGIN: these names, types and definitions are libc++abi's ABI.
extern "C" {
void (*__cxa_terminate_handler)() = terminateWithoutDemangling;
void (*__cxa_unexpected_handler)() = terminateWithoutDemangling;
void (*__cxa_new_handler)() = nullptr;
}

namespace std {
terminate_handler set_terminate(const terminate_handler handler) noexcept {
    return __atomic_exchange_n(&__cxa_terminate_handler, handler != nullptr ? handler : terminateWithoutDemangling,
                               __ATOMIC_ACQ_REL);
}
new_handler set_new_handler(const new_handler handler) noexcept {
    return __atomic_exchange_n(&__cxa_new_handler, handler, __ATOMIC_ACQ_REL);
}
}  // namespace std
// NOLINTEND
#endif
