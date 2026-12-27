// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/codex_api.h"

#include <sys/types.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/conversations/workspace_snapshot.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/oauth_sign_in.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/bash.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/registration.h"  // IWYU pragma: keep (defines ToolConnection)
#include "libmicrocodex/turns/context_compaction.h"
#include "libmicrocodex/turns/progress_events.h"
#include "libmicrocodex/turns/tool_batches.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Accepted effort values mirror the official Codex client's ReasoningEffort
// set (openai/codex codex-rs/protocol/src/openai_models.rs).
constexpr auto reasoning_effort_values = std::to_array<std::string_view>({
    "none",
    "minimal",
    "low",
    "medium",
    "high",
    "xhigh",
    "max",
    "ultra",
    "persistent",
});

// Wire value for the reasoning effort. The configuration keeps the value the
// user chose, so it can be shown back to them, and only the request carries
// the mapped one. The Responses API calls "persistent" "disabled". "ultra" is
// not a sampling effort of its own: Codex uses it to also run sub-agents, and
// sends the model's highest single-agent effort. MicroCodex has no sub-agents,
// so "ultra" is an alias for "max", which every GPT-6 model supports.
std::string_view wireReasoningEffort(const std::string_view effort) {
    if (effort == "persistent") return "disabled";
    if (effort == "ultra") return "max";
    return effort;
}
constexpr std::string_view turn_usage_limit_error = "The Codex response was incomplete: max_output_tokens";

std::string makeUuid() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (unsigned char& byte : bytes) {
        byte = static_cast<unsigned char>(random());
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);

    std::string uuid;
    uuid.reserve(36);
    std::size_t index = 0;
    for (const unsigned char byte : bytes) {
        if (index == 4 || index == 6 || index == 8 || index == 10) {
            uuid += '-';
        }
        uuid += hex_digits[byte >> 4];
        uuid += hex_digits[byte & 0x0f];
        ++index;
    }
    return uuid;
}

bool containsNewline(const std::string_view value) { return value.find_first_of("\r\n") != std::string_view::npos; }

std::string currentTimestamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
#ifdef _WIN32
    const bool converted = gmtime_s(&utc, &now) == 0;
#else
    const bool converted = gmtime_r(&now, &utc) != nullptr;
#endif
    std::array<char, 32> timestamp{};
    if (!converted || std::strftime(timestamp.data(), timestamp.size(), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
        return {};
    }
    return timestamp.data();
}

bool isContextLimitError(const std::string_view error) {
    return error.contains("context window") || error.contains("context_length") || error.contains("maximum context");
}

// Remote/transport failures (HTTP 5xx, connection and transfer errors) and
// rate and usage limits are resumable like interruptions: the turn keeps whatever
// partial output arrived before the failure, gains a <turn_aborted>
// marker, and the user can continue from there. Other 4xx responses and
// terminal stream verdicts stay transactional.
bool isResumableError(const std::string_view error) {
    return error == turn_usage_limit_error || error.starts_with("HTTP request failed: ") ||
           error.starts_with("Codex API returned HTTP 5") || error.starts_with("Codex API returned HTTP 429");
}

// A turn or manual compaction installs one stop source for its lifetime.
// This guard clears it on every return path, including exceptions.
class RunningTurnGuard {
public:
    RunningTurnGuard(std::mutex& mutex, bool& running, std::optional<std::stop_source>& stop_source)
        : mutex_(mutex), running_(running), stop_source_(stop_source) {}

    RunningTurnGuard(const RunningTurnGuard&) = delete;
    RunningTurnGuard& operator=(const RunningTurnGuard&) = delete;
    RunningTurnGuard(RunningTurnGuard&&) = delete;
    RunningTurnGuard& operator=(RunningTurnGuard&&) = delete;

    ~RunningTurnGuard() {
        const std::lock_guard lock(mutex_);
        stop_source_.reset();
        running_ = false;
    }

private:
    std::mutex& mutex_;
    bool& running_;
    std::optional<std::stop_source>& stop_source_;
};

// Rejects request settings that would produce an invalid request.
std::expected<void, std::string> validateRequestConfig(const CodexApiConfig& config) {
    using Check = std::pair<bool, const char*>;
    for (const auto& [failed, error] : {
             Check(config.access_token.empty(), "Codex access token cannot be empty"),
             Check(config.model.empty(), "Codex model cannot be empty"),
             Check(config.endpoint.empty(), "Codex endpoint cannot be empty"),
             Check(config.reasoning_effort.empty(), "Reasoning effort cannot be empty"),
             Check(config.idle_timeout_seconds <= 0, "Idle timeout must be greater than zero"),
             Check(config.maximum_parallel_tool_calls == 0, "Maximum parallel tool calls must be greater than zero"),
             Check(containsNewline(config.access_token) || containsNewline(config.account_id),
                   "Credentials cannot contain a newline"),
         }) {
        if (failed) return std::unexpected(error);
    }
    return {};
}

