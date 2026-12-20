// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "api.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <expected>
#include <filesystem>
#include <limits>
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

#include "concat.h"
#include "context-compaction.h"
#include "conversation.h"
#include "event-emitter.h"
#include "hooks.h"
#include "json.h"
#include "model-catalog.h"
#include "response-item.h"
#include "size-policy.h"
#include "tool-execution.h"
#include "tool.h"
#include "workspace-snapshot.h"

MICROCODEX_SIZE_BEGIN

namespace {

using microcodex::concat;

using microcodex::json::appendJsonString;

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
constexpr std::string_view tool_round_limit_error = "Codex exceeded the maximum number of tool rounds";
std::string turnAbortedItem(const std::string_view error) {
    return microcodex::userMessageItem(concat({"<turn_aborted>\n", error, "\n</turn_aborted>"}));
}

std::string makeUuid() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (unsigned char& byte : bytes) {
        byte = static_cast<unsigned char>(random());
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);

    constexpr std::string_view hex = "0123456789abcdef";
    std::string uuid;
    uuid.reserve(36);
    std::size_t index = 0;
    for (const unsigned char byte : bytes) {
        if (index == 4 || index == 6 || index == 8 || index == 10) {
            uuid += '-';
        }
        uuid += hex[byte >> 4];
        uuid += hex[byte & 0x0f];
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

bool isTurnUsageLimitError(const std::string_view error) { return error == turn_usage_limit_error; }

bool isToolRoundLimitError(const std::string_view error) { return error == tool_round_limit_error; }

// Remote/transport failures (HTTP 5xx, connection and transfer errors) are
// resumable like interruptions and usage limits: the turn keeps whatever
// partial output arrived before the failure, gains a <turn_aborted>
// marker, and the user can continue from there. 4xx responses and
// terminal stream verdicts stay transactional.
bool isTransportFailureError(const std::string_view error) { return error.starts_with("HTTP request failed: "); }

bool isRemoteFailureError(const std::string_view error) {
    return isTransportFailureError(error) || error.starts_with("Codex API returned HTTP 5");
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
std::expected<void, std::string> validateRequestConfig(const microcodex::CodexApiConfig& config) {
    if (config.access_token.empty()) {
        return std::unexpected("Codex access token cannot be empty");
    }
    if (config.model.empty()) {
        return std::unexpected("Codex model cannot be empty");
    }
    if (config.endpoint.empty()) {
        return std::unexpected("Codex endpoint cannot be empty");
    }
    if (config.reasoning_effort.empty()) {
        return std::unexpected("Reasoning effort cannot be empty");
    }
    if (config.idle_timeout_seconds <= 0) {
        return std::unexpected("Idle timeout must be greater than zero");
    }
    if (config.maximum_tool_rounds == 0) {
        return std::unexpected("Maximum tool rounds must be greater than zero");
    }
    if (config.maximum_parallel_tool_calls == 0) {
        return std::unexpected("Maximum parallel tool calls must be greater than zero");
    }
    if (containsNewline(config.access_token) || containsNewline(config.account_id)) {
        return std::unexpected("Credentials cannot contain a newline");
    }
    return {};
}

std::expected<void, std::string> validateRequestTools(
    const std::span<const std::shared_ptr<const microcodex::ToolBase>> tools) {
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

// The global AGENTS.md text, wrapped the way the model expects user
// instructions.
std::string userInstructionsItem(const std::string_view text) {
    if (text.empty()) return {};
    return microcodex::userMessageItem(
        concat({"# AGENTS.md instructions\n\n<INSTRUCTIONS>\n", text, "\n</INSTRUCTIONS>"}));
}

void appendToolDefinitions(std::string& body,
                           const std::span<const std::shared_ptr<const microcodex::ToolBase>> tools) {
    bool first = true;
    for (const auto& tool : tools) {
        if (!first) {
            body += ',';
        }
        body += tool->toJsonString();
        first = false;
    }
}

// Pairs each function call that will not run with an explicit
// non-execution result, so the saved turn remains valid input for a later
// continuation.
void appendUnexecutedToolOutputs(std::vector<std::string>& items,
                                 const std::span<const microcodex::CodexToolCall> calls) {
    for (const microcodex::CodexToolCall& call : calls) {
        items.push_back(microcodex::toolOutputItem({
            .call_id = call.call_id,
            .output = "Error: Tool call was not executed because Codex exceeded the maximum number of tool rounds",
        }));
    }
}

}  // namespace

namespace microcodex {

std::span<const std::string_view> reasoningEffortValues() noexcept { return reasoning_effort_values; }

std::expected<void, std::string> validateReasoningEffort(const std::string_view effort, const std::string_view source) {
    std::string list;
    for (const std::string_view value : reasoning_effort_values) {
        if (value == effort) return {};
        if (!list.empty()) list += ", ";
        list += value;
    }
    if (effort.empty()) {
        return std::unexpected(concat({source, " requires an effort value (expected one of: ", list, ")"}));
    }
    return std::unexpected(
        concat({source, ": unsupported reasoning effort '", effort, "' (expected one of: ", list, ")"}));
}

CodexApi::CodexApi(CodexApiConfig config)
    : config_(std::move(config)),
      user_instructions_item_(userInstructionsItem(config_.user_instructions)),
      compactor_(config_.compaction),
      installation_id_(makeUuid()),
      session_id_(makeUuid()) {}

CodexApi::CodexApi(CodexApiConfig config, CodexEventEmitter& events) : CodexApi(std::move(config)) {
    events_ = &events;
}

namespace {

// A new conversation file in the working directory: empty, or with every
// record of `source` when it is a fork.
std::expected<ConversationFile, std::string> newConversationFile(std::string id, std::string model,
                                                                 const ConversationFile* source) {
    auto directory = conversationDirectory();
    if (!directory) return std::unexpected(directory.error());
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
        .model = std::move(model),
    };
    return source != nullptr ? ConversationFile::fork(*directory, metadata, *source)
                             : ConversationFile::create(*directory, metadata);
}

}  // namespace

std::expected<void, std::string> CodexApi::initializeConversation() {
    const std::lock_guard lock(turn_mutex_);
    if (conversation_initialized_) return {};
    if (turn_running_) {
        return std::unexpected("Cannot initialize a conversation while a turn is running");
    }
    if (!config_.persist_conversation) {
        conversation_initialized_ = true;
        return {};
    }

    if (config_.resume_conversation) {
        auto file = ConversationFile::open(*config_.resume_conversation);
        if (!file) return std::unexpected(file.error());
        auto resumed = file->resume();
        if (!resumed) return std::unexpected(resumed.error());
        // Resuming with another model, through --model, is a model change too.
        if (resumed->metadata.model != config_.model) {
            auto saved = file->appendModel(config_.model);
            if (!saved) return std::unexpected(saved.error());
        }

        installResumed(std::move(*resumed), std::move(*file));
        session_source_ = "resume";
        conversation_initialized_ = true;
        return {};
    }

    auto file = newConversationFile(session_id_, config_.model, nullptr);
    if (!file) return std::unexpected(file.error());
    conversation_file_.emplace(std::move(*file));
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
    auto turns = file.readTurnsBefore(static_cast<std::size_t>(turn), 1);
    if (!turns) return std::unexpected(turns.error());
    auto message = responseMessage(turns->back().items.front());
    if (!message) return std::unexpected(message.error());
    std::optional<ResponseMessage>& value = *message;
    if (!value || value->role != "user") return std::unexpected("Saved turn does not start with a user message");
    return RewindTarget{.message = std::move(value->text), .snapshot = std::move(turns->back().snapshot)};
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
    session_id_ = std::move(resumed.metadata.id);
    input_items_ = std::move(resumed.input_items);
    completed_turns_ = std::move(resumed.completed_turns);
    has_summary_ = resumed.has_summary;
    compaction_generation_ = resumed.compaction_generation;
    turn_number_ = resumed.next_turn_number - 1;
    reported_input_tokens_ = 0;
    turn_state_.clear();
    conversation_file_.emplace(std::move(file));
}

std::expected<std::stop_token, std::string> CodexApi::beginOperation() {
    auto initialized = initializeConversation();
    if (!initialized) return std::unexpected(initialized.error());

    const std::lock_guard lock(turn_mutex_);
    if (shutdown_requested_) return std::unexpected("CodexApi has been shut down");
    if (turn_running_) return std::unexpected("A Codex turn is already running");
    active_turn_stop_.emplace();
    turn_running_ = true;
    return active_turn_stop_->get_token();
}

std::expected<std::string, std::string> CodexApi::rewindConversation(const std::uint64_t turn, const bool restore_files,
                                                                     const bool fork) {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected(fork ? "Cannot fork while a turn is running" : "Cannot rewind while a turn is running");
    }
    if (!conversation_file_) {
        return std::unexpected(fork ? "There is no saved conversation to fork"
                                    : "There is no saved conversation to rewind");
    }
    auto target = rewindTarget(*conversation_file_, turn);
    if (!target) return std::unexpected(target.error());
    if (restore_files) {
        auto restored = restoreTurnFiles(*target, turn);
        if (!restored) return std::unexpected(restored.error());
    }

    std::optional<ConversationFile> forked;
    if (fork) {
        auto file = newConversationFile(makeUuid(), config_.model, &*conversation_file_);
        if (!file) return std::unexpected(file.error());
        forked.emplace(std::move(*file));
    }

    // Append the marker, then rebuild the context exactly as a resume would,
    // which also restores turns that compaction had summarized.
    ConversationFile& file = forked ? *forked : *conversation_file_;
    auto rewound = file.appendRewind(turn - 1);
    if (!rewound) return std::unexpected(rewound.error());
    auto resumed = file.resume();
    if (!resumed) return std::unexpected(resumed.error());
    installResumed(std::move(*resumed), std::move(file));
    if (fork) {
        hooks_.reset();
        session_source_ = "fork";
    }
    return std::move(target->message);
}

std::expected<void, std::string> CodexApi::compactConversation() {
    auto stop = beginOperation();
    if (!stop) return std::unexpected(stop.error());
    const RunningTurnGuard running_turn(turn_mutex_, turn_running_, active_turn_stop_);
    std::size_t protected_start = input_items_.size();
    auto result = compactContext(*stop, protected_start, true);
    if (!result && stop->stop_requested()) return std::unexpected("Context compaction interrupted");
    return result;
}

HookTurn CodexApi::hookTurn(const std::string_view id, const std::stop_token token) const {
    return {.session = session_id_,
            .turn = id,
            .model = config_.model,
            .transcript = conversation_file_ ? conversation_file_->path().string() : std::string{},
            .events = events_,
            .token = token};
}

std::expected<std::string, std::string> CodexApi::reviewHooks(const std::string_view arguments) {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("Cannot review hooks during a turn");
    return hooks_.review(arguments);
}

namespace {

std::string checkSubmission(Hooks& hooks, const HookTurn& turn, std::string_view& source,
                            const std::string_view message) {
    // Defer SessionStart until the worker has a cancellation token. Never
    // invoke user commands or emit callbacks under the conversation lock.
    HookDecision decision;
    if (!source.empty()) {
        decision = hooks.run(turn, {.name = "SessionStart", .text = std::exchange(source, {})});
    }
    if (decision.block.empty()) decision = hooks.run(turn, {.name = "UserPromptSubmit", .text = message});
    return std::move(decision.block);
}

}  // namespace

std::expected<CodexApiResponse, std::string> CodexApi::sendUserMessage(const std::string_view message) {
    if (message.empty()) {
        return std::unexpected("User message cannot be empty");
    }
    auto stop = beginOperation();
    if (!stop) return std::unexpected(stop.error());
    const RunningTurnGuard running_turn(turn_mutex_, turn_running_, active_turn_stop_);

    const std::size_t previous_turn = turn_number_;
    const std::string previous_turn_state = turn_state_;
    const std::string turn_id = makeUuid();

    const auto turn = hookTurn(turn_id, *stop);
    auto reason = checkSubmission(hooks_, turn, session_source_, message);
    if (stop->stop_requested()) reason = interrupted_message;
    if (!reason.empty()) {
        emitEvent({.type = stop->stop_requested() ? CodexEventType::TurnInterrupted : CodexEventType::Error,
                   .turn_id = turn_id,
                   .text = reason,
                   .succeeded = false});
        return std::unexpected(std::move(reason));
    }

    std::size_t turn_start = input_items_.size();
    auto compacted = compactContext(*stop, turn_start, false);
    if (!compacted) {
        emitEvent({.type = CodexEventType::Error,
                   .turn_id = turn_id,
                   .call_id = {},
                   .tool_name = {},
                   .text = compacted.error(),
                   .edit = {},
                   .succeeded = false});
        return std::unexpected(compacted.error());
    }

    turn_state_.clear();
    ++turn_number_;
    input_items_.push_back(userMessageItem(message));
    emitEvent({.type = CodexEventType::TurnStarted,
               .turn_id = turn_id,
               .call_id = {},
               .tool_name = {},
               .text = {},
               .edit = {}});
    // The files as they are before the turn, so /rewind and /fork can bring
    // them back. A failed snapshot only leaves the turn without one.
    const std::string snapshot = config_.workspace_snapshots && conversation_file_
                                     ? captureWorkspaceSnapshot(concat({session_id_, "/", turn_id}), *stop)
                                     : std::string{};

    compacted = compactContext(*stop, turn_start, false);
    if (!compacted) {
        input_items_.resize(turn_start);
        turn_number_ = previous_turn;
        turn_state_ = previous_turn_state;
        emitEvent({.type = CodexEventType::Error,
                   .turn_id = turn_id,
                   .call_id = {},
                   .tool_name = {},
                   .text = compacted.error(),
                   .edit = {},
                   .succeeded = false});
        return std::unexpected(compacted.error());
    }

    auto response = requestWithToolExecution(*stop, turn_id, turn_start);
    if (!response) {
        const bool interrupted = stop->stop_requested();
        const bool usage_limited = isTurnUsageLimitError(response.error());
        const bool tool_round_limited = isToolRoundLimitError(response.error());
        const bool remote_failed = isRemoteFailureError(response.error());
        if (interrupted || usage_limited || tool_round_limited || remote_failed) {
            // Keep every complete response item and partial assistant text.
            // The marker makes the termination explicit to a later
            // "continue" while preserving one durable turn boundary.
            input_items_.push_back(turnAbortedItem(response.error()));
            if (conversation_file_) {
                const auto turn_items =
                    std::span<const std::string>(input_items_).subspan(turn_start, input_items_.size() - turn_start);
                auto saved = conversation_file_->appendTurn(turn_number_, turn_id, turn_items, snapshot);
                if (!saved) {
                    input_items_.resize(turn_start);
                    turn_number_ = previous_turn;
                    turn_state_ = previous_turn_state;
                    emitEvent({.type = CodexEventType::Error,
                               .turn_id = turn_id,
                               .call_id = {},
                               .tool_name = {},
                               .text = saved.error(),
                               .edit = {},
                               .succeeded = false});
                    return std::unexpected(saved.error());
                }
            }
            completed_turns_.push_back({
                .number = turn_number_,
                .end = input_items_.size(),
            });
            emitEvent({.type = CodexEventType::TurnInterrupted,
                       .turn_id = turn_id,
                       .call_id = {},
                       .tool_name = {},
                       .text = response.error(),
                       .edit = {}});
            return std::unexpected(response.error());
        }

        // Other failures remain transactional: restore the last terminal
        // turn even after successful intermediate tool rounds.
        input_items_.resize(turn_start);
        turn_number_ = previous_turn;
        turn_state_ = previous_turn_state;
        emitEvent({.type = CodexEventType::Error,
                   .turn_id = turn_id,
                   .call_id = {},
                   .tool_name = {},
                   .text = response.error(),
                   .edit = {},
                   .succeeded = false});
        return std::unexpected(response.error());
    }

    if (conversation_file_) {
        const auto turn_items =
            std::span<const std::string>(input_items_).subspan(turn_start, input_items_.size() - turn_start);
        auto saved = conversation_file_->appendTurn(turn_number_, turn_id, turn_items, snapshot);
        if (!saved) {
            input_items_.resize(turn_start);
            turn_number_ = previous_turn;
            turn_state_ = previous_turn_state;
            emitEvent({.type = CodexEventType::Error,
                       .turn_id = turn_id,
                       .call_id = {},
                       .tool_name = {},
                       .text = saved.error(),
                       .edit = {},
                       .succeeded = false});
            return std::unexpected(saved.error());
        }
    }
    completed_turns_.push_back({
        .number = turn_number_,
        .end = input_items_.size(),
    });

    emitEvent({.type = CodexEventType::TurnCompleted,
               .turn_id = turn_id,
               .call_id = {},
               .tool_name = {},
               .text = response->text,
               .edit = {}});
    return response;
}

void CodexApi::interrupt() noexcept {
    const std::lock_guard lock(turn_mutex_);
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
    }
}

std::expected<void, std::string> CodexApi::resetConversation() {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected("Cannot reset the conversation while a turn is running");
    }
    if (shutdown_requested_) {
        return std::unexpected("CodexApi has been shut down");
    }

