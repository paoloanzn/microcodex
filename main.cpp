// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.

#include <array>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#ifdef MICROCODEX_STATIC_RUNTIME
#include <unistd.h>

#include <exception>
#include <new>
#endif

#include "agent.h"
#include "api.h"
#include "concat.h"
#include "conversation.h"
#include "event-emitter.h"
#include "io.h"
#include "json.h"
#include "model-catalog.h"
#include "oauth.h"
#include "response-item.h"
#include "serve.h"
#include "size-policy.h"
#include "slash-command.h"
#include "ui.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using Status = std::expected<void, std::string>;

void printUsage(const std::string_view executable) {
    io::out() << "Usage:\n";
    constexpr std::string_view provider = " [--provider openai|anthropic]";
    constexpr std::string_view session = " [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]";
    static constexpr auto usage = std::to_array<std::pair<std::string_view, std::string_view>>({
        {"", " login [openai|anthropic|--device-auth]"},
        {"", " logout [openai|anthropic]"},
        {provider, " list"},
        {provider, " show ID"},
        {session, " resume ID [PROMPT]"},
        {session, " --continue [PROMPT]"},
        {session, " serve [resume ID]"},
        {session, ""},
        {session, " PROMPT"},
    });
    for (const auto& [options, command] : usage) io::out() << "  " << executable << options << command << '\n';
    io::out() << "\nOpenAI effort: " << supportedEfforts(Provider::OpenAI).list() << " (default: medium)\n"
              << "Anthropic effort: " << supportedEfforts(Provider::Anthropic).list() << " (varies by model)\n"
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
    enum class Mode : unsigned char { Chat, Serve, List, Show };
    Mode mode = Mode::Chat;
    Provider provider = Provider::OpenAI;
    std::optional<std::string> model;
    std::optional<std::string_view> reasoning_effort;
    // For show and resume. Empty for --continue until prepareResume() finds it.
    std::optional<std::string> conversation_id;
    std::optional<std::string> prompt;
};

Status parseOptions(Arguments& arguments, AgentRequest& request) {
    for (;;) {
        if (arguments.take("--provider")) {
            TRY(provider, parseProvider(arguments.next()));
            request.provider = provider;
        } else if (arguments.take("--model")) {
            request.model = arguments.next();
            // An option-looking token is not a model name; --model is
            // still missing its value.
            if (request.model->empty() || request.model->starts_with("--")) {
                return std::unexpected("--model requires a model name");
            }
        } else if (arguments.take("--effort")) {
            request.reasoning_effort = arguments.next();
        } else if (arguments.take("--continue")) {
            request.conversation_id.emplace();
        } else {
            return {};
        }
    }
}

std::expected<AgentRequest, std::string> parseAgentRequest(Arguments arguments) {
    AgentRequest request;
    TRY_VOID(parseOptions(arguments, request));
    // Only --provider can precede a history command. In particular, keep
    // `--continue list ...` and `--model MODEL show ...` as prompts.
    if (!request.model && !request.reasoning_effort && !request.conversation_id) {
        if (arguments.take("list")) {
            if (arguments.size() != 0) return std::unexpected("list does not take arguments");
            request.mode = AgentRequest::Mode::List;
            return request;
        }
        if (arguments.take("show")) {
            if (arguments.size() != 1) return std::unexpected("show requires one conversation ID");
            request.mode = AgentRequest::Mode::Show;
            request.conversation_id = arguments.next();
            return request;
        }
    }
    if (arguments.take("serve")) request.mode = AgentRequest::Mode::Serve;
    if (arguments.take("resume")) {
        request.conversation_id = arguments.next();
        if (request.conversation_id->empty()) return std::unexpected("resume requires a conversation ID");
    }

    std::string prompt;
    while (arguments.size() != 0) {
        if (!prompt.empty()) prompt += ' ';
        prompt += arguments.next();
    }
    if (request.mode == AgentRequest::Mode::Serve && !prompt.empty())
        return std::unexpected("serve does not take a prompt");
    if (!prompt.empty()) request.prompt = std::move(prompt);
    return request;
}