std::expected<void, std::string> validateRequestTools(const std::span<const std::shared_ptr<const ToolBase>> tools) {
    std::set<std::string_view> tool_names;
    for (const auto& tool : tools) {
        if (tool == nullptr) {
            return std::unexpected("Tools cannot contain null entries");
        }
        if (tool->name().empty()) {
            return std::unexpected("Tool names cannot be empty");
        }
        if (!tool_names.emplace(tool->name()).second) {
            return std::unexpected(concat({"Duplicate tool name '", tool->name(), "'"}));
        }
    }
    return {};
}

// Appends leading_item, the input items, then final_item as JSON array
// elements. Empty leading and final items are skipped.
void appendInputItems(std::string& body, const std::string_view leading_item, const std::span<const std::string> items,
                      const std::string_view final_item) {
    const std::size_t start = body.size();
    const auto append = [&body, start](const std::string_view item) {
        if (body.size() != start) body += ',';
        body += item;
    };
    if (!leading_item.empty()) append(leading_item);
    for (const std::string& item : items) append(item);
    if (!final_item.empty()) append(final_item);
}

// The text of the AGENTS.md files, wrapped the way the model expects user
// instructions.
std::string userInstructionsItem(const std::string_view text) {
    if (text.empty()) return {};
    return userMessageItem(concat({"# AGENTS.md instructions\n\n<INSTRUCTIONS>\n", text, "\n</INSTRUCTIONS>"}));
}

void appendToolDefinitions(std::string& body, const std::span<const std::shared_ptr<const ToolBase>> tools) {
    bool first = true;
    for (const auto& tool : tools) {
        if (!first) {
            body += ',';
        }
        body += tool->toJsonString();
        first = false;
    }
}

}  // namespace

std::span<const std::string_view> reasoningEffortValues() noexcept { return reasoning_effort_values; }

std::string reasoningEffortList() {
    std::string list;
    for (const std::string_view value : reasoning_effort_values) {
        if (!list.empty()) list += ", ";
        list += value;
    }
    return list;
}

bool selectModel(CodexApiConfig& config, const std::string_view model) {
    const ModelContextLimits* limits = findModelContextLimits(config.models, model);
    if (limits == nullptr) return false;
    applyContextWindow(config.compaction, *limits, config.context_window_tokens);
    if (config.compact_at_tokens_override) config.compaction.compact_at_tokens = *config.compact_at_tokens_override;
    config.model = model;
    return true;
}

std::expected<void, std::string> loadModelCatalog(CodexApiConfig& config) {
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
    if (findModelContextLimits(config.models, config.model) == nullptr)
        return std::unexpected(concat({"Models API did not return metadata for '", config.model, "'"}));
    return {};
}

std::expected<void, std::string> validateReasoningEffort(const std::string_view effort, const std::string_view source) {
    if (std::ranges::find(reasoning_effort_values, effort) != reasoning_effort_values.end()) return {};
    const bool missing = effort.empty();
    return std::unexpected(concat({source, missing ? " requires an effort value" : ": unsupported reasoning effort '",
                                   effort, missing ? "" : "'", " (expected one of: ", reasoningEffortList(), ")"}));
}

CodexApi::CodexApi(CodexApiConfig config)
    : config_(std::move(config)),
      user_instructions_item_(userInstructionsItem(config_.user_instructions)),
      hooks_(config_.command_hooks),
      installation_id_(makeUuid()),
      session_id_(makeUuid()) {
    if (config_.tool_connection) config_.tool_connection->agent = this;
}

CodexApi::CodexApi(CodexApiConfig config, CodexEventEmitter& events) : CodexApi(std::move(config)) {
    events_ = &events;
}

CodexApi::~CodexApi() {
    if (!config_.tool_connection) return;
    config_.tool_connection->agent = nullptr;
    config_.tool_connection->background.close();
}

namespace {

// A new conversation file in the working directory: empty, or with every
// record of `source` when it is a fork.
std::expected<ConversationFile, std::string> newConversationFile(std::string id, const CodexApiConfig& config,
                                                                 const ConversationFile* source) {
    TRY(directory, conversationDirectory());
    std::error_code error;
    const std::filesystem::path working_directory = std::filesystem::current_path(error);
    if (error) {
        return std::unexpected("Could not determine the working directory: " + error.message());
    }
    const ConversationMetadata metadata{
        .version = 1,
        .id = std::move(id),
        .created_at = currentTimestamp(),
        .working_directory = working_directory.string(),
        .model = config.model,
        .sub_agent = config.sub_agent,
    };
    return source != nullptr ? ConversationFile::fork(directory, metadata, *source)
                             : ConversationFile::create(directory, metadata);
}

}  // namespace