    hooks_.reset();
    session_source_ = "clear";
    input_items_.clear();
    completed_turns_.clear();
    conversation_file_.reset();
    conversation_initialized_ = false;
    config_.resume_conversation.reset();
    has_summary_ = false;
    compaction_generation_ = 0;
    reported_input_tokens_ = 0;
    session_id_ = makeUuid();
    turn_state_.clear();
    turn_number_ = 0;
    return {};
}

void CodexApi::shutdown() noexcept {
    const std::lock_guard lock(turn_mutex_);
    shutdown_requested_ = true;
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
    }
}

std::expected<CodexApiStatus, std::string> CodexApi::status() const {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected("Cannot read the agent status while a turn is running");
    }
    const ContextUsage usage{
        .reported_input_tokens = reported_input_tokens_,
        .estimated_tokens = estimatedContextTokens(),
    };
    std::vector<std::string> models;
    models.reserve(config_.models.size());
    for (const ModelContextLimits& model : config_.models) models.push_back(model.name);
    return CodexApiStatus{
        .model = config_.model,
        .reasoning_effort = config_.reasoning_effort,
        .saved_turns = conversation_file_ ? conversation_file_->turnCount() : 0,
        .context_tokens = std::max(usage.reported_input_tokens, usage.estimated_tokens),
        .context_limit_tokens = config_.compaction.context_limit_tokens,
        .compact_at_tokens = config_.compaction.compact_at_tokens,
        .compaction_pending = compactor_.needed(usage),
        .models = std::move(models),
    };
}

