// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "api.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "bash.h"
#include "concat.h"
#include "context-compaction.h"
#include "conversation.h"
#include "event-emitter.h"
#include "hooks.h"
#include "json.h"
#include "model-catalog.h"
#include "oauth.h"
#include "response-item.h"
#include "size-policy.h"
#include "tool-execution.h"
#include "tool.h"
#include "workspace-snapshot.h"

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
constexpr std::string_view turn_usage_limit_error = "The response was incomplete: max_output_tokens";
constexpr std::string_view tool_round_limit_error = "The agent exceeded the maximum number of tool rounds";

}  // namespace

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

namespace {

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
    return error.contains("context window") || error.contains("context_length") || error.contains("maximum context") ||
           error.contains("prompt is too long");
}

// Remote/transport failures (HTTP 5xx, connection and transfer errors) and
// rate and usage limits are resumable like interruptions: the turn keeps whatever
// partial output arrived before the failure, gains a <turn_aborted>
// marker, and the user can continue from there. Other 4xx responses and
// terminal stream verdicts stay transactional.
bool isResumableError(const std::string_view error) {
    return error == turn_usage_limit_error || error == tool_round_limit_error ||
           error.starts_with("HTTP request failed: ") || error.starts_with("API returned HTTP 5") ||
           error.starts_with("API returned HTTP 429") || error.starts_with("Anthropic stream closed") ||
           error.starts_with("Anthropic stream interrupted: ");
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
std::expected<void, std::string> validateRequestConfig(const AgentConfig& config) {
    using Check = std::pair<bool, const char*>;
    for (const auto& [failed, error] : {
             Check(config.access_token.empty(), "Access token cannot be empty"),
             Check(config.model.empty(), "Model cannot be empty"),
             Check(config.endpoint.empty(), "Endpoint cannot be empty"),
             Check(config.reasoning_effort.empty(), "Reasoning effort cannot be empty"),
             Check(config.idle_timeout_seconds <= 0, "Idle timeout must be greater than zero"),
             Check(config.maximum_tool_rounds == 0, "Maximum tool rounds must be greater than zero"),
             Check(config.maximum_parallel_tool_calls == 0, "Maximum parallel tool calls must be greater than zero"),
             Check(containsNewline(config.access_token) || containsNewline(config.account_id),
                   "Credentials cannot contain a newline"),
         }) {
        if (failed) return std::unexpected(error);
    }
    return {};
}

std::expected<void, std::string> validateRequestTools(const std::span<const std::shared_ptr<const ToolBase>> tools) {
    // A handful of built-ins: check the validated prefix without allocating
    // a tree of names on every sampling round.
    for (std::size_t index = 0; index < tools.size(); ++index) {
        if (!tools[index]) return std::unexpected("Tools cannot contain null entries");
        const auto name = tools[index]->name();
        if (name.empty()) return std::unexpected("Tool names cannot be empty");
        for (const auto& previous : tools.first(index)) {
            if (previous->name() == name) return std::unexpected(concat({"Duplicate tool name '", name, "'"}));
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

// Only the tool envelope is specialized, not the turn or HTTP loops. The
// schema has static storage for built-ins and goes straight into the body.
template <Provider Protocol>
void appendToolDefinitions(std::string& body, const AgentConfig& config) {
    body += R"(,"tools":[)";
    for (const auto& tool : config.tools) {
        if (body.back() != '[') body += ',';
        const auto [name, description, parameters] = tool->definition();
        if constexpr (Protocol == Provider::OpenAI) {
            json::append(body, R"({"type":"function","name":$,"description":$,"strict":false,"parameters":$})", name,
                         description, json::Raw{parameters});
        } else {
            json::append(body, R"({"name":$,"description":$,"input_schema":$})", anthropic::toolName(name, true),
                         description, json::Raw{parameters});
        }
    }
    body += ']';
}

// Pairs each function call that will not run with an explicit
// non-execution result, so the saved turn remains valid input for a later
// continuation.
void appendUnexecutedToolOutputs(std::vector<std::string>& items, const std::span<const ToolCall> calls,
                                 const Provider provider) {
    for (const ToolCall& call : calls) {
        items.push_back(toolOutputItem(
            {.call_id = call.call_id,
             .output = "Error: Tool call was not executed because the agent exceeded the maximum number of tool rounds",
             .failed = true},
            provider));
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

std::expected<void, std::string> validateReasoningEffort(const std::string_view effort, const std::string_view source) {
    if (std::ranges::find(reasoning_effort_values, effort) != reasoning_effort_values.end()) return {};
    const bool missing = effort.empty();
    return std::unexpected(concat({source, missing ? " requires an effort value" : ": unsupported reasoning effort '",
                                   effort, missing ? "" : "'", " (expected one of: ", reasoningEffortList(), ")"}));
}

Agent::Agent(AgentConfig config)
    : config_(std::move(config)),
      user_instructions_item_(userInstructionsItem(config_.user_instructions)),
      compactor_(config_.compaction),
      client_identity_(config_.provider == Provider::OpenAI ? makeUuid() : claudeIdentity(config_.account_id)),
      session_id_(makeUuid()) {}

Agent::Agent(AgentConfig config, AgentEventEmitter& events) : Agent(std::move(config)) { events_ = &events; }

namespace {

// A new conversation file in the working directory: empty, or with every
// record of `source` when it is a fork.
std::expected<ConversationFile, std::string> newConversationFile(std::string id, const AgentConfig& config,
                                                                 const ConversationFile* source) {
    TRY(directory, conversationDirectory(config.provider));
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
        .provider = config.provider,
        .sub_agent = config.sub_agent,
    };
    return source != nullptr ? ConversationFile::fork(directory, metadata, *source)
                             : ConversationFile::create(directory, metadata);
}

}  // namespace

std::expected<void, std::string> Agent::initializeConversation() {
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

void Agent::installResumed(ResumedConversation resumed, ConversationFile file) {
    session_id_ = std::move(resumed.metadata.id);
    context_ = {
        .items = std::move(resumed.input_items),
        .completed_turns = std::move(resumed.completed_turns),
        .has_summary = resumed.has_summary,
        .compaction_generation = resumed.compaction_generation,
        .turn_number = resumed.next_turn_number - 1,
    };
    conversation_file_.emplace(std::move(file));
}

std::expected<void, std::string> Agent::openConversation(const std::filesystem::path& path, const bool keep_model) {
    TRY(file, ConversationFile::open(path));
    TRY(resumed, file.resume());
    const ConversationMetadata& metadata = resumed.metadata;
    if (metadata.provider != config_.provider) return std::unexpected("Conversation belongs to another provider");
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

std::expected<void, std::string> Agent::resumeConversation(const std::string_view id) {
    TRY(path, conversationPath(id, config_.provider));
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("resume"));
    return openConversation(path, false);
}

std::expected<std::stop_token, std::string> Agent::beginOperation() {
    TRY_VOID(initializeConversation());

    const std::lock_guard lock(turn_mutex_);
    if (shutdown_requested_) return std::unexpected("Agent has been shut down");
    if (turn_running_) return std::unexpected("A turn is already running");
    active_turn_stop_.emplace();
    turn_running_ = true;
    steerable_ = true;
    interrupted_ = false;
    return active_turn_stop_->get_token();
}

std::expected<std::string, std::string> Agent::rewindConversation(const std::uint64_t turn, const bool restore_files,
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
    // which also restores turns that compaction had summarized.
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

std::expected<void, std::string> Agent::compactConversation() {
    TRY(stop, beginOperation());
    const RunningTurnGuard running_turn(turn_mutex_, turn_running_, active_turn_stop_);
    std::size_t protected_start = context_.items.size();
    auto result = compactContext(stop, protected_start, true);
    if (!result && stop.stop_requested()) return std::unexpected("Context compaction interrupted");
    return result;
}

std::expected<AgentResponse, std::string> Agent::sendUserMessage(const std::string_view message) {
    if (message.empty()) return std::unexpected("User message cannot be empty");
    const auto begun = beginOperation();
    if (!begun) {
        emitEvent(AgentEventType::Error, {}, begun.error());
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

    std::size_t turn_start = context_.items.size();
    auto compacted = compactContext(stop, turn_start, false);
    if (!compacted) {
        emitEvent(AgentEventType::Error, turn_id, compacted.error());
        return std::unexpected(std::move(compacted.error()));
    }

    // A turn is a transaction: when it fails, the context goes back to the
    // last terminal turn, even after successful intermediate tool rounds.
    context_.turn_state.clear();
    ++context_.turn_number;
    context_.items.push_back(userMessageItem(message));
    const auto roll_back = [&](std::string error) {
        context_.items.resize(turn_start);
        --context_.turn_number;
        if (conversation_file_) conversation_file_->dropRunningTurn();
        emitEvent(AgentEventType::Error, turn_id, error);
        return std::unexpected(std::move(error));
    };

    emitEvent(AgentEventType::TurnStarted, turn_id, {});
    // The files as they are before the turn, so /rewind and /fork can bring
    // them back. A failed snapshot only leaves the turn without one.
    const std::string& snapshot = turn_record_.snapshot;
    if (config_.workspace_snapshots && conversation_file_) {
        turn_record_.snapshot = captureWorkspaceSnapshot(concat({session_id_, "/", turn_id}), stop);
    }

    compacted = compactContext(stop, turn_start, false);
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
        const auto turn_items = std::span<const std::string>(context_.items).subspan(turn_start);
        auto saved = conversation_file_->appendTurn(context_.turn_number, turn_id, turn_items, snapshot);
        if (!saved) return roll_back(std::move(saved.error()));
    }
    context_.completed_turns.push_back({.number = context_.turn_number, .end = context_.items.size()});
    if (response) {
        emitEvent(AgentEventType::TurnCompleted, turn_id, response->text);
    } else {
        emitEvent(AgentEventType::TurnInterrupted, turn_id, response.error());
    }
    return response;
}

void Agent::interrupt() noexcept {
    const std::lock_guard lock(turn_mutex_);
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
        interrupted_ = true;
    }
}

bool Agent::steer(const std::string_view message) {
    const std::lock_guard lock(turn_mutex_);
    if (!steerable_) return false;
    if (!steer_.empty()) steer_ += "\n\n";
    steer_ += message;
    return true;
}

std::string Agent::takeSteer(const std::string_view turn_id, const bool ended_commands) {
    std::string message;
    {
        const std::lock_guard lock(turn_mutex_);
        if (!shutdown_requested_) message.swap(steer_);
        if (message.empty() && ended_commands && !interrupted_) message = takeEndedCommand();
        steerable_ = turn_running_ || !message.empty();
    }
    if (!message.empty() && events_ != nullptr) events_->emit(userMessageEvent(turn_id, message));
    return message;
}

void Agent::readSteer(const HookTurn& turn) {
    const std::string message = takeSteer(turn.turn, true);
    if (message.empty()) return;
    const std::string reason = hooks_.run(turn, {.name = HookKind::UserPromptSubmit, .text = message});
    if (reason.empty()) {
        context_.items.push_back(userMessageItem(message));
    } else {
        emitEvent(AgentEventType::HookMessage, turn.turn, reason);
    }
}

std::expected<void, std::string> Agent::resetConversation() {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("reset the conversation"));
    if (shutdown_requested_) return std::unexpected("Agent has been shut down");

    hooks_.reset();
    session_source_ = "clear";
    context_ = {};
    conversation_file_.reset();
    conversation_initialized_ = false;
    config_.resume_conversation.reset();
    session_id_ = makeUuid();
    return {};
}

void Agent::shutdown() noexcept {
    const std::lock_guard lock(turn_mutex_);
    shutdown_requested_ = true;
    if (active_turn_stop_) {
        active_turn_stop_->request_stop();
    }
}

std::size_t Agent::contextPercent() {
    const std::lock_guard lock(turn_mutex_);
    if (!turn_running_) context_tokens_ = contextUsage().tokens();
    return context_tokens_ * 100 / std::max<std::size_t>(config_.compaction.context_limit_tokens, 1);
}

std::expected<AgentStatus, std::string> Agent::status() const {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("read the agent status"));
    const ContextUsage usage = contextUsage();
    std::vector<std::string> models;
    models.reserve(config_.models.size());
    for (const ModelContextLimits& model : config_.models) models.push_back(model.name);
    return AgentStatus{
        .model = config_.model,
        .reasoning_effort = config_.reasoning_effort,
        .saved_turns = conversation_file_ ? conversation_file_->turnCount() : 0,
        .context_tokens = usage.tokens(),
        .context_limit_tokens = config_.compaction.context_limit_tokens,
        .compact_at_tokens = config_.compaction.compact_at_tokens,
        .compaction_pending = compactor_.needed(usage),
        .models = std::move(models),
    };
}

std::expected<void, std::string> Agent::setReasoningEffort(std::string effort) {
    TRY_VOID(validateReasoningEffort(effort, "Reasoning effort"));
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("change the reasoning effort"));
    config_.reasoning_effort = std::move(effort);
    return {};
}

std::expected<void, std::string> Agent::setModel(const std::string_view model) {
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

bool Agent::useModel(const std::string_view model) {
    const ModelContextLimits* limits = findModelContextLimits(config_.models, model);
    if (limits == nullptr) return false;
    CompactionConfig compaction = compactionConfigForModel(*limits, config_.compaction.retained_context_tokens);
    if (config_.compact_at_tokens_override) compaction.compact_at_tokens = *config_.compact_at_tokens_override;
    config_.compaction = compaction;
    compactor_ = ContextCompactor(compaction);
    config_.model = model;
    return true;
}

bool Agent::turnInProgress() const noexcept {
    const std::lock_guard lock(turn_mutex_);
    return turn_running_;
}

std::optional<std::string> Agent::conversationId() const {
    const std::lock_guard lock(turn_mutex_);
    if (!conversation_file_) return std::nullopt;
    return session_id_;
}

std::string Agent::model() const {
    const std::lock_guard lock(turn_mutex_);
    return config_.model;
}

std::string Agent::reasoningEffort() const {
    const std::lock_guard lock(turn_mutex_);
    return config_.reasoning_effort;
}

std::expected<std::vector<SavedTurn>, std::string> Agent::readHistoryBefore(const std::size_t cursor,
                                                                            const std::size_t maximum_bytes) const {
    const std::lock_guard lock(turn_mutex_);
    TRY_VOID(requireIdle("read saved history"));
    if (!conversation_file_) return std::vector<SavedTurn>{};
    return conversation_file_->readTurnsBefore(cursor, maximum_bytes);
}

std::size_t Agent::savedTurnCount() const {
    const std::lock_guard lock(turn_mutex_);
    return conversation_file_ ? conversation_file_->turnCount() : 0;
}

std::expected<void, std::string> Agent::requireIdle(const std::string_view action) const {
    if (!turn_running_) return {};
    return std::unexpected(concat({"Cannot ", action, " while a turn is running"}));
}

ContextUsage Agent::contextUsage() const {
    const std::size_t history = estimateContextTokens(context_.items);
    const std::size_t instructions = estimateContextTokens(std::span(&user_instructions_item_, 1));
    constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
    return {.reported_input_tokens = context_.reported_input_tokens,
            .estimated_tokens = history > maximum - instructions ? maximum : history + instructions};
}

namespace {

// A non-owning view shared by the two wire encoders. Ordinary turns and
// compactions differ only in the final instruction and availability of tools.
struct SamplingRequest {
    const AgentConfig& config;
    std::string_view session;
    std::string_view identity;
    std::uint64_t generation;
    std::string_view leading;
    std::span<const std::string> items;
    std::string_view final_item;

    // Replay dominates long requests. Allow for the prompt, schemas and
    // envelope up front, so adding the last item needn't copy the history.
    [[nodiscard]] std::size_t estimatedBytes() const {
        std::size_t size = config.instructions.size() + leading.size() + final_item.size() + 1024;
        for (const auto& item : items) size += item.size() + 1;
        if (final_item.empty() || config.provider == Provider::OpenAI) {
            for (const auto& tool : config.tools) {
                const auto [name, description, parameters] = tool->definition();
                size += name.size() + description.size() + parameters.size() + 96;
            }
        }
        return size;
    }
};

namespace openai {
std::string encode(const SamplingRequest& request) {
    const auto& config = request.config;
    std::string body;
    body.reserve(request.estimatedBytes());
    json::append(body, R"({"model":$,"instructions":$,"input":[)", config.model, config.instructions);
    appendInputItems(body, request.leading, request.items, request.final_item);
    body += ']';
    appendToolDefinitions<Provider::OpenAI>(body, config);
    body += request.final_item.empty() ? R"(,"tool_choice":"auto")" : R"(,"tool_choice":"none")";
    json::append(body,
                 R"(,"parallel_tool_calls":true,"reasoning":{"effort":$},"store":false,"stream":true,)"
                 R"("include":["reasoning.encrypted_content"],"prompt_cache_key":$,)"
                 R"("client_metadata":{"x-codex-installation-id":$,"session_id":$,"thread_id":$,)"
                 R"("x-codex-window-id":$}})",
                 wireReasoningEffort(config.reasoning_effort), request.session, request.identity, request.session,
                 request.session, concat({request.session, ":", std::to_string(request.generation)}));
    return body;
}
}  // namespace openai

}  // namespace

namespace anthropic {
namespace {

// Pi Black's cch is the low 20 bits of seeded XXH64 over the normalized
// UTF-8 request. memcpy permits unaligned loads on all release targets.
std::uint64_t billingChecksum(std::span<const char> bytes) {
    constexpr std::uint64_t seed = 0x4d659218e32a3268ULL;
    constexpr std::uint64_t p1 = 0x9e3779b185ebca87ULL;
    constexpr std::uint64_t p2 = 0xc2b2ae3d27d4eb4fULL;
    constexpr std::uint64_t p3 = 0x165667b19e3779f9ULL;
    constexpr std::uint64_t p4 = 0x85ebca77c2b2ae63ULL;
    constexpr std::uint64_t p5 = 0x27d4eb2f165667c5ULL;
    const auto read = [&bytes]<typename Word>(Word& word) {
        std::memcpy(&word, bytes.data(), sizeof(word));
        if constexpr (std::endian::native == std::endian::big) word = std::byteswap(word);
        bytes = bytes.subspan(sizeof(word));
    };
    const auto mix = [](const std::uint64_t acc, const std::uint64_t word) {
        return std::rotl(acc + (word * p2), 31) * p1;
    };
    const auto size = bytes.size();
    std::uint64_t hash = seed + p5;
    if (size >= 32) {
        std::array<std::uint64_t, 4> lanes{seed + p1 + p2, seed + p2, seed, seed - p1};
        while (bytes.size() >= 32) {
            for (auto& lane : lanes) {
                std::uint64_t word = 0;
                read(word);
                lane = mix(lane, word);
            }
        }
        hash = std::rotl(lanes[0], 1) + std::rotl(lanes[1], 7) + std::rotl(lanes[2], 12) + std::rotl(lanes[3], 18);
        for (const auto lane : lanes) hash = (hash ^ mix(0, lane)) * p1 + p4;
    }
    hash += size;
    while (bytes.size() >= 8) {
        std::uint64_t word = 0;
        read(word);
        hash = std::rotl(hash ^ mix(0, word), 27) * p1 + p4;
    }
    if (bytes.size() >= 4) {
        std::uint32_t word = 0;
        read(word);
        hash = std::rotl(hash ^ (word * p1), 23) * p2 + p3;
    }
    for (const char byte : bytes) hash = std::rotl(hash ^ (static_cast<unsigned char>(byte) * p5), 11) * p1;
    hash = (hash ^ (hash >> 33)) * p2;
    hash = (hash ^ (hash >> 29)) * p3;
    return hash ^ (hash >> 32);
}

// JavaScript indexes UTF-16 code units. An isolated half of a supplementary
// character selected by the protocol is encoded as the replacement character.
std::string fingerprint(const std::string_view prompt) {
    std::string input = "59cf53e54c78";
    std::size_t offset = 0;
    std::size_t unit = 0;
    for (const std::size_t index : {4U, 7U, 20U}) {
        while (offset < prompt.size() && unit <= index) {
            const auto start = offset++;
            while (offset < prompt.size() && (prompt[offset] & 0xc0) == 0x80) ++offset;
            const auto length = offset - start;
            unit += length == 4 ? 2U : 1U;
            if (unit > index) input += length == 4 ? "\xef\xbf\xbd" : prompt.substr(start, length);
        }
        if (unit <= index) input += '0';
    }
    input += protocol_version;
    return sha256Hex(input).substr(0, 3);
}

std::expected<std::string, std::string> encode(const SamplingRequest& request) {
    const auto& config = request.config;
    const auto first = request.leading.empty() ? std::string_view(request.items.front()) : request.leading;
    std::string body;
    body.reserve(request.estimatedBytes());
    {
        TRY(prompt, responseMessage(first));
        if (!prompt || prompt->role != "user") return std::unexpected("Messages input must start with a user message");
        body += R"({"system":[{"type":"text","text":"x-anthropic-billing-header: cc_version=)";
        body += protocol_version;
        body += '.';
        body += fingerprint(prompt->text);
        body += "; cc_entrypoint=sdk-cli; cch=";
    }
    const auto checksum_offset = body.size();
    body += R"(00000;"},{"type":"text","text":"You are a Claude agent, built on Anthropic's Claude Agent SDK."},)";
    json::append(body, R"({"type":"text","text":$,"cache_control":{"type":"ephemeral"}}],"stream":true)",
                 config.instructions);
    if (!request.identity.empty()) {
        std::string user_id(request.identity);
        json::append(user_id, R"(,"session_id":$})", request.session);
        json::append(body, R"(,"metadata":{"user_id":$})", user_id);
    }
    if (request.final_item.empty() && !config.tools.empty()) appendToolDefinitions<Provider::Anthropic>(body, config);
    std::string_view effort = config.reasoning_effort;
    if (effort != "none" && effort != "persistent") {
        if (effort == "minimal") effort = "low";
        if (effort == "ultra") effort = "max";
        if (config.model.starts_with("claude-sonnet") && (effort == "max" || effort == "xhigh")) effort = "high";
        if (config.model == "claude-opus-4-6" && effort == "xhigh") effort = "high";
        json::append(body, R"(,"thinking":{"type":"adaptive"},"output_config":{"effort":$})", effort);
    }
    TRY_VOID(appendMessages(body, request.leading, request.items, request.final_item));
    // Build the normalized request first. Only the two top-level fields at
    // the end change, so no search, reparse or copy of the history is needed.
    body += R"(,"model":""})";
    auto checksum = billingChecksum(body);
    for (std::size_t end = checksum_offset + 5; end > checksum_offset; checksum >>= 4U) {
        body[--end] = hex_digits[checksum & 15U];
    }
    body.resize(body.size() - 3);
    json::append(body, R"($,"max_tokens":16384})", config.model);
    return body;
}

}  // namespace
}  // namespace anthropic

std::expected<std::string, std::string> Agent::buildRequestBody(const std::span<const std::string> items,
                                                                const std::string_view final_item) const {
    TRY_VOID(validateRequestConfig(config_));
    if (items.empty()) return std::unexpected("Conversation has no input");
    TRY_VOID(validateRequestTools(config_.tools));
    const SamplingRequest request{.config = config_,
                                  .session = session_id_,
                                  .identity = client_identity_,
                                  .generation = context_.compaction_generation,
                                  .leading = user_instructions_item_,
                                  .items = items,
                                  .final_item = final_item};
    if (config_.provider == Provider::Anthropic) return anthropic::encode(request);
    return openai::encode(request);
}

// Keep interaction with the conversation vector and stop state here, with
// the other API operations that own them.
void HookTurn::addItem(std::vector<std::string>& items, std::string&& item) { items.push_back(std::move(item)); }

void HookTurn::cancel(std::stop_source& source) { source.request_stop(); }

namespace {

std::expected<void, std::string> executeBatch(const AgentConfig& config, Hooks& hooks, const HookTurn& turn,
                                              const std::span<ToolCall> calls, std::vector<std::string>& items) {
    const detail::ToolBatch batch{.tools = config.tools,
                                  .maximum_parallel_calls = config.maximum_parallel_tool_calls,
                                  .maximum_output_bytes = config.maximum_tool_output_bytes,
                                  .timeout = std::chrono::seconds(config.tool_execution_timeout_seconds)};
    TRY(results, batch.run(calls, hooks, turn));

    // Append the complete batch before observing cancellation. Function
    // calls must stay paired with outputs, including explicit
    // interruption outputs, so a later turn can safely continue.
    for (const ToolOutput& result : results) items.push_back(toolOutputItem(result, config.provider));
    return {};
}

// A blocked Stop, an unfinished response and a batch of tool calls all need
// another model request. Count them together so the turn stays bounded.
struct TurnRounds {
    std::size_t used = 0;
    bool stop_active = false;

    std::expected<bool, std::string> advance(const AgentConfig& config, Hooks& hooks, const HookTurn& turn,
                                             AgentResponse& response, std::vector<std::string>& items) {
        if (response.tool_calls.empty() && !response.unfinished) {
            if (!hooks.continueAfterStop(turn, response.text, stop_active, items)) return false;
            stop_active = true;
        }
        if (++used > config.maximum_tool_rounds) {
            appendUnexecutedToolOutputs(items, response.tool_calls, config.provider);
            return std::unexpected(std::string(tool_round_limit_error));
        }
        if (!response.tool_calls.empty()) TRY_VOID(executeBatch(config, hooks, turn, response.tool_calls, items));
        return true;
    }
};

}  // namespace

std::expected<AgentResponse, std::string> Agent::requestWithToolExecution(const std::stop_token stop_token,
                                                                          const std::string_view turn_id,
                                                                          std::size_t& turn_start,
                                                                          const std::string_view snapshot) {
    AgentResponse complete_response;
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
            conversation_file_->keepRunningTurn(context_.turn_number, turn_id, turn_items, snapshot);
        }
        auto response = request(stop_token, turn_id);
        if (!response && !retried_context_limit && isContextLimitError(response.error())) {
            TRY_VOID(compactContext(stop_token, turn_start, true));
            retried_context_limit = true;
            continue;
        }
        if (!response) return std::unexpected(response.error());

        complete_response.input_tokens = response->input_tokens;
        // A final answer wins a concurrent interrupt unless a Stop hook still has work to do.
        if (response->tool_calls.empty() && !response->unfinished && !hooks_.configured()) {
            appendText(complete_response.text, std::move(response->text));
            return complete_response;
        }
        complete_response.text += response->text;
        complete_response.tool_calls.insert(complete_response.tool_calls.end(), response->tool_calls.begin(),
                                            response->tool_calls.end());
        TRY(more, rounds.advance(config_, hooks_, turn, *response, context_.items));
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        if (!more) return complete_response;
        // After the batch, so every call stays next to its output.
        readSteer(turn);
        TRY_VOID(compactContext(stop_token, turn_start, false));
    }
}