std::expected<void, std::string> CodexApi::initializeConversation() {
    const std::lock_guard lock(turn_mutex_);
    if (conversation_initialized_) return {};
    TRY_VOID(requireIdle("initialize a conversation"));
    if (!config_.persist_conversation) {
        conversation_initialized_ = true;
        return {};
    }

    if (config_.resume_conversation) return openConversation(*config_.resume_conversation, true);

    TRY(file, newConversationFile(session_id_, config_, nullptr));
    conversation_file_.emplace(std::move(file));
    conversation_initialized_ = true;
    return {};
}

namespace {

// Saved turn `turn`: the user message that starts it and the workspace
// snapshot taken before it.
struct RewindTarget {
    std::string message;
    std::string snapshot;
};

std::expected<RewindTarget, std::string> rewindTarget(const ConversationFile& file, const std::uint64_t turn) {
    if (turn == 0 || turn > file.turnCount()) {
        return std::unexpected("There is no saved turn " + std::to_string(turn));
    }
    TRY(turns, file.readTurnsBefore(static_cast<std::size_t>(turn), 1));
    TRY(message, responseMessage(turns.back().items.front()));
    if (!message || message->role != "user") return std::unexpected("Saved turn does not start with a user message");
    return RewindTarget{.message = std::move(message->text), .snapshot = std::move(turns.back().snapshot)};
}

std::expected<void, std::string> restoreTurnFiles(const RewindTarget& target, const std::uint64_t turn) {
    if (target.snapshot.empty()) {
        return std::unexpected(
            concat({"Turn ", std::to_string(turn), " has no workspace snapshot, so its files cannot be restored"}));
    }
    auto restored = restoreWorkspaceSnapshot(target.snapshot);
    if (!restored) return std::unexpected("Could not restore files: " + restored.error());
    return {};
}

}  // namespace

void CodexApi::installResumed(ResumedConversation resumed, ConversationFile file) {
    background_.reset();
    session_id_ = std::move(resumed.metadata.id);
    context_ = {
        .items = std::move(resumed.input_items),
        .completed_turns = std::move(resumed.completed_turns),
        .head = resumed.head,
        .skipped_items = resumed.skipped_items,
        .compaction_generation = resumed.compaction_generation,
        .turn_number = resumed.next_turn_number - 1,
    };
    conversation_file_.emplace(std::move(file));
}

std::expected<void, std::string> CodexApi::openConversation(const std::filesystem::path& path, const bool keep_model) {
    TRY(file, ConversationFile::open(path));
    TRY(resumed, file.resume());
    const ConversationMetadata& metadata = resumed.metadata;
    std::error_code error;
    if (!keep_model && std::filesystem::current_path(error) != metadata.working_directory) {
        return std::unexpected(concat({"Conversation '", metadata.id, "' belongs to ", metadata.working_directory,
                                       ". Quit and run: microcodex resume ", metadata.id}));
    }
    // Resuming with another model, through --model or because the catalog no
    // longer has the saved one, is a model change too.
    if (metadata.model != config_.model && (keep_model || !useModel(metadata.model))) {
        TRY_VOID(file.appendModel(config_.model));
    }
    installResumed(std::move(resumed), std::move(file));
    hooks_.reset();
    session_source_ = "resume";
    conversation_initialized_ = true;
    return {};
}

std::expected<void, std::string> CodexApi::resumeConversation(const std::string_view id) {
    TRY(path, conversationPath(id));
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("resume"));
    return openConversation(path, false);
}

std::expected<std::stop_token, std::string> CodexApi::beginOperation() {
    TRY_VOID(initializeConversation());

    const std::lock_guard lock(turn_mutex_);
    if (shutdown_requested_) return std::unexpected("CodexApi has been shut down");
    if (turn_running_) return std::unexpected("A Codex turn is already running");
    active_turn_stop_.emplace();
    turn_running_ = true;
    steerable_ = true;
    interrupted_ = false;
    return active_turn_stop_->get_token();
}

std::expected<std::string, std::string> CodexApi::rewindConversation(const std::uint64_t turn, const bool restore_files,
                                                                     const bool fork) {
    const std::lock_guard lock(turn_mutex_);
    const std::string_view action = fork ? "fork" : "rewind";
    TRY_VOID(requireIdle(action));
    if (!conversation_file_) return std::unexpected(concat({"There is no saved conversation to ", action}));
    TRY(target, rewindTarget(*conversation_file_, turn));
    if (restore_files) TRY_VOID(restoreTurnFiles(target, turn));

    std::optional<ConversationFile> forked;
    if (fork) {
        TRY(copy, newConversationFile(makeUuid(), config_, &*conversation_file_));
        forked.emplace(std::move(copy));
    }

    // Append the marker, then rebuild the context exactly as a resume would,
    // which also restores turns that were compacted.
    ConversationFile& file = forked ? *forked : *conversation_file_;
    TRY_VOID(file.appendRewind(turn - 1));
    TRY(resumed, file.resume());
    installResumed(std::move(resumed), std::move(file));
    if (fork) {
        hooks_.reset();
        session_source_ = "fork";
    }
    return std::move(target.message);
}