std::expected<void, std::string> CodexApi::setReasoningEffort(std::string effort) {
    auto valid = validateReasoningEffort(effort, "Reasoning effort");
    if (!valid) return valid;
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected("Cannot change the reasoning effort while a turn is running");
    }
    config_.reasoning_effort = std::move(effort);
    return {};
}

std::expected<void, std::string> CodexApi::setModel(std::string model) {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected("Cannot change the model while a turn is running");
    }
    if (config_.models.empty()) {
        return std::unexpected("Cannot change the model without the models catalog");
    }
    const ModelContextLimits* limits = findModelContextLimits(config_.models, model);
    if (limits == nullptr) {
        return std::unexpected(concat({"Model '", model, "' is not in the models catalog"}));
    }
    // Save first, so a failed write leaves the model unchanged. Before the
    // first turn there is no file yet, and it is created with the new model.
    if (conversation_file_ && model != config_.model) {
        auto saved = conversation_file_->appendModel(model);
        if (!saved) return saved;
    }
    CompactionConfig compaction = compactionConfigForModel(*limits, config_.compaction.retained_context_tokens);
    if (config_.compact_at_tokens_override) compaction.compact_at_tokens = *config_.compact_at_tokens_override;
    config_.compaction = compaction;
    compactor_ = ContextCompactor(compaction);
    config_.model = std::move(model);
    return {};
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

