// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <pthread.h>

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.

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
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "agent.h"
#include "api.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "json.h"
#include "model-catalog.h"
#include "oauth.h"
#include "response-item.h"
#include "slash-command.h"
#include "ui.h"

namespace {

constexpr std::string_view default_model = "gpt-6.2-sol";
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
    std::cout << "Usage:\n"
              << "  " << executable << " login [--device-auth]\n"
              << "  " << executable << " logout\n"
              << "  " << executable << " list\n"
              << "  " << executable << " show ID\n"
              << "  " << executable << " [--model MODEL] [--effort EFFORT] resume ID [PROMPT]\n"
              << "  " << executable << " [--model MODEL] [--effort EFFORT] serve [resume ID]\n"
              << "  " << executable << " [--model MODEL] [--effort EFFORT]\n"
              << "  " << executable << " [--model MODEL] [--effort EFFORT] PROMPT\n"
              << "\n"
              << "Effort values: " << effortValueList() << " (default: medium)\n"
              << "  MICROCODEX_EFFORT selects the effort when --effort is absent.\n";
}

struct AgentRequest {
    std::string model;
    bool model_explicit;
    std::optional<std::string> prompt;
    std::optional<std::string> resume_id;
    std::string reasoning_effort;
    bool reasoning_effort_explicit = false;
    bool serve = false;
};

struct AgentOptions {
    std::string model{default_model};
    bool model_explicit = false;
    std::string reasoning_effort{default_reasoning_effort};
    bool reasoning_effort_explicit = false;
};

// Parse the leading --model and --effort options, advancing argument past them.
std::expected<AgentOptions, std::string> parseAgentOptions(const std::span<char* const> arguments,
                                                           std::size_t& argument) {
    AgentOptions options;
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
            options.model = value;
            ++argument;
            options.model_explicit = true;
        } else if (flag == "--effort") {
            ++argument;
            if (argument == arguments.size()) {
                return std::unexpected("--effort requires an effort value (expected one of: " + effortValueList() +
                                       ")");
            }
            auto valid = microcodex::validateReasoningEffort(arguments[argument], "--effort");
            if (!valid) return std::unexpected(valid.error());
            options.reasoning_effort = arguments[argument];
            ++argument;
            options.reasoning_effort_explicit = true;
        } else {
            break;
        }
    }
    return options;
}

std::expected<AgentRequest, std::string> parseAgentRequest(const std::span<char* const> arguments) {
    std::size_t argument = 1;
    auto options = parseAgentOptions(arguments, argument);
    if (!options) return std::unexpected(options.error());

    const bool serve = argument < arguments.size() && std::string_view(arguments[argument]) == "serve";
    if (serve) ++argument;
    std::optional<std::string> resume_id;
    if (argument < arguments.size() && std::string_view(arguments[argument]) == "resume") {
        ++argument;
        if (argument == arguments.size() || std::string_view(arguments[argument]).empty()) {
            return std::unexpected("resume requires a conversation ID");
        }
        resume_id = arguments[argument];
        ++argument;
    }

    std::string prompt;
    for (const std::string_view word : arguments.subspan(std::min(argument, arguments.size()))) {
        if (!prompt.empty()) {
            prompt += ' ';
        }
        prompt += word;
    }
    if (serve && !prompt.empty()) return std::unexpected("serve does not take a prompt");
    return AgentRequest{
        .model = std::move(options->model),
        .model_explicit = options->model_explicit,
        .prompt = prompt.empty() ? std::nullopt : std::optional<std::string>(std::move(prompt)),
        .resume_id = std::move(resume_id),
        .reasoning_effort = std::move(options->reasoning_effort),
        .reasoning_effort_explicit = options->reasoning_effort_explicit,
        .serve = serve,
    };
}

std::expected<std::filesystem::path, std::string> conversationPath(const std::string_view id) {
    if (id.empty() || id.find('/') != std::string_view::npos || id == "." || id == "..") {
        return std::unexpected("Invalid conversation ID");
    }
    auto directory = microcodex::conversationDirectory();
    if (!directory) return std::unexpected(directory.error());
    std::filesystem::path filename(id);
    if (filename.extension() != ".jsonl") filename += ".jsonl";
    std::filesystem::path path = *directory / filename;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::unexpected("Conversation '" + std::string(id) + "' was not found");
    }
    return path;
}