std::expected<void, std::string> CodexApi::compactConversation() {
    TRY(stop, beginOperation());
    const RunningTurnGuard running_turn(turn_mutex_, turn_running_, active_turn_stop_);
    std::size_t end = context_.items.size();
    auto result = compactContext(stop, end, end, Compaction::Manual);
    if (!result && stop.stop_requested()) return std::unexpected("Context compaction interrupted");
    return result;
}

std::expected<CodexApiResponse, std::string> CodexApi::sendUserMessage(const std::string_view message) {
    if (message.empty()) return std::unexpected("User message cannot be empty");
    const auto begun = beginOperation();
    if (!begun) {
        emitEvent(CodexEventType::Error, {}, begun.error());
        return std::unexpected(begun.error());
    }
    const std::stop_token& stop = *begun;
    const RunningTurnGuard running_turn(turn_mutex_, turn_running_, active_turn_stop_);
    const std::string turn_id = makeUuid();
    turn_record_ = {};

    if (hooks_.configured()) {
        auto error = hooks_.checkSubmission(hookTurn(turn_id, stop), session_source_, message);
        if (!error.empty()) return std::unexpected(std::move(error));
    }
    session_source_ = {};

    // A turn is a transaction: when it fails, the context goes back to the
    // last terminal turn, even after successful intermediate tool rounds.
    std::size_t turn_start = context_.items.size();
    compacted_turn_items_.clear();
    context_before_turn_.reset();
    context_.turn_state.clear();
    ++context_.turn_number;
    context_.items.push_back(userMessageItem(message));
    const auto roll_back = [&](std::string error) {
        restoreContext(turn_start);
        if (conversation_file_) conversation_file_->dropRunningTurn();
        emitEvent(CodexEventType::Error, turn_id, error);
        return std::unexpected(std::move(error));
    };

    emitEvent(CodexEventType::TurnStarted, turn_id, {});
    // The files as they are before the turn, so /rewind and /fork can bring
    // them back. A failed snapshot only leaves the turn without one.
    const std::string& snapshot = turn_record_.snapshot;
    if (config_.workspace_snapshots && conversation_file_) {
        turn_record_.snapshot = captureWorkspaceSnapshot(concat({session_id_, "/", turn_id}), stop);
    }

    // Before its first request, only what came before the turn is compacted.
    auto compacted = compactContext(stop, turn_start, turn_start, Compaction::Check);
    if (!compacted) return roll_back(std::move(compacted.error()));

    auto response = requestWithToolExecution(stop, turn_id, turn_start, snapshot);
    if (!response) {
        if (!stop.stop_requested() && !isResumableError(response.error())) {
            return roll_back(std::move(response.error()));
        }
        // Keep every complete response item and partial assistant text.
        // The marker makes the termination explicit to a later
        // "continue" while preserving one durable turn boundary.
        context_.items.push_back(turnAbortedItem(response.error()));
    }
    if (conversation_file_) {
        auto turn_items = std::span<const std::string>(context_.items).subspan(turn_start);
        if (!compacted_turn_items_.empty()) {
            compacted_turn_items_.insert(compacted_turn_items_.end(), turn_items.begin(), turn_items.end());
            turn_items = compacted_turn_items_;
        }
        auto saved = conversation_file_->appendTurn(context_.turn_number, turn_id, turn_items, snapshot);
        if (!saved) return roll_back(std::move(saved.error()));
    }
    context_.completed_turns.push_back({.number = context_.turn_number, .end = context_.items.size()});
    if (response) {
        if (config_.interactive) compactInBackground();
        emitEvent(CodexEventType::TurnCompleted, turn_id, response->text);
    } else {
        emitEvent(CodexEventType::TurnInterrupted, turn_id, response.error());
    }
    return response;
}

void CodexApi::interrupt() noexcept {
    const std::lock_guard lock(turn_mutex_);
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
        interrupted_ = true;
    }
}

bool CodexApi::steer(const std::string_view message) {
    const std::lock_guard lock(turn_mutex_);
    if (!steerable_) return false;
    if (!steer_.empty()) steer_ += "\n\n";
    steer_ += message;
    return true;
}

std::string CodexApi::takeSteer(const std::string_view turn_id, const bool ended_commands) {
    std::string message;
    {
        const std::lock_guard lock(turn_mutex_);
        if (!shutdown_requested_) message.swap(steer_);
        if (message.empty() && ended_commands && !interrupted_ && config_.tool_connection) {
            message = config_.tool_connection->background.takeEnded();
        }
        steerable_ = turn_running_ || !message.empty();
    }
    if (!message.empty() && events_ != nullptr) events_->emit(userMessageEvent(turn_id, message));
    return message;
}