std::expected<std::vector<SavedTurn>, std::string> CodexApi::readHistoryBefore(const std::size_t cursor,
                                                                               const std::size_t maximum_bytes) const {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) {
        return std::unexpected("Cannot read saved history while a turn is running");
    }
    if (!conversation_file_) return std::vector<SavedTurn>{};
    return conversation_file_->readTurnsBefore(cursor, maximum_bytes);
}

std::size_t CodexApi::savedTurnCount() const {
    const std::lock_guard lock(turn_mutex_);
    return conversation_file_ ? conversation_file_->turnCount() : 0;
}

std::size_t CodexApi::estimatedContextTokens() const {
    const std::size_t history = estimateContextTokens(input_items_);
    const std::size_t instructions = estimateContextTokens(std::span(&user_instructions_item_, 1));
    return history > std::numeric_limits<std::size_t>::max() - instructions ? std::numeric_limits<std::size_t>::max()
                                                                            : history + instructions;
}

std::expected<std::string, std::string> CodexApi::buildRequestBody(const std::span<const std::string> items,
                                                                   const std::string_view instructions,
                                                                   const bool include_tools,
                                                                   const std::string_view leading_item,
                                                                   const std::string_view final_item) const {
    auto valid_config = validateRequestConfig(config_);
    if (!valid_config) return std::unexpected(valid_config.error());
    if (items.empty() && final_item.empty()) {
        return std::unexpected("Conversation has no input");
    }
    if (include_tools) {
        auto valid_tools = validateRequestTools(config_.tools);
        if (!valid_tools) return std::unexpected(valid_tools.error());
    }

    const std::string window_id = concat({session_id_, ":", std::to_string(compaction_generation_)});
    std::string body = "{\"model\":";
    appendJsonString(body, config_.model);
    body += ",\"instructions\":";
    appendJsonString(body, instructions);
    body += ",\"input\":[";
    appendInputItems(body, leading_item, items, final_item);
    body += R"(],"tools":[)";
    if (include_tools) {
        appendToolDefinitions(body, config_.tools);
    }
    body += ']';

    if (include_tools) {
        body += R"(,"tool_choice":"auto","parallel_tool_calls":true)";
    }
    body += R"(,"reasoning":{"effort":)";
    appendJsonString(body, wireReasoningEffort(config_.reasoning_effort));
    body += R"(},"store":false,"stream":true,"include":["reasoning.encrypted_content"],"prompt_cache_key":)";
    appendJsonString(body, session_id_);
    body += R"(,"client_metadata":{"x-codex-installation-id":)";
    appendJsonString(body, installation_id_);
    body += ",\"session_id\":";
    appendJsonString(body, session_id_);
    body += ",\"thread_id\":";
    appendJsonString(body, session_id_);
    body += ",\"x-codex-window-id\":";
    appendJsonString(body, window_id);
    body += "}}";
    return body;
}

