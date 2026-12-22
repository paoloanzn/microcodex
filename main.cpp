// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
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

namespace {

using microcodex::concat;

constexpr std::string_view default_model = "gpt-6.3-astra";
constexpr std::string_view default_reasoning_effort = "medium";

std::string effortValueList() {
    std::string list;
    for (const std::string_view value : microcodex::reasoningEffortValues()) {
        if (!list.empty()) list += ", ";
        list += value;
    }
    return list;
}

void printUsage(const std::string_view executable) {
    microcodex::io::out() << "Usage:\n"
                          << "  " << executable << " login [--device-auth]\n"
                          << "  " << executable << " logout\n"
                          << "  " << executable << " list\n"
                          << "  " << executable << " show ID\n"
                          << "  " << executable << " [--model MODEL] [--effort EFFORT] resume ID [PROMPT]\n"
                          << "  " << executable << " [--model MODEL] [--effort EFFORT] --continue [PROMPT]\n"
                          << "  " << executable << " [--model MODEL] [--effort EFFORT] serve [resume ID]\n"
                          << "  " << executable << " [--model MODEL] [--effort EFFORT]\n"
                          << "  " << executable << " [--model MODEL] [--effort EFFORT] PROMPT\n"
                          << "\n"
                          << "Effort values: " << effortValueList() << " (default: medium)\n"
                          << "  MICROCODEX_EFFORT selects the effort when --effort is absent.\n";
}

// Prints the message to stderr and returns the failure exit status.
int fail(const std::string_view message) {
    microcodex::io::err() << message << '\n';
    return 1;
}

struct AgentRequest {
    std::string model{default_model};
    bool model_explicit = false;
    std::string reasoning_effort{default_reasoning_effort};
    bool reasoning_effort_explicit = false;
    bool serve = false;
    // Empty for --continue, until prepareResume() finds the conversation.
    std::optional<std::string> resume_id;
    std::optional<std::string> prompt;
};

// Parse the leading --model and --effort options, advancing argument past them.
std::expected<void, std::string> parseAgentOptions(const std::span<char* const> arguments, std::size_t& argument,
                                                   AgentRequest& request) {
    while (argument < arguments.size()) {
        const std::string_view flag(arguments[argument]);
        if (flag == "--model") {
            ++argument;
            if (argument == arguments.size()) {
                return std::unexpected("--model requires a model name");
            }
            const std::string_view value(arguments[argument]);
            // An option-looking token is not a model name; --model is
            // still missing its value.
            if (value.empty() || value.starts_with("--")) {
                return std::unexpected("--model requires a model name");
            }
            request.model = value;
            ++argument;
            request.model_explicit = true;
        } else if (flag == "--effort") {
            ++argument;
            if (argument == arguments.size()) {
                return std::unexpected(
                    concat({"--effort requires an effort value (expected one of: ", effortValueList(), ")"}));
            }
            auto valid = microcodex::validateReasoningEffort(arguments[argument], "--effort");
            if (!valid) return std::unexpected(valid.error());
            request.reasoning_effort = arguments[argument];
            ++argument;
            request.reasoning_effort_explicit = true;
        } else if (flag == "--continue") {
            ++argument;
            request.resume_id.emplace();
        } else {
            break;
        }
    }
    return {};
}

std::expected<AgentRequest, std::string> parseAgentRequest(const std::span<char* const> arguments) {
    AgentRequest request;
    std::size_t argument = 1;
    auto options = parseAgentOptions(arguments, argument, request);
    if (!options) return std::unexpected(options.error());

    request.serve = argument < arguments.size() && std::string_view(arguments[argument]) == "serve";
    if (request.serve) ++argument;
    if (argument < arguments.size() && std::string_view(arguments[argument]) == "resume") {
        ++argument;
        if (argument == arguments.size() || std::string_view(arguments[argument]).empty()) {
            return std::unexpected("resume requires a conversation ID");
        }
        request.resume_id = arguments[argument];
        ++argument;
    }

    std::string prompt;
    for (const std::string_view word : arguments.subspan(std::min(argument, arguments.size()))) {
        if (!prompt.empty()) {
            prompt += ' ';
        }
        prompt += word;
    }
    if (request.serve && !prompt.empty()) return std::unexpected("serve does not take a prompt");
    if (!prompt.empty()) request.prompt = std::move(prompt);
    return request;
}

int listSavedConversations() {
    auto conversations = microcodex::listConversations(false);
    if (!conversations) return fail(conversations.error());
    for (const auto& [created_at, conversation] : *conversations) {
        microcodex::io::out() << conversation.metadata.id << '\t' << created_at << '\t' << conversation.metadata.model
                              << '\t' << conversation.metadata.working_directory << '\n';
    }
    return 0;
}

std::expected<void, std::string> printSavedTurn(const microcodex::SavedTurn& turn) {
    for (const std::string& item : turn.items) {
        auto message = microcodex::responseMessage(item);
        if (!message) return std::unexpected(message.error());
        if (const auto& found = *message) {
            microcodex::io::out() << found->role << ": " << found->text << '\n';
            continue;
        }
        auto call = microcodex::responseToolCall(item);
        if (!call) return std::unexpected(call.error());
        if (const auto& found = *call) {
            microcodex::io::out() << "tool " << found->name << ": " << found->arguments << '\n';
            continue;
        }
        auto output = microcodex::responseToolOutput(item);
        if (!output) return std::unexpected(output.error());
        if (const auto& found = *output) {
            microcodex::io::out() << "tool output " << found->call_id << ": " << found->output << '\n';
        }
    }
    return {};
}

int showSavedConversation(const std::string_view id) {
    auto path = microcodex::conversationPath(id);
    if (!path) return fail(path.error());
    auto file = microcodex::ConversationFile::openReadOnly(*path);
    if (!file) return fail(file.error());
    auto resumed = file->resume();
    if (!resumed) return fail(resumed.error());
    auto turns = file->readTurnsBefore(file->turnCount(), std::numeric_limits<std::size_t>::max());
    if (!turns) return fail(turns.error());
    for (const microcodex::SavedTurn& turn : *turns) {
        auto printed = printSavedTurn(turn);
        if (!printed) return fail(printed.error());
    }
    return 0;
}

int completeLogin(const std::expected<microcodex::OAuthCredentials, std::string>& credentials) {
    if (!credentials) return fail("Login failed: " + credentials.error());
    auto saved = microcodex::saveOAuthCredentials(*credentials);
    if (!saved) return fail("Login succeeded, but credentials could not be saved: " + saved.error());
    microcodex::io::out() << "Logged in.\n";
    return 0;
}

int runLogin() {
    auto login = microcodex::OAuthLogin::start();
    if (!login) return fail("Login failed: " + login.error());

    microcodex::io::out() << "Open this URL to log in:\n"
                          << login->authorizationUrl() << "\n\n"
                          << "Waiting for the browser callback on port " << login->callbackPort() << "...\n"
                          << "On a remote machine? Run 'microcodex login --device-auth' instead.\n";
    return completeLogin(login->finish(std::chrono::minutes(5)));
}

int deviceLogin() {
    auto login = microcodex::startOAuthDeviceLogin();
    if (!login) return fail("Login failed: " + login.error());

    microcodex::io::out() << "Open this URL in your browser:\n"
                          << login->verification_url << "\n\n"
                          << "Enter this one-time code (expires in 15 minutes):\n"
                          << login->user_code << "\n\n"
                          << "Continue only if you started this login in MicroCodex.\n"
                          << "Waiting for authorization...\n";
    return completeLogin(microcodex::finishOAuthDeviceLogin(*login));
}

int runLogout() {
    auto logged_out = microcodex::logoutOAuth();
    if (!logged_out) return fail("Logout failed: " + logged_out.error());
    microcodex::io::out() << (*logged_out ? "Logged out.\n" : "Already logged out.\n");
    return 0;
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
    explicit HeadlessInterrupts(microcodex::CodexApi& agent) {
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

int runPrompt(microcodex::CodexApiConfig config, const std::string_view prompt) {
    bool received_text = false;
    microcodex::CodexEventEmitter events([&received_text](const microcodex::CodexEvent& event) {
        switch (event.type) {
            case microcodex::CodexEventType::TextDelta:
                microcodex::io::out() << event.text << microcodex::io::flush;
                received_text = true;
                break;
            case microcodex::CodexEventType::HookMessage:
                microcodex::io::err() << "[hook] " << event.text << '\n';
                break;
            case microcodex::CodexEventType::ToolStarted:
                microcodex::io::err() << "\n[tool " << event.tool_name << "] " << event.text << '\n';
                break;
            case microcodex::CodexEventType::ToolFinished:
                microcodex::io::err() << "[tool " << event.tool_name << (event.succeeded ? " completed]" : " failed]")
                                      << ' ' << event.text << '\n';
                break;
            default: break;
        }
    });

    config.instructions += "\n\nThis session ends with your turn, and background commands stop with it.";
    microcodex::CodexApi agent(std::move(config), events);
    microcodex::connectAgentTool(agent);
    std::expected<microcodex::CodexApiResponse, std::string> response;
    {
        const HeadlessInterrupts interrupts(agent);
        response = agent.sendUserMessage(prompt);
    }
    int status = 0;
    if (!response) {
        status = fail("Agent failed: " + response.error());
    } else {
        if (!received_text && !response->text.empty()) {
            microcodex::io::out() << response->text;
        }
        if (received_text || !response->text.empty()) {
            microcodex::io::out() << '\n';
        }
    }
    // A sub-agent's parent reads the ID from this last line of stderr.
    if (const std::optional<std::string> id = agent.conversationId(); id && microcodex::isSubAgent()) {
        microcodex::io::err() << "[conversation " << *id << "]\n";
    }
    return status;
}

// The serve protocol's name for each CodexEventType, in enum order, and the
// key its text goes under.
constexpr std::array<std::pair<std::string_view, std::string_view>, 9> json_events{{
    {"turn_started", ""},
    {"text_delta", "text"},
    {"tool_started", "args"},
    {"tool_finished", "output"},
    {"turn_completed", "text"},
    {"turn_interrupted", "reason"},
    {"error", "message"},
    {"hook", "message"},
    {"steered", "text"},
}};

// An edit's display data. Each hunk's lines are prefixed like a unified diff.
void appendEdit(std::string& line, const microcodex::EditResult& edit) {
    const auto add = [&line](const char prefix, const std::string& text) {
        if (line.back() != '[') line += ',';
        microcodex::json::appendJsonString(line, prefix + text);
    };
    line += R"(,"edit":{"path":)";
    microcodex::json::appendJsonString(line, edit.path);
    line += R"(,"hunks":[)";
    for (const microcodex::EditHunk& hunk : edit.hunks) {
        if (line.back() != '[') line += ',';
        line += concat({R"({"old_start":)", std::to_string(hunk.old_start), R"(,"new_start":)",
                        std::to_string(hunk.new_start), R"(,"lines":[)"});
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
std::string jsonEvent(const microcodex::CodexEvent& event, const std::string_view id = {}) {
    const auto& [name, text_key] = json_events.at(static_cast<std::size_t>(event.type));
    std::string line = R"({"event":")" + std::string(name) + '"';
    const auto member = [&line](const std::string_view key, const std::string_view value) {
        if (key.empty() || value.empty()) return;
        line.append(",\"").append(key).append("\":");
        microcodex::json::appendJsonString(line, value);
    };
    if (!id.empty()) line.append(R"(,"id":)").append(id);
    member("turn", event.turn_id);
    member("call", event.call_id);
    member("tool", event.tool_name);
    member(text_key, event.text);
    if (event.type == microcodex::CodexEventType::ToolFinished)
        line += event.succeeded ? R"(,"ok":true)" : R"(,"ok":false)";
    if (event.edit) appendEdit(line, *event.edit);
    return line + '}';
}

void startServedTurn(const microcodex::CodexApi& agent, microcodex::detail::TurnWorker& turn, std::string message) {
    turn.start(std::move(message));
    // Until the turn runs, so that an interrupt sent right after the send reaches it.
    while (!agent.turnInProgress() && !turn.ready()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Waits for the next line of stdin. Meanwhile, while no turn runs, a
// background command that ended starts one. Returns false when the session is
// to end.
bool nextCommand(microcodex::io::LineReader& input, microcodex::CodexApi& agent, microcodex::detail::TurnWorker& turn,
                 std::string& line) {
    while (microcodex::detail::end_requested == 0) {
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
int runServe(microcodex::CodexApiConfig config) {
    std::mutex output;
    const auto print = [&output](const microcodex::CodexEvent& event, const std::string_view id = {}) {
        const std::lock_guard lock(output);
        microcodex::io::out() << jsonEvent(event, id) << '\n' << microcodex::io::flush;
    };
    microcodex::CodexEventEmitter events([&print](const microcodex::CodexEvent& event) { print(event); });
    microcodex::CodexApi agent(std::move(config), events);
    microcodex::connectAgentTool(agent);
    if (auto ready = agent.initializeConversation(); !ready) {
        print({.type = microcodex::CodexEventType::Error, .text = std::move(ready.error())});
        return 1;
    }
    std::string conversation = R"({"event":"conversation","id":)";
    microcodex::json::appendJsonString(conversation, agent.conversationId().value_or(""));
    microcodex::io::out() << conversation << "}\n" << microcodex::io::flush;

    // A turn's result needs no reply: its last event already reports it.
    microcodex::detail::TurnWorker turn(agent);
    microcodex::io::LineReader input(microcodex::io::File::borrow(STDIN_FILENO));
    microcodex::detail::watchEndRequests();
    for (std::string line; nextCommand(input, agent, turn, line);) {
        const auto op = microcodex::json::jsonStringMember(line, "op");
        const auto text = microcodex::json::jsonStringMember(line, "text");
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
        const auto id = microcodex::json::findJsonMember(line, "id");
        print({.type = microcodex::CodexEventType::Error, .text = std::move(error)},
              id ? id->value_or(std::string_view()) : std::string_view());
    }
    agent.shutdown();
    return 0;  // turn's destructor waits for a running turn to end.
}

std::expected<void, std::string> applySizeEnvironment(const char* name, std::size_t& destination) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return {};
    const std::string_view digits(text);
    const char* const end = std::to_address(digits.end());
    std::size_t value = 0;
    const auto [parsed_end, error] = std::from_chars(std::to_address(digits.begin()), end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::unexpected(std::string(name) + " must be an unsigned integer");
    }
    destination = value;
    return {};
}

std::expected<void, std::string> applyToolTimeoutEnvironment(microcodex::CodexApiConfig& config) {
    auto parsed =
        applySizeEnvironment("MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS", config.tool_execution_timeout_seconds);
    if (!parsed) return parsed;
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

std::expected<void, std::string> applyConversationEnvironment(microcodex::CodexApiConfig& config) {
    // Kept as an override too, so /model does not replace it with the new
    // model's catalog threshold.
    if (const char* text = std::getenv("MICROCODEX_COMPACT_AT_TOKENS"); text != nullptr && *text != '\0') {
        std::size_t compact_at_tokens = 0;
        auto compact_at = applySizeEnvironment("MICROCODEX_COMPACT_AT_TOKENS", compact_at_tokens);
        if (!compact_at) return compact_at;
        config.compaction.compact_at_tokens = compact_at_tokens;
        config.compact_at_tokens_override = compact_at_tokens;
    }
    auto retained =
        applySizeEnvironment("MICROCODEX_RETAINED_CONTEXT_TOKENS", config.compaction.retained_context_tokens);
    if (!retained) return retained;
    // A sub-agent works on its parent's files, which the parent's turn
    // snapshot already holds.
    const char* snapshots = std::getenv("MICROCODEX_WORKSPACE_SNAPSHOTS");
    config.sub_agent = microcodex::isSubAgent();
    config.workspace_snapshots = !config.sub_agent && (snapshots == nullptr || std::string_view(snapshots) != "0");
    return applyToolTimeoutEnvironment(config);
}

std::expected<void, std::string> applyEffortEnvironment(microcodex::CodexApiConfig& config,
                                                        const bool effort_explicit) {
    // An explicit --effort flag wins over the environment.
    if (effort_explicit) return {};
    const char* value = std::getenv("MICROCODEX_EFFORT");
    if (value == nullptr) return {};
    auto valid = microcodex::validateReasoningEffort(value, "MICROCODEX_EFFORT");
    if (!valid) return std::unexpected(valid.error());
    config.reasoning_effort = value;
    return {};
}

std::expected<void, std::string> applyModelContextLimits(microcodex::CodexApiConfig& config) {
    auto models = microcodex::fetchModelContextLimits(config.endpoint, config.access_token, config.account_id);
    if (!models) return std::unexpected(models.error());
    // Kept even when it does not list the starting model, so /model can
    // still switch to a model it does list.
    config.models = std::move(*models);
    const microcodex::ModelContextLimits* model = microcodex::findModelContextLimits(config.models, config.model);
    if (model == nullptr)
        return std::unexpected(concat({"Models API did not return metadata for '", config.model, "'"}));
    config.compaction = microcodex::compactionConfigForModel(*model, config.compaction.retained_context_tokens);
    return {};
}

// Run the subcommands that do not start an agent session. Returns nullopt when
// the arguments select an agent session instead.
std::optional<int> runCommand(const std::span<char* const> arguments, const std::string_view executable) {
    if (arguments.size() <= 1) return std::nullopt;
    const std::string_view command(arguments[1]);
    if (command == "--help" || command == "-h") {
        printUsage(executable);
        return 0;
    }
    if (command == "login") {
        if (arguments.size() == 2) return runLogin();
        if (arguments.size() == 3 && std::string_view(arguments[2]) == "--device-auth") return deviceLogin();
        printUsage(executable);
        return 1;
    }
    if (command == "logout") {
        return runLogout();
    }
    if (command == "list") {
        return listSavedConversations();
    }
    if (command == "show") {
        if (arguments.size() != 3) return fail("show requires one conversation ID");
        return showSavedConversation(arguments[2]);
    }
    return std::nullopt;
}

// For a resumed conversation, restore its newest model (unless --model was
// given) and its working directory, and return the path of its file.
std::expected<std::optional<std::filesystem::path>, std::string> prepareResume(AgentRequest& request) {
    std::optional<std::string>& resume_id = request.resume_id;
    if (!resume_id) return std::optional<std::filesystem::path>{};
    if (resume_id->empty()) {
        auto recent = microcodex::listConversations(true);
        if (!recent) return std::unexpected(recent.error());
        if (recent->empty()) return std::unexpected("There is no conversation to continue in this directory");
        resume_id = std::move(recent->begin()->second.metadata.id);
    }

    auto path = microcodex::conversationPath(*resume_id);
    if (!path) return std::unexpected(path.error());
    // resume() checks every record and reports the newest model record as
    // the metadata's model.
    auto file = microcodex::ConversationFile::openReadOnly(*path);
    if (!file) return std::unexpected(file.error());
    auto resumed = file->resume();
    if (!resumed) return std::unexpected(resumed.error());
    if (!request.model_explicit) request.model = std::move(resumed->metadata.model);

    std::error_code error;
    std::filesystem::current_path(resumed->metadata.working_directory, error);
    if (error) {
        return std::unexpected("Could not restore conversation working directory: " + error.message());
    }
    return std::optional<std::filesystem::path>{std::move(*path)};
}

// Build the agent configuration from the request, the saved credentials and
// the environment. A missing model catalog only prints a warning.
std::expected<microcodex::CodexApiConfig, std::string> configureAgent(AgentRequest& request,
                                                                      std::optional<std::filesystem::path> resume_path,
                                                                      const microcodex::OAuthCredentials& credentials) {
    // Only the terminal UI has a user to answer ask_user_question.
    const bool interactive = !request.serve && !request.prompt;
    auto config = microcodex::makeCodingAgentConfig(std::move(request.model), interactive);
    config.reasoning_effort = std::move(request.reasoning_effort);
    config.resume_conversation = std::move(resume_path);
    microcodex::applyOAuthCredentials(config, credentials);
    // Validate the effort before any network attempt so a bad value fails
    // with its own clear error instead of following a models-API warning.
    auto effort_config = applyEffortEnvironment(config, request.reasoning_effort_explicit);
    if (!effort_config) return std::unexpected(effort_config.error());
    // Keep transport selection at the executable boundary so black-box tests
    // can exercise the real CLI against a deterministic loopback server. The
    // default remains the production Codex endpoint.
    if (const char* endpoint = std::getenv("MICROCODEX_API_ENDPOINT"); endpoint != nullptr && *endpoint != '\0') {
        config.endpoint = endpoint;
    }
    auto model_context = applyModelContextLimits(config);
    if (!model_context) {
        microcodex::io::err() << "Warning: " << model_context.error() << ". Using built-in context limits.\n";
    }
    auto configured = applyConversationEnvironment(config);
    if (!configured) return std::unexpected(configured.error());
    return config;
}

int runAgent(const std::span<char* const> arguments, const std::string_view executable) {
    auto request = parseAgentRequest(arguments);
    if (!request) {
        microcodex::io::err() << request.error() << '\n';
        printUsage(executable);
        return 1;
    }

    auto resume_path = prepareResume(*request);
    if (!resume_path) return fail(resume_path.error());
    auto credentials = microcodex::loadOAuthCredentials();
    if (!credentials) return fail("Could not load saved credentials: " + credentials.error());
    const std::optional<microcodex::OAuthCredentials>& saved_credentials = *credentials;
    if (!saved_credentials) return fail(concat({"Not logged in. Run '", executable, " login' first."}));

    auto config = configureAgent(*request, std::move(*resume_path), *saved_credentials);
    if (!config) return fail(config.error());
    if (request->serve) {
        return runServe(std::move(*config));
    }
    if (const std::optional<std::string>& prompt = request->prompt) {
        return runPrompt(std::move(*config), *prompt);
    }

    auto commands = microcodex::makeBuiltinSlashCommands();
    if (!commands) return fail(commands.error());
    auto result = microcodex::runInteractive(std::move(*config), *commands);
    if (!result) return fail(result.error());
    return 0;
}

}  // namespace

int main(const int argc, char* argv[]) {
    const std::span<char* const> arguments(argv, static_cast<std::size_t>(argc));
    const std::string_view executable = arguments.empty() ? std::string_view("microcodex") : arguments.front();
    if (const std::optional<int> status = runCommand(arguments, executable)) {
        return *status;
    }
    return runAgent(arguments, executable);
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