void CodexApi::readSteer(const HookTurn& turn) {
    const std::string message = takeSteer(turn.turn, true);
    if (message.empty()) return;
    const std::string reason = hooks_.run(turn, {.name = HookKind::UserPromptSubmit, .text = message});
    if (reason.empty()) {
        context_.items.push_back(userMessageItem(message));
    } else {
        emitEvent(CodexEventType::HookMessage, turn.turn, reason);
    }
}

std::expected<void, std::string> CodexApi::resetConversation() {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("reset the conversation"));
    if (shutdown_requested_) return std::unexpected("CodexApi has been shut down");

    hooks_.reset();
    session_source_ = "clear";
    background_.reset();
    context_ = {};
    conversation_file_.reset();
    conversation_initialized_ = false;
    config_.resume_conversation.reset();
    session_id_ = makeUuid();
    return {};
}

void CodexApi::shutdown() noexcept {
    const std::lock_guard lock(turn_mutex_);
    shutdown_requested_ = true;
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
    }
}

std::vector<BackgroundCommand> CodexApi::backgroundCommands() const {
    if (!config_.tool_connection) return {};
    return config_.tool_connection->background.running();
}

bool CodexApi::stopBackgroundCommand(const pid_t pid) const {
    return config_.tool_connection && config_.tool_connection->background.stop(pid);
}

CodexApi::ContextUsage CodexApi::contextUsage() {
    const std::lock_guard lock(turn_mutex_);
    if (!turn_running_) context_tokens_ = contextTokens();
    const std::size_t tokens = context_tokens_;
    const std::size_t limit = config_.compaction.context_limit_tokens;
    const ModelContextLimits* model = findModelContextLimits(config_.models, config_.model);
    return {.tokens = tokens,
            .limit = limit,
            .window = model ? model->window(config_.context_window_tokens) : 0,
            .percent = tokens * 100 / std::max<std::size_t>(limit, 1)};
}

std::expected<CodexApiStatus, std::string> CodexApi::status() const {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("read the agent status"));
    const std::size_t tokens = contextTokens();
    std::vector<std::string> models;
    models.reserve(config_.models.size());
    for (const ModelContextLimits& model : config_.models) models.push_back(model.name);
    CodexApiStatus status{
        .model = config_.model,
        .reasoning_effort = config_.reasoning_effort,
        .saved_turns = conversation_file_ ? conversation_file_->turnCount() : 0,
        .context_tokens = tokens,
        .context_limit_tokens = config_.compaction.context_limit_tokens,
        .compact_at_tokens = config_.compaction.compact_at_tokens,
        .compaction_pending = config_.compaction.needed(tokens),
        .models = std::move(models),
    };
    if (const ModelContextLimits* limits = findModelContextLimits(config_.models, config_.model); limits != nullptr) {
        status.context_window_tokens = limits->window(config_.context_window_tokens);
        status.default_context_window_tokens = limits->context_window_tokens;
        status.maximum_context_window_tokens = limits->maximum_context_window_tokens;
    }
    return status;
}

std::expected<void, std::string> CodexApi::setReasoningEffort(std::string effort) {
    TRY_VOID(validateReasoningEffort(effort, "Reasoning effort"));
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("change the reasoning effort"));
    config_.reasoning_effort = std::move(effort);
    return {};
}

std::expected<void, std::string> CodexApi::setModel(const std::string_view model) {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("change the model"));
    if (config_.models.empty()) {
        return std::unexpected("Cannot change the model without the models catalog");
    }
    if (findModelContextLimits(config_.models, model) == nullptr) {
        return std::unexpected(concat({"Model '", model, "' is not in the models catalog"}));
    }
    // Save first, so a failed write leaves the model unchanged. Before the
    // first turn there is no file yet, and it is created with the new model.
    if (conversation_file_ && model != config_.model) TRY_VOID(conversation_file_->appendModel(model));
    useModel(model);
    return {};
}

std::expected<void, std::string> CodexApi::setContextWindow(const std::size_t tokens) {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("change the context window"));
    config_.context_window_tokens = tokens;
    useModel(config_.model);
    return {};
}

bool CodexApi::useModel(const std::string_view model) {
    if (!selectModel(config_, model)) return false;
    background_.reset();
    server_compaction_ = true;
    return true;
}

bool CodexApi::turnInProgress() const noexcept {
    const std::lock_guard lock(turn_mutex_);
    return turn_running_;
}

std::optional<std::string> CodexApi::conversationId() const {
    const std::lock_guard lock(turn_mutex_);
    if (!conversation_file_) return std::nullopt;
    return session_id_;
}

std::string CodexApi::model() const {
    const std::lock_guard lock(turn_mutex_);
    return config_.model;
}

std::string CodexApi::reasoningEffort() const {
    const std::lock_guard lock(turn_mutex_);
    return config_.reasoning_effort;
}

std::size_t CodexApi::requestedContextWindow() const {
    const std::lock_guard lock(turn_mutex_);
    return config_.context_window_tokens;
}

