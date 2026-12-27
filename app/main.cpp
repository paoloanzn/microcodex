// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.
#include <unistd.h>

#include <array>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/model_requests/response_stream.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/turns/coding_agent_setup.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>

#include <cstdint>
#endif
#ifdef MICROCODEX_STATIC_RUNTIME
#include <exception>
#include <new>
#endif

#include "app/serve.h"
#include "app/terminal/session_screen.h"
#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/oauth_sign_in.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/sub_agent.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using Status = std::expected<void, std::string>;

void printUsage(const std::string_view executable) {
    io::out() << "Usage:\n";
    for (const std::string_view arguments : {
             "login [--device-auth]",
             "logout",
             "--ui (macOS)",
             "list",
             "show ID",
             "[--model MODEL] [--effort EFFORT] [--fast] resume ID [PROMPT]",
             "[--model MODEL] [--effort EFFORT] [--fast] --continue [PROMPT]",
             "[--model MODEL] [--effort EFFORT] [--fast] serve [resume ID]",
             "[--model MODEL] [--effort EFFORT] [--fast]",
             "[--model MODEL] [--effort EFFORT] [--fast] PROMPT",
         }) {
        io::out() << "  " << executable << ' ' << arguments << '\n';
    }
    io::out() << "\nEffort values: " << reasoningEffortList() << " (default: medium)\n"
              << "  MICROCODEX_EFFORT selects the effort when --effort is absent.\n"
              << "\nFast mode answers faster and can use more of your plan. Not every model has it.\n"
              << "  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.\n";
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
    bool fast = false;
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
        } else if (arguments.take("--fast")) {
            request.fast = true;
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

// Starts sub-agents and the macOS app with this build, skipping the launcher.
std::expected<std::string, std::string> executablePath() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        return std::unexpected("Could not find the MicroCodex executable");
    }
    path.resize(path.find('\0'));
    return path;
#else
    return "/proc/self/exe";
#endif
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
    TRY(window, sizeSetting("MICROCODEX_CONTEXT_WINDOW_TOKENS"));
    config.context_window_tokens = window.value_or(0);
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

// For a resumed conversation, restore its newest model (unless --model was
// given) and its working directory, and return the path of its file.
std::expected<std::optional<std::string>, std::string> prepareResume(AgentRequest& request) {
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

    if (::chdir(resumed.metadata.working_directory.c_str()) != 0) {
        return std::unexpected(io::systemError("Could not restore conversation working directory"));
    }
    return std::move(path);
}

// Build the agent configuration from the request, the saved credentials and
// the environment. A missing model catalog only prints a warning.
std::expected<CodexApiConfig, std::string> configureAgent(AgentRequest& request, std::optional<std::string> resume_path,
                                                          const OAuthCredentials& credentials) {
    // A one-shot prompt has no user to answer ask_user_question.
    const bool interactive = !request.prompt;
    // A sub-agent never starts sub-agents of its own.
    std::string sub_agent_program = isSubAgent() ? "" : executablePath().value_or("");
    auto config = makeCodingAgentConfig(std::move(request.model).value_or(std::string(default_coding_model)),
                                        interactive, std::move(sub_agent_program));
    config.interactive = interactive;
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
    const std::string_view fast = io::environmentValue("MICROCODEX_FAST");
    if (request.fast) {
        config.fast_mode = true;
    } else if (!fast.empty()) {
        if (fast != "0" && fast != "1") return std::unexpected("MICROCODEX_FAST must be 1 or 0");
        config.fast_mode = fast == "1";
    }
    // Keep transport selection at the executable boundary so black-box tests
    // can exercise the real CLI against a deterministic loopback server. The
    // default remains the production Codex endpoint.
    if (const std::string_view endpoint = io::environmentValue("MICROCODEX_API_ENDPOINT"); !endpoint.empty()) {
        config.endpoint = endpoint;
    }
    if (const auto loaded = loadModelCatalog(config); !loaded) {
        io::err() << "Warning: " << loaded.error() << ". Using built-in context limits.\n";
    }
    TRY_VOID(applyEnvironment(config));
    selectModel(config, config.model);
    if (request.fast && !usesFastMode(config)) {
        io::err() << "Warning: The models catalog has no fast mode for " << config.model << ". Using standard speed.\n";
    }
    return config;
}

#ifdef __APPLE__
Status openMacApp() {
    const auto directory = io::environmentValue("MICROCODEX_APP_DIR");
    const auto user_directory = io::environmentValue("HOME");
    std::string applications(directory);
    if (directory.empty()) {
        applications = io::join(user_directory, "Applications");
        if (user_directory.empty() || !io::isDirectory(io::join(applications, "MicroCodex.app")))
            applications = "/Applications";
    }
    const std::string app = io::join(applications, "MicroCodex.app");
    if (!io::isDirectory(app)) {
        return std::unexpected("MicroCodex.app not found. Run the MicroCodex installer on macOS 15 or later.");
    }
    TRY(binary, executablePath());
    const std::string environment = "MICROCODEX_BIN=" + binary;
    ::execl("/usr/bin/open", "open", "--env", environment.c_str(), app.c_str(), nullptr);
    return std::unexpected("Could not start /usr/bin/open");
}
#endif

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
    if (command.take("--ui")) {
        if (command.size() != 0) return std::unexpected("--ui takes no arguments");
#ifdef __APPLE__
        return done(openMacApp());
#else
        return std::unexpected("--ui requires macOS 15 or later");
#endif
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
    if (const std::optional<std::string>& prompt = request->prompt) return runPrompt(std::move(config), *prompt);
    TRY(commands, makeBuiltinSlashCommands());
    watchEndRequests();
    if (request->serve) return runServe(std::move(config), commands, end_requested);
    return done(runInteractive(std::move(config), commands, end_requested));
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