namespace {

std::expected<void, std::string> executeBatch(const CodexApiConfig& config, Hooks& hooks, const HookTurn& turn,
                                              const std::span<CodexToolCall> calls, std::vector<std::string>& items) {
    const detail::ToolBatch batch{.tools = config.tools,
                                  .maximum_parallel_calls = config.maximum_parallel_tool_calls,
                                  .maximum_output_bytes = config.maximum_tool_output_bytes,
                                  .timeout = std::chrono::seconds(config.tool_execution_timeout_seconds)};
    auto results = batch.run(calls, hooks, turn);
    if (!results) {
        return std::unexpected(results.error());
    }

    // Append the complete batch before observing cancellation. Function
    // calls must stay paired with outputs, including explicit
    // interruption outputs, so a later turn can safely continue.
    for (const CodexToolOutput& result : *results) {
        items.push_back(toolOutputItem(result));
    }
    return {};
}

bool continueAfterStop(Hooks& hooks, const HookTurn& turn, const std::string_view message, const bool active,
                       std::vector<std::string>& items) {
    auto decision = hooks.run(turn, {.name = "Stop", .text = message, .stop_active = active});
    if (turn.token.stop_requested() || decision.stop || decision.block.empty()) return false;
    if (turn.events) {
        turn.events->emit(
            {.type = CodexEventType::HookMessage, .turn_id = std::string(turn.turn), .text = decision.block});
    }
    items.push_back(userMessageItem(decision.block));
    return true;
}

// A blocked Stop and a batch of tool calls both need another model
// request. Count them together so a hook cannot create an unbounded turn.
struct TurnRounds {
    std::size_t used = 0;
    bool stop_active = false;