std::expected<std::vector<SavedTurn>, std::string> CodexApi::readHistoryBefore(const std::size_t cursor,
                                                                               const std::size_t maximum_bytes) const {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("read saved history"));
    if (!conversation_file_) return std::vector<SavedTurn>{};
    return conversation_file_->readTurnsBefore(cursor, maximum_bytes);
}

std::size_t CodexApi::savedTurnCount() const {
    const std::lock_guard lock(turn_mutex_);
    return conversation_file_ ? conversation_file_->turnCount() : 0;
}

std::expected<void, std::string> CodexApi::requireIdle(const std::string_view action) const {
    if (!turn_running_) return {};
    return std::unexpected(concat({"Cannot ", action, " while a turn is running"}));
}

std::size_t CodexApi::contextTokens() const {
    // The reported count is one request old, and only the estimate sees what
    // was added since.
    return std::max(context_.reported_input_tokens,
                    estimateContextTokens(context_.items) + estimateContextTokens({&user_instructions_item_, 1}));
}

std::expected<std::string, std::string> CodexApi::buildRequestBody(const std::span<const std::string> items,
                                                                   const std::string_view final_item) const {
    TRY_VOID(validateRequestConfig(config_));
    if (items.empty()) return std::unexpected("Conversation has no input");
    TRY_VOID(validateRequestTools(config_.tools));

    std::string body;
    json::append(body, R"({"model":$,"instructions":$,"input":[)", config_.model, config_.instructions);
    appendInputItems(body, user_instructions_item_, items, final_item);
    body += R"(],"tools":[)";
    appendToolDefinitions(body, config_.tools);
    const bool may_call_tools = final_item.empty() || final_item == compaction_trigger_item;
    body += may_call_tools ? R"(],"tool_choice":"auto")" : R"(],"tool_choice":"none")";
    json::append(body,
                 R"(,"parallel_tool_calls":true,"reasoning":{"effort":$},"store":false,"stream":true,)"
                 R"("include":["reasoning.encrypted_content"],"prompt_cache_key":$,)"
                 R"("client_metadata":{"x-codex-installation-id":$,"session_id":$,"thread_id":$,)"
                 R"("x-codex-window-id":$}})",
                 wireReasoningEffort(config_.reasoning_effort), session_id_, installation_id_, session_id_, session_id_,
                 concat({session_id_, ":", std::to_string(context_.compaction_generation)}));
    return body;
}

HookTurn CodexApi::hookTurn(const std::string_view id, const std::stop_token& token) const {
    return {
        .session = session_id_,
        .turn = id,
        .model = config_.model,
        .transcript = conversation_file_ ? std::string_view(conversation_file_->path().native()) : std::string_view{},
        .events = events_,
        .token = token};
}

std::expected<std::string, std::string> CodexApi::reviewHooks(const std::string_view arguments) {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("Cannot review hooks during a turn");
    if (!config_.command_hooks) return std::unexpected("Command hooks are off");
    return hooks_.review(arguments);
}

// Keep interaction with the conversation vector and stop state here, with
// the other API operations that own them.
void HookTurn::addItem(std::vector<std::string>& items, std::string&& item) { items.push_back(std::move(item)); }

void HookTurn::cancel(std::stop_source& source) { source.request_stop(); }

namespace {

std::expected<void, std::string> executeBatch(const CodexApiConfig& config, Hooks& hooks, const HookTurn& turn,
                                              const std::span<CodexToolCall> calls, std::vector<std::string>& items) {
    const detail::ToolBatch batch{.tools = config.tools,
                                  .maximum_parallel_calls = config.maximum_parallel_tool_calls,
                                  .maximum_output_bytes = config.maximum_tool_output_bytes,
                                  .timeout = std::chrono::seconds(config.tool_execution_timeout_seconds)};
    TRY(results, batch.run(calls, hooks, turn));

    // Append the complete batch before observing cancellation. Function
    // calls must stay paired with outputs, including explicit
    // interruption outputs, so a later turn can safely continue.
    for (const CodexToolOutput& result : results) items.push_back(toolOutputItem(result));
    return {};
}

// A blocked Stop, an unfinished response and a batch of tool calls all need
// another model request. Their number is not limited.
struct TurnRounds {
    bool started = false;
    bool stop_active = false;

    std::expected<bool, std::string> advance(const CodexApiConfig& config, Hooks& hooks, const HookTurn& turn,
                                             CodexApiResponse& response, std::vector<std::string>& items) {
        if (response.tool_calls.empty() && !response.unfinished) {
            if (!hooks.continueAfterStop(turn, response.text, stop_active, items)) return false;
            stop_active = true;
        }
        started = true;
        if (!response.tool_calls.empty()) TRY_VOID(executeBatch(config, hooks, turn, response.tool_calls, items));
        return true;
    }
};

}  // namespace