std::expected<AgentResponse, std::string> Agent::request(const std::stop_token stop_token,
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
    // A Messages tool_use without its result is invalid input. If the stream
    // failed before the batch could run, retain just its visible text below.
    if (!completed && config_.provider == Provider::Anthropic) received.output_items.clear();
    context_.turn_state = std::move(received.turn_state);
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

std::expected<std::string, std::string> Agent::requestSummary(const std::span<const std::string> items,
                                                              const std::stop_token stop_token) {
    TRY(body, buildRequestBody(items, userMessageItem(ContextCompactor::summaryInstructions())));
    ModelResponse received;
    TRY_VOID(performRequest(body, stop_token, {}, false, received));
    if (received.response.text.empty()) return std::unexpected("Compaction returned no summary text");
    return std::move(received.response.text);
}

std::expected<void, std::string> Agent::compactContext(const std::stop_token stop_token, std::size_t& protected_start,
                                                       const bool force) {
    const ContextUsage usage = contextUsage();
    context_tokens_ = usage.tokens();
    if (!force && !compactor_.needed(usage)) return {};

    const ContextView view{
        .items = context_.items,
        .completed_turns = context_.completed_turns,
        .protected_start = protected_start,
        .has_summary = context_.has_summary,
        .generation = context_.compaction_generation,
    };
    auto plan = compactor_.plan(view, !force);
    if (!plan) {
        // Automatic checks can run again immediately after a successful
        // compaction. If no complete prefix can be reduced further, let the
        // request proceed; a real context-limit response will retry with force.
        if (!force) return {};
        return std::unexpected("Could not compact context: " + plan.error());
    }

    TRY(summary, requestSummary(view.items.first(plan->summary_end), stop_token));
    TRY(prepared, ContextCompactor::prepare(view, *plan, std::move(summary)));
    if (conversation_file_) TRY_VOID(conversation_file_->appendCheckpoint(prepared.checkpoint));

    const std::size_t protected_items = context_.items.size() - protected_start;
    protected_start = prepared.input_items.size() - protected_items;
    context_ = {
        .items = std::move(prepared.input_items),
        .completed_turns = std::move(prepared.completed_turns),
        .has_summary = true,
        .compaction_generation = prepared.checkpoint.generation,
        .turn_number = context_.turn_number,
    };
    if (!hooks_.configured()) return {};
    auto reason = hooks_.run(hookTurn({}, stop_token), {.name = HookKind::SessionStart, .text = "compact"});
    if (!reason.empty()) return std::unexpected(std::move(reason));
    return {};
}

void Agent::emitEvent(const AgentEventType type, const std::string_view turn_id, const std::string_view text) const {
    if (events_ != nullptr) {
        events_->emit({.type = type, .turn_id = std::string(turn_id), .text = std::string(text)});
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