    std::expected<bool, std::string> advance(const CodexApiConfig& config, Hooks& hooks, const HookTurn& turn,
                                             CodexApiResponse& response, std::vector<std::string>& items) {
        if (response.tool_calls.empty()) {
            if (!continueAfterStop(hooks, turn, response.text, stop_active, items)) return false;
            stop_active = true;
        }
        if (++used > config.maximum_tool_rounds) {
            appendUnexecutedToolOutputs(items, response.tool_calls);
            return std::unexpected(std::string(tool_round_limit_error));
        }
        if (!response.tool_calls.empty()) {
            auto executed = executeBatch(config, hooks, turn, response.tool_calls, items);
            if (!executed) return std::unexpected(executed.error());
        }
        return true;
    }
};

}  // namespace

std::expected<CodexApiResponse, std::string> CodexApi::requestWithToolExecution(const std::stop_token stop_token,
                                                                                const std::string_view turn_id,
                                                                                std::size_t& turn_start) {
    CodexApiResponse complete_response;
    TurnRounds rounds;
    bool retried_context_limit = false;
    const auto turn = hookTurn(turn_id, stop_token);

    while (true) {
        if (stop_token.stop_requested()) {
            return std::unexpected(std::string(interrupted_message));
        }

        hooks_.appendContext(turn, input_items_);
        auto response = request(stop_token, turn_id);
        if (!response && !retried_context_limit && isContextLimitError(response.error())) {
            auto compacted = compactContext(stop_token, turn_start, true);
            if (!compacted) return std::unexpected(compacted.error());
            retried_context_limit = true;
            continue;
        }
        if (!response) return std::unexpected(response.error());

        complete_response.text += response->text;
        complete_response.input_tokens = response->input_tokens;
        complete_response.tool_calls.insert(complete_response.tool_calls.end(), response->tool_calls.begin(),
                                            response->tool_calls.end());
        auto more = rounds.advance(config_, hooks_, turn, *response, input_items_);
        if (!more) return std::unexpected(more.error());
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        if (!*more) return complete_response;
        auto compacted = compactContext(stop_token, turn_start, false);
        if (!compacted) return std::unexpected(compacted.error());
    }
}