std::expected<CodexApiResponse, std::string> CodexApi::requestWithToolExecution(const std::stop_token stop_token,
                                                                                const std::string_view turn_id,
                                                                                std::size_t& turn_start,
                                                                                const std::string_view snapshot) {
    CodexApiResponse complete_response;
    TurnRounds rounds;
    bool retried_context_limit = false;
    const auto turn = hookTurn(turn_id, stop_token);

    while (true) {
        if (stop_token.stop_requested()) {
            return std::unexpected(std::string(interrupted_message));
        }

        if (hooks_.configured()) hooks_.appendContext(turn, context_.items);
        // Every call in the turn has its output here, so a crash from now on
        // leaves a turn that can be continued.
        if (conversation_file_) {
            const auto turn_items = std::span<const std::string>(context_.items).subspan(turn_start);
            conversation_file_->keepRunningTurn(context_.turn_number, turn_id, compacted_turn_items_, turn_items,
                                                snapshot);
        }
        auto response = request(stop_token, turn_id);
        if (!response && !retried_context_limit && isContextLimitError(response.error())) {
            const std::size_t cut = rounds.started ? context_.items.size() : turn_start;
            TRY_VOID(compactContext(stop_token, turn_start, cut, Compaction::Overflow));
            retried_context_limit = true;
            continue;
        }
        if (!response) return std::unexpected(response.error());

        complete_response.text += response->text;
        complete_response.input_tokens = response->input_tokens;
        complete_response.tool_calls.insert(complete_response.tool_calls.end(), response->tool_calls.begin(),
                                            response->tool_calls.end());
        // A final answer wins a concurrent interrupt unless a Stop hook still has work to do.
        if (response->tool_calls.empty() && !response->unfinished && !hooks_.configured()) return complete_response;
        TRY(more, rounds.advance(config_, hooks_, turn, *response, context_.items));
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        if (!more) return complete_response;
        // After the batch, so every call stays next to its output.
        readSteer(turn);
        TRY_VOID(compactContext(stop_token, turn_start, context_.items.size(), Compaction::Check));
        compactInBackground();
    }
}

std::expected<CodexApiResponse, std::string> CodexApi::request(const std::stop_token stop_token,
                                                               const std::string_view turn_id) {
    TRY(request_body, buildRequestBody(context_.items));

    ModelResponse received;
    auto completed = performRequest(request_body, stop_token, turn_id, true, received);
    // User cancellation, API response limits, and remote/transport
    // failures leave useful model output that the next turn must
    // see in order to continue.
    if (!completed && !stop_token.stop_requested() && !isResumableError(completed.error())) {
        return std::unexpected(std::move(completed.error()));
    }
    // The server names itself once per turn.
    if (context_.turn_state.empty()) context_.turn_state = std::move(received.turn_state);
    context_.reported_input_tokens = received.response.input_tokens;
    bool has_assistant_message = false;
    for (std::string& item : received.output_items) {
        has_assistant_message = has_assistant_message || responseItemType(item) == "message";
        context_.items.push_back(std::move(item));
    }
    if (completed) return std::move(received.response);
    if (!received.response.text.empty() && !has_assistant_message) {
        context_.items.push_back(assistantMessageItem(received.response.text));
    }
    return std::unexpected(std::move(completed.error()));
}

namespace {

// The server's compacted form of a request's input, or nothing.
std::string compactedItem(std::vector<std::string>& output_items) {
    for (std::string& item : output_items) {
        if (responseItemType(item) == "compaction") return std::move(item);
    }
    return {};
}

}  // namespace

std::expected<std::string, std::string> CodexApi::requestCompaction(const std::span<const std::string> items,
                                                                    const std::stop_token stop_token) {
    for (bool on_server = server_compaction_;; on_server = false) {
        TRY(body, buildRequestBody(items, on_server ? std::string(compaction_trigger_item) : summaryRequestItem()));
        ModelResponse received;
        const auto completed = performRequest(body, stop_token, {}, false, received);
        if (completed) {
            const std::string& summary = received.response.text;
            if (!on_server && !summary.empty()) return summaryItem(summary);
            std::string item = compactedItem(received.output_items);
            if (!item.empty()) return item;
        }
        const std::string error = completed ? "Compaction returned no result" : completed.error();
        // A summary of the same input would meet these errors again.
        if (!on_server || stop_token.stop_requested() || isContextLimitError(error) ||
            error.starts_with("HTTP request failed: ") || error.starts_with("Codex API returned HTTP 429")) {
            return std::unexpected(error);
        }
        server_compaction_ = !completed && !error.starts_with("Codex API returned HTTP 4");
        emitEvent(CodexEventType::Notice, {}, concat({"Compacting with a text summary instead: ", error}));
    }
}