int listSavedConversations() {
    auto directory = microcodex::conversationDirectory();
    if (!directory) {
        std::cerr << directory.error() << '\n';
        return 1;
    }
    auto conversations = microcodex::listConversations(*directory);
    if (!conversations) {
        std::cerr << conversations.error() << '\n';
        return 1;
    }
    for (const microcodex::ConversationSummary& conversation : *conversations) {
        std::cout << conversation.metadata.id << '\t' << conversation.metadata.created_at << '\t'
                  << conversation.metadata.model << '\t' << conversation.metadata.working_directory << '\n';
    }
    return 0;
}

std::expected<void, std::string> printSavedTurn(const microcodex::SavedTurn& turn) {
    for (const std::string& item : turn.items) {
        auto message = microcodex::responseMessage(item);
        if (!message) return std::unexpected(message.error());
        if (const auto& found = *message) {
            std::cout << found->role << ": " << found->text << '\n';
            continue;
        }
        auto call = microcodex::responseToolCall(item);
        if (!call) return std::unexpected(call.error());
        if (const auto& found = *call) {
            std::cout << "tool " << found->name << ": " << found->arguments << '\n';
            continue;
        }
        auto output = microcodex::responseToolOutput(item);
        if (!output) return std::unexpected(output.error());
        if (const auto& found = *output) {
            std::cout << "tool output " << found->call_id << ": " << found->output << '\n';
        }
    }
    return {};
}

int showSavedConversation(const std::string_view id) {
    auto path = conversationPath(id);
    if (!path) {
        std::cerr << path.error() << '\n';
        return 1;
    }
    auto file = microcodex::ConversationFile::openReadOnly(*path);
    if (!file) {
        std::cerr << file.error() << '\n';
        return 1;
    }
    auto resumed = file->resume();
    if (!resumed) {
        std::cerr << resumed.error() << '\n';
        return 1;
    }
    auto turns = file->readTurnsBefore(file->turnCount(), std::numeric_limits<std::size_t>::max());
    if (!turns) {
        std::cerr << turns.error() << '\n';
        return 1;
    }
    for (const microcodex::SavedTurn& turn : *turns) {
        auto printed = printSavedTurn(turn);
        if (!printed) {
            std::cerr << printed.error() << '\n';
            return 1;
        }
    }
    return 0;
}

int completeLogin(const std::expected<microcodex::OAuthCredentials, std::string>& credentials) {
    if (!credentials) {
        std::cerr << "Login failed: " << credentials.error() << '\n';
        return 1;
    }
    auto saved = microcodex::saveOAuthCredentials(*credentials);
    if (!saved) {
        std::cerr << "Login succeeded, but credentials could not be saved: " << saved.error() << '\n';
        return 1;
    }
    std::cout << "Logged in.\n";
    return 0;
}

int runLogin() {
    auto login = microcodex::OAuthLogin::start();
    if (!login) {
        std::cerr << "Login failed: " << login.error() << '\n';
        return 1;
    }

    std::cout << "Open this URL to log in:\n"
              << login->authorizationUrl() << "\n\n"
              << "Waiting for the browser callback on port " << login->callbackPort() << "...\n"
              << "On a remote machine? Run 'microcodex login --device-auth' instead.\n";
    return completeLogin(login->finish(std::chrono::minutes(5)));
}

int deviceLogin() {
    auto login = microcodex::startOAuthDeviceLogin();
    if (!login) {
        std::cerr << "Login failed: " << login.error() << '\n';
        return 1;
    }

    std::cout << "Open this URL in your browser:\n"
              << login->verification_url << "\n\n"
              << "Enter this one-time code (expires in 15 minutes):\n"
              << login->user_code << "\n\n"
              << "Continue only if you started this login in MicroCodex.\n"
              << "Waiting for authorization...\n";
    return completeLogin(microcodex::finishOAuthDeviceLogin(*login));
}

int runLogout() {
    auto logged_out = microcodex::logoutOAuth();
    if (!logged_out) {
        std::cerr << "Logout failed: " << logged_out.error() << '\n';
        return 1;
    }
    std::cout << (*logged_out ? "Logged out.\n" : "Already logged out.\n");
    return 0;
}

// The serve protocol's name for each CodexEventType, in enum order, and the
// key its text goes under.
constexpr std::array<std::pair<std::string_view, std::string_view>, 7> json_events{{
    {"turn_started", ""},
    {"text_delta", "text"},
    {"tool_started", "args"},
    {"tool_finished", "output"},
    {"turn_completed", "text"},
    {"turn_interrupted", "reason"},
    {"error", "message"},
}};