std::expected<CodexApiResponse, std::string> CodexApi::request(const std::stop_token stop_token,
                                                               const std::string_view turn_id) {
    auto request_body = buildRequestBody(input_items_, config_.instructions, true, user_instructions_item_);
    if (!request_body) {
        return std::unexpected(request_body.error());
    }

    ModelResponse partial;
    auto sampled = performRequest(*request_body, stop_token, turn_id, true, &partial);
    if (!sampled) {
        if (stop_token.stop_requested() || isTurnUsageLimitError(sampled.error()) ||
            isRemoteFailureError(sampled.error())) {
            // User cancellation, API response limits, and remote/transport
            // failures leave useful model output that the next turn must
            // see in order to continue.
            turn_state_ = std::move(partial.turn_state);
            reported_input_tokens_ = partial.response.input_tokens;
            bool has_assistant_message = false;
            for (std::string& item : partial.output_items) {
                auto type = responseItemType(item);
                if (type && *type == "message") has_assistant_message = true;
                input_items_.push_back(std::move(item));
            }
            if (!partial.response.text.empty() && !has_assistant_message) {
                input_items_.push_back(assistantMessageItem(partial.response.text));
            }
        }
        return std::unexpected(sampled.error());
    }

    turn_state_ = std::move(sampled->turn_state);
    reported_input_tokens_ = sampled->response.input_tokens;
    for (std::string& item : sampled->output_items) {
        input_items_.push_back(std::move(item));
    }
    return std::move(sampled->response);
}