std::expected<void, std::string> CodexApi::compactContext(const std::stop_token stop_token, std::size_t& turn_start,
                                                          std::size_t cut, const Compaction reason) {
    context_tokens_ = contextTokens();
    const auto due = [&] { return reason != Compaction::Check || config_.compaction.needed(context_tokens_); };
    if (background_ && (due() || background_->done)) {
        {
            // It is needed now, so an interrupt stops it too.
            const std::stop_callback interrupt(stop_token, [this] { background_->thread.request_stop(); });
            background_->thread.join();
        }
        const auto finished = std::move(background_);
        turn_record_.new_tokens += finished->received.response.new_tokens;
        std::string item = compactedItem(finished->received.output_items);
        if (!item.empty()) {
            const std::size_t suffix = context_.items.size() - cut;
            TRY_VOID(installCompaction(std::move(item), finished->cut, turn_start, stop_token));
            cut = context_.items.size() - suffix;
            context_tokens_ = contextTokens();
            if (reason == Compaction::Manual || cut <= context_.head) return {};
        }
    }
    if (!due()) return {};
    if (cut <= context_.head) {
        // Nothing is left to compact, so let the request go ahead. If it does
        // not fit, its error comes back here as an Overflow.
        if (reason == Compaction::Check) return {};
        return std::unexpected("Could not compact context: There are no completed turns to compact");
    }

    const auto items = std::span<const std::string>(context_.items).first(cut);
    std::expected<std::string, std::string> item;
    if (reason != Compaction::Overflow) item = requestCompaction(items, stop_token);
    if (reason == Compaction::Overflow || (!item && isContextLimitError(item.error()))) {
        // The input is known not to fit, so also allow for a low estimate.
        const std::size_t limit = std::min(config_.compaction.context_limit_tokens, context_tokens_ / 4 * 3);
        item = requestCompaction(withoutNewestOutputs(items, limit), stop_token);
    }
    if (!item) return std::unexpected(std::move(item.error()));
    return installCompaction(std::move(*item), cut, turn_start, stop_token);
}

std::expected<void, std::string> CodexApi::installCompaction(std::string item, const std::size_t cut,
                                                             std::size_t& turn_start,
                                                             const std::stop_token& stop_token) {
    const auto compacted = std::span(context_.items).first(cut);
    Context next{.items = retainedMessages(compacted, config_.compaction),
                 .skipped_items = context_.skipped_items + cut - context_.head,
                 .compaction_generation = context_.compaction_generation + 1,
                 .turn_state = context_.turn_state,
                 .turn_number = context_.turn_number};
    next.items.push_back(std::move(item));
    next.head = next.items.size();
    for (const TurnBoundary& turn : context_.completed_turns) {
        if (turn.end <= cut) {
            next.skipped_items = cut - turn.end;
        } else {
            next.completed_turns.push_back({.number = turn.number, .end = turn.end - cut + next.head});
        }
    }

    const bool in_running_turn = cut > turn_start;
    if (conversation_file_) {
        const std::uint64_t saved = conversation_file_->turnCount();
        CompactionCheckpoint checkpoint{
            .generation = next.compaction_generation,
            .through_turn = in_running_turn ? saved + 1 : saved,
            .keep_from_turn = next.completed_turns.empty() ? saved + 1 : next.completed_turns.front().number,
            .skip_items = next.skipped_items,
            .items = std::move(next.items),
        };
        TRY_VOID(conversation_file_->appendCheckpoint(checkpoint));
        next.items = std::move(checkpoint.items);
    }

    for (std::string& kept : std::span(context_.items).subspan(cut)) next.items.push_back(std::move(kept));
    if (in_running_turn) {
        for (std::string& moved : compacted.subspan(turn_start)) compacted_turn_items_.push_back(std::move(moved));
        if (!context_before_turn_) {
            context_.items.resize(turn_start);
            context_.reported_input_tokens = 0;
            context_before_turn_ = std::move(context_);
        }
    }
    turn_start = std::max(turn_start, cut) - cut + next.head;
    context_ = std::move(next);

    if (!hooks_.configured()) return {};
    auto reason = hooks_.run(hookTurn({}, stop_token), {.name = HookKind::SessionStart, .text = "compact"});
    if (!reason.empty()) return std::unexpected(std::move(reason));
    return {};
}

void CodexApi::restoreContext(const std::size_t turn_start) {
    // A background result still applies if it covers none of the turn.
    if (background_ && background_->cut > turn_start) background_.reset();
    if (context_before_turn_) {
        context_before_turn_->compaction_generation = context_.compaction_generation;
        context_ = std::move(*context_before_turn_);
    } else {
        context_.items.resize(turn_start);
    }
    context_.background_tried = background_ != nullptr;
    --context_.turn_number;
}

void CodexApi::emitEvent(const CodexEventType type, const std::string_view turn_id, const std::string_view text) const {
    if (events_ != nullptr) {
        events_->emit({.type = type, .turn_id = std::string(turn_id), .text = std::string(text)});
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