// An edit's display data. Each hunk's lines are prefixed like a unified diff.
void appendEdit(std::string& line, const microcodex::EditResult& edit) {
    const auto add = [&line](const char prefix, const std::string& text) {
        if (line.back() != '[') line += ',';
        microcodex::json::appendString(line, prefix + text);
    };
    line += R"(,"edit":{"path":)";
    microcodex::json::appendString(line, edit.path);
    line += R"(,"hunks":[)";
    for (const microcodex::EditHunk& hunk : edit.hunks) {
        if (line.back() != '[') line += ',';
        line += R"({"old_start":)" + std::to_string(hunk.old_start) + R"(,"new_start":)" +
                std::to_string(hunk.new_start) + R"(,"lines":[)";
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
        microcodex::json::appendString(line, value);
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

// Prints an event for a person: the answer goes to stdout, tool activity and
// failures to stderr. Returns false for an event that ends the turn in failure.
bool printForPerson(const microcodex::CodexEvent& event, bool& received_text) {
    switch (event.type) {
        case microcodex::CodexEventType::TextDelta:
            std::cout << event.text << std::flush;
            received_text = true;
            break;
        case microcodex::CodexEventType::ToolStarted:
            std::cerr << "\n[tool " << event.tool_name << "] " << event.text << '\n';
            break;
        case microcodex::CodexEventType::ToolFinished:
            std::cerr << "[tool " << event.tool_name << (event.succeeded ? " completed]" : " failed]") << ' '
                      << event.text << '\n';
            break;
        case microcodex::CodexEventType::TurnCompleted:
            if (received_text) std::cout << '\n';
            break;
        case microcodex::CodexEventType::TurnInterrupted:
        case microcodex::CodexEventType::Error: std::cerr << "Agent failed: " << event.text << '\n'; return false;
        default: break;
    }
    return true;
}

using TurnFuture = std::future<std::expected<microcodex::CodexApiResponse, std::string>>;

// Serves the conversation as JSON lines until stdin closes, which interrupts
// a running turn. A rejected command gets an error event that repeats its id.
void serveCommands(microcodex::CodexApi& agent, const TurnFuture& turn, const auto& send, const auto& print) {
    std::string conversation = R"({"event":"conversation","id":)";
    microcodex::json::appendString(conversation, agent.conversationId().value_or(""));
    std::cout << conversation << "}\n" << std::flush;
    for (std::string line; std::getline(std::cin, line);) {
        const auto id = microcodex::json::findJsonMember(line, "id");
        const auto op = microcodex::json::jsonStringMember(line, "op");
        const auto text = microcodex::json::jsonStringMember(line, "text");
        std::string message = text ? text->value_or("") : "";
        std::string error;
        if (!op || !text) {
            error = "Invalid command: " + (op ? text.error() : op.error());
        } else if (*op == "interrupt") {
            agent.interrupt();
        } else if (*op != "send" || message.empty()) {
            error = R"(Expected {"op":"send","text":"..."} or {"op":"interrupt"})";
        } else if (turn.valid() && turn.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            error = "A turn is already running";
        } else {
            send(std::move(message));
        }
        if (error.empty()) continue;
        print({.type = microcodex::CodexEventType::Error, .text = std::move(error)},
              id ? id->value_or(std::string_view()) : std::string_view());
    }
    agent.interrupt();
}

// Blocks SIGINT and SIGTERM so that only sigwait() receives them, and returns
// one of them to wake it with, or 0 when both are ignored. A signal ignored on
// entry, as SIGINT is in a background job, stays ignored. Must run before any
// other thread starts, so that every thread inherits the mask.
int blockInterruptSignals(sigset_t& signals) {
    sigemptyset(&signals);
    int wake_signal = 0;
    for (const int signal_number : {SIGINT, SIGTERM}) {
        struct sigaction action {};
        if (sigaction(signal_number, nullptr, &action) == 0 && action.sa_handler != SIG_IGN) {
            sigaddset(&signals, signal_number);
            wake_signal = signal_number;
        }
    }
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    return wake_signal;
}

// Runs a session without the terminal UI. With a prompt it runs that one turn
// for a person, and SIGINT or SIGTERM interrupts it: this is also how a parent
// agent stops a sub-agent. Without one it serves the conversation as JSON
// lines. Either way the turn runs on a worker while this thread waits for
// signals or commands.
int runHeadless(microcodex::CodexApiConfig config, const std::optional<std::string>& prompt) {
    sigset_t signals{};
    const int wake_signal = prompt ? blockInterruptSignals(signals) : 0;

    std::mutex output;
    bool received_text = false;
    int status = 0;
    const auto print = [&](const microcodex::CodexEvent& event, const std::string_view id = {}) {
        const std::lock_guard lock(output);
        if (!prompt) {
            std::cout << jsonEvent(event, id) << '\n' << std::flush;
        } else if (!printForPerson(event, received_text)) {
            status = 1;
        }
    };
    microcodex::CodexEventEmitter events([&print](const microcodex::CodexEvent& event) { print(event); });
    microcodex::CodexApi agent(std::move(config), events);
    microcodex::connectAgentTool(agent);
    if (auto ready = agent.initializeConversation(); !ready) {
        print({.type = microcodex::CodexEventType::Error, .text = std::move(ready.error())});
        return 1;
    }

    TurnFuture turn;
    std::atomic<bool> finished = false;
    const pthread_t waiter = pthread_self();
    const auto send = [&](std::string message) {
        turn = std::async(std::launch::async, [&, message = std::move(message)] {
            auto result = agent.sendUserMessage(message);
            finished = true;
            // Wakes the sigwait() below. It must be a signal it waits for:
            // macOS discards an ignored one even when blocked.
            if (wake_signal != 0) pthread_kill(waiter, wake_signal);
            return result;
        });
        // So that an interrupt sent right after the send cannot arrive before the turn starts.
        while (!agent.turnInProgress() && turn.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {}
    };
    if (prompt) {
        send(*prompt);
    } else {
        serveCommands(agent, turn, send, print);
    }
    // The first signal interrupts the turn, and a second exits at once.
    for (bool interrupted = false; wake_signal != 0 && !finished; interrupted = true) {
        int signal_number = 0;
        if (sigwait(&signals, &signal_number) != 0 || finished) break;
        if (interrupted) std::_Exit(128 + signal_number);
        agent.interrupt();
    }
    if (turn.valid()) turn.wait();
    // A sub-agent's parent reads the ID from this last line of stderr.
    if (const std::optional<std::string> id = agent.conversationId(); id && microcodex::isSubAgent()) {
        std::cerr << "[conversation " << *id << "]\n";
    }
    return status;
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
    if (model == nullptr) return std::unexpected("Models API did not return metadata for '" + config.model + "'");
    config.compaction = microcodex::compactionConfigForModel(*model, config.compaction.retained_context_tokens,
                                                             config.compaction.maximum_summary_bytes);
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
        if (arguments.size() != 3) {
            std::cerr << "show requires one conversation ID\n";
            return 1;
        }
        return showSavedConversation(arguments[2]);
    }
    return std::nullopt;
}

// For a resumed conversation, restore its newest model (unless --model was
// given) and its working directory, and return the path of its file.
std::expected<std::optional<std::filesystem::path>, std::string> prepareResume(AgentRequest& request) {
    const std::optional<std::string>& resume_id = request.resume_id;
    if (!resume_id) return std::optional<std::filesystem::path>{};

    auto path = conversationPath(*resume_id);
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
    auto config = microcodex::makeCodingAgentConfig(std::move(request.model));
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
        std::cerr << "Warning: " << model_context.error() << ". Using built-in context limits.\n";
    }
    auto configured = applyConversationEnvironment(config);
    if (!configured) return std::unexpected(configured.error());
    return config;
}

int runAgent(const std::span<char* const> arguments, const std::string_view executable) {
    auto request = parseAgentRequest(arguments);
    if (!request) {
        std::cerr << request.error() << '\n';
        printUsage(executable);
        return 1;
    }

    auto resume_path = prepareResume(*request);
    if (!resume_path) {
        std::cerr << resume_path.error() << '\n';
        return 1;
    }
    auto credentials = microcodex::loadOAuthCredentials();
    if (!credentials) {
        std::cerr << "Could not load saved credentials: " << credentials.error() << '\n';
        return 1;
    }
    const std::optional<microcodex::OAuthCredentials>& saved_credentials = *credentials;
    if (!saved_credentials) {
        std::cerr << "Not logged in. Run '" << executable << " login' first.\n";
        return 1;
    }

    auto config = configureAgent(*request, std::move(*resume_path), *saved_credentials);
    if (!config) {
        std::cerr << config.error() << '\n';
        return 1;
    }
    if (request->serve || request->prompt) return runHeadless(std::move(*config), request->prompt);

    auto commands = microcodex::makeBuiltinSlashCommands();
    if (!commands) {
        std::cerr << commands.error() << '\n';
        return 1;
    }
    auto result = microcodex::runInteractive(std::move(*config), *commands);
    if (!result) {
        std::cerr << result.error() << '\n';
        return 1;
    }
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