std::expected<std::string, std::string> CodexApi::requestSummary(const std::span<const std::string> items,
                                                                 const std::stop_token stop_token) {
    const std::string prompt = userMessageItem("Produce the conversation summary now.");
    auto body = buildRequestBody(items, ContextCompactor::summaryInstructions(), false, {}, prompt);
    if (!body) return std::unexpected(body.error());

    auto sampled = performRequest(*body, stop_token, makeUuid(), false);
    if (!sampled) return std::unexpected(sampled.error());
    if (sampled->response.text.empty()) {
        return std::unexpected("Compaction returned no summary text");
    }
    return std::move(sampled->response.text);
}

std::expected<void, std::string> CodexApi::compactContext(const std::stop_token stop_token,
                                                          std::size_t& protected_start, const bool force) {
    const ContextUsage usage{
        .reported_input_tokens = reported_input_tokens_,
        .estimated_tokens = estimatedContextTokens(),
    };
    if (!force && !compactor_.needed(usage)) return {};

    const ContextView view{
        .items = input_items_,
        .completed_turns = completed_turns_,
        .protected_start = protected_start,
        .has_summary = has_summary_,
        .generation = compaction_generation_,
    };
    auto plan = compactor_.plan(view, !force);
    if (!plan) {
        // Automatic checks can run again immediately after a successful
        // compaction. If no complete prefix can be reduced further, let the
        // request proceed; a real context-limit response will retry with force.
        if (!force) return {};
        return std::unexpected("Could not compact context: " + plan.error());
    }

    auto summary = requestSummary(std::span<const std::string>(input_items_).first(plan->summary_end), stop_token);
    if (!summary) return std::unexpected(summary.error());

    auto prepared = ContextCompactor::prepare(view, *plan, std::move(*summary));
    if (!prepared) return std::unexpected(prepared.error());

    if (conversation_file_) {
        auto saved = conversation_file_->appendCheckpoint(prepared->checkpoint);
        if (!saved) return std::unexpected(saved.error());
    }

    const std::size_t protected_items = input_items_.size() - protected_start;
    input_items_ = std::move(prepared->input_items);
    completed_turns_ = std::move(prepared->completed_turns);
    protected_start = input_items_.size() - protected_items;
    has_summary_ = true;
    compaction_generation_ = prepared->checkpoint.generation;
    reported_input_tokens_ = 0;
    turn_state_.clear();
    const auto decision = hooks_.run(hookTurn({}, stop_token), {.name = "SessionStart", .text = "compact"});
    if (!decision.block.empty()) return std::unexpected(decision.block);
    return {};
}

void CodexApi::emitEvent(const CodexEvent& event) const noexcept {
    if (events_ != nullptr) {
        events_->emit(event);
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