Status listSavedConversations(const Provider provider) {
    TRY(conversations, listConversations(false, provider));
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

Status showSavedConversation(const std::string_view id, const Provider provider) {
    TRY(path, conversationPath(id, provider));
    TRY(file, ConversationFile::openReadOnly(path));
    TRY_VOID(file.resume(provider));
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

Status browserLogin(const Provider provider) {
    auto login = OAuthLogin::start(oauthOptions(provider));
    if (!login) return std::unexpected("Login failed: " + login.error());
    io::out() << "Open this URL to log in:\n"
              << login->authorizationUrl() << "\n\n"
              << "Waiting for the browser callback on port " << login->callbackPort() << "...\n";
    if (provider == Provider::OpenAI)
        io::out() << "On a remote machine? Run 'microcodex login --device-auth' instead.\n";
    io::out() << io::flush;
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

Status logout(const Provider provider) {
    const auto logged_out = logoutOAuth(provider);
    if (!logged_out) return std::unexpected("Logout failed: " + logged_out.error());
    io::out() << (*logged_out ? "Logged out.\n" : "Already logged out.\n");
    return {};
}

// Turns SIGINT, SIGTERM and SIGHUP during a headless turn into
// Agent::interrupt(), so the turn stops its tools and their commands before
// MicroCodex exits, instead of leaving them running. This is also how a parent
// agent stops a sub-agent. A second signal exits at once. A signal ignored on entry, as
// SIGINT is in a background job, stays ignored.
class HeadlessInterrupts {
public:
    // Must run before any other thread starts, so every thread blocks the
    // signals and only the watcher receives them.
    explicit HeadlessInterrupts(Agent& agent) {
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

int runPrompt(AgentConfig config, const std::string_view prompt) {
    bool received_text = false;
    AgentEventEmitter events([&received_text](const AgentEvent& event) {
        switch (event.type) {
            case AgentEventType::TextDelta:
                io::out() << event.text << io::flush;
                received_text = true;
                break;
            case AgentEventType::HookMessage: io::err() << "[hook] " << event.text << '\n'; break;
            case AgentEventType::ToolStarted:
                io::err() << "\n[tool " << event.tool_name << "] " << event.text << '\n';
                break;
            case AgentEventType::ToolFinished:
                io::err() << "[tool " << event.tool_name << (event.succeeded ? " completed]" : " failed]") << ' '
                          << event.text << '\n';
                break;
            default: break;
        }
    });

    Agent agent(std::move(config), events);
    connectAgentTool(agent);
    std::expected<AgentResponse, std::string> response;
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

std::expected<void, std::string> applyEnvironment(AgentConfig& config) {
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

std::expected<void, std::string> applyModelContextLimits(AgentConfig& config, const bool choose_default) {
    const auto fetch = [&config] {
        return fetchModelContextLimits(config.provider, config.endpoint, config.access_token, config.account_id);
    };
    auto models = fetch();
    if (!models && models.error().starts_with("Models API returned HTTP 401") && renewAccessToken(config)) {
        models = fetch();
    }
    if (!models) {
        if (config.provider != Provider::Anthropic) return std::unexpected(std::move(models.error()));
        io::err() << "Warning: " << models.error() << ". Using built-in Anthropic catalog.\n";
        config.models = anthropic::fallbackModels();
    } else {
        config.models = std::move(*models);
    }
    if (choose_default && config.provider == Provider::Anthropic) {
        config.model = anthropic::defaultModel(config.models);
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
    std::optional<std::string>& resume_id = request.conversation_id;
    if (!resume_id) return std::nullopt;
    if (resume_id->empty()) {
        TRY(recent, listConversations(true, request.provider));
        if (recent.empty()) return std::unexpected("There is no conversation to continue in this directory");
        resume_id = std::move(recent.begin()->second.metadata.id);
    }

    TRY(path, conversationPath(*resume_id, request.provider));
    // resume() checks ownership and reports the newest model record as
    // the metadata's model.
    TRY(file, ConversationFile::openReadOnly(path));
    TRY(resumed, file.resume(request.provider));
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
std::expected<AgentConfig, std::string> configureAgent(AgentRequest& request,
                                                       std::optional<std::filesystem::path> resume_path,
                                                       const OAuthCredentials& credentials) {
    // A one-shot prompt has no user to answer ask_user_question.
    const bool interactive = !request.prompt;
    const bool choose_default = !request.model;  // prepareResume has already restored any saved choice.
    auto config = makeCodingAgentConfig(
        credentials.provider, std::move(request.model).value_or(std::string(defaults(credentials.provider).model)),
        interactive);
    config.resume_conversation = std::move(resume_path);
    applyOAuthCredentials(config, credentials);
    // Reject invalid provider values before discovery. The selector can
    // narrow the list further, but only after the actual model is known.
    std::string_view effort_source;
    if (request.reasoning_effort) {
        effort_source = "--effort";
        config.reasoning_effort = *request.reasoning_effort;
    } else if (const char* value = std::getenv("MICROCODEX_EFFORT"); value != nullptr) {
        effort_source = "MICROCODEX_EFFORT";
        TRY_VOID(supportedEfforts(config.provider).validate(value, effort_source));
        config.reasoning_effort = value;
    }
    // Keep transport selection at the executable boundary so black-box tests
    // can exercise the real CLI against a deterministic loopback server. The
    // default is the selected provider's production endpoint.
    if (const std::string_view endpoint = io::environmentValue("MICROCODEX_API_ENDPOINT"); !endpoint.empty()) {
        config.endpoint = endpoint;
    }
    if (const auto applied = applyModelContextLimits(config, choose_default); !applied) {
        io::err() << "Warning: " << applied.error() << ". Using built-in context limits.\n";
    }
    const EffortLevels levels = config.effortLevels();
    if (!effort_source.empty()) {
        TRY_VOID(levels.validate(config.reasoning_effort, effort_source));
    } else {
        config.reasoning_effort = levels.adjusted(config.reasoning_effort);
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
    const bool login = command.take("login");
    if (login || command.take("logout")) {
        if (login && command.size() == 1 && command.take("--device-auth")) return done(deviceLogin());
        TRY(provider, parseProvider(command.size() == 0 ? "openai" : command.next()));
        if (command.size() != 0) return std::unexpected("Unexpected login or logout argument");
        return done(login ? browserLogin(provider) : logout(provider));
    }

    auto request = parseAgentRequest(arguments);
    if (!request) {
        io::err() << request.error() << '\n';
        printUsage(executable);
        return 1;
    }
    const Provider provider = request->provider;
    if (request->mode == AgentRequest::Mode::List) return done(listSavedConversations(provider));
    if (request->mode == AgentRequest::Mode::Show) {
        const auto& id = request->conversation_id;
        if (!id) return std::unexpected("show requires one conversation ID");
        return done(showSavedConversation(*id, provider));
    }

    TRY(resume_path, prepareResume(*request));
    if (const auto& effort = request->reasoning_effort) {
        const auto valid = supportedEfforts(provider).validate(*effort, "--effort");
        if (!valid) {
            printUsage(executable);
            return std::unexpected(valid.error());
        }
    }
    const auto credentials = loadOAuthCredentials(provider);
    if (!credentials) return std::unexpected("Could not load saved credentials: " + credentials.error());
    const std::optional<OAuthCredentials>& saved = *credentials;
    if (!saved)
        return std::unexpected(concat({"Not logged in. Run '", executable, " login",
                                       provider == Provider::Anthropic ? " anthropic" : "", "' first."}));

    TRY(config, configureAgent(*request, std::move(resume_path), *saved));
    if (const std::optional<std::string>& prompt = request->prompt) return runPrompt(std::move(config), *prompt);
    TRY(commands, makeBuiltinSlashCommands(provider));
    if (request->mode == AgentRequest::Mode::Serve) return runServe(std::move(config), commands);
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
