// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "context-compaction.h"
#include "conversation.h"
#include "event-emitter.h"
#include "hooks.h"
#include "model-catalog.h"
#include "response-item.h"
#include "tool.h"

namespace microcodex {

std::string makeUuid();

// The user-facing reasoning effort values, in the order they are listed.
std::span<const std::string_view> reasoningEffortValues() noexcept;
// The same values, separated by ", ".
std::string reasoningEffortList();

// Checks a user-facing effort value. `source` names where the value came from
// ("--effort", "MICROCODEX_EFFORT" or "/effort") in the error message.
std::expected<void, std::string> validateReasoningEffort(std::string_view effort, std::string_view source);

struct AgentConfig {
    Provider provider = Provider::OpenAI;
    std::string access_token;
    std::string account_id;
    std::string model;
    std::string instructions;
    // The text of the AGENTS.md files. When set, every sampling request starts its
    // input with it as a user message. It is never added to the history or
    // saved, so a resumed conversation always uses the current files.
    std::string user_instructions;
    // One of reasoningEffortValues(), mapped by the provider's encoder.
    std::string reasoning_effort = "medium";
    std::string endpoint{defaults(provider).endpoint};
    long idle_timeout_seconds = 300;
    std::size_t maximum_tool_rounds = 128;
    std::size_t maximum_parallel_tool_calls = 32;
    std::size_t maximum_tool_output_bytes = std::size_t{64} * 1024;
    // Maximum wall-clock time for a single tool call, measured from when the
    // call starts, so parallel stuck calls cannot stack their timeouts.
    // When a call exceeds it, the call is reported as a timeout error and
    // its worker is asked to stop, so a stuck tool can never wedge the
    // turn. Zero disables the timeout. Tunable at runtime with MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS.
    // Applies only to tools whose ToolBase::timeout() returns nothing.
    std::size_t tool_execution_timeout_seconds = 120;
    // Offline fallback matching Codex's 272K unknown-model descriptor. The
    // provider catalog supplies limits for known models before an online run. Keeping an
    // explicit fallback lets Agent initialize and load saved conversation
    // history without network access, even though it cannot sample a model.
    CompactionConfig compaction{
        .context_limit_tokens = 258'400,
        .compact_at_tokens = 244'800,
        .retained_context_tokens = std::size_t{20} * 1024,
    };
    // The provider catalog loaded at startup. setModel() accepts only these
    // models and takes their context limits from it. Empty when the catalog
    // could not be read, which makes setModel() refuse every model.
    std::vector<ModelContextLimits> models;
    // MICROCODEX_COMPACT_AT_TOKENS. When set, it replaces the catalog's
    // compaction threshold for every model, including after setModel().
    std::optional<std::size_t> compact_at_tokens_override;
    bool persist_conversation = true;
    // Mark the saved conversation as a sub-agent's, so it is not offered to resume.
    bool sub_agent = false;
    // Save a workspace snapshot before each saved turn, when the working
    // directory is in a git work tree, so /rewind and /fork can restore files.
    // MICROCODEX_WORKSPACE_SNAPSHOTS=0 turns it off; sub-agents never take one.
    bool workspace_snapshots = true;
    std::optional<std::filesystem::path> resume_conversation;
    std::vector<std::shared_ptr<const ToolBase>> tools;
};

// Settings and context usage reported by Agent::status().
struct AgentStatus {
    std::string model;
    std::string reasoning_effort;
    std::size_t saved_turns = 0;
    // The larger of the last reported input token count and the byte-based
    // estimate, the same size compaction compares against its threshold.
    std::size_t context_tokens = 0;
    std::size_t context_limit_tokens = 0;
    // Zero when automatic compaction is off.
    std::size_t compact_at_tokens = 0;
    // Whether the next turn compacts the context before its request, for
    // example after switching to a model with a smaller context window.
    bool compaction_pending = false;
    // The models setModel() accepts, in catalog order.
    std::vector<std::string> models;
};

struct AgentResponse {
    std::string text;
    // All tool calls executed across the sampling rounds of this turn.
    std::vector<ToolCall> tool_calls;
    std::size_t input_tokens = 0;
    // The input that was not in the server's prompt cache, and the output.
    std::size_t new_tokens = 0;
    // The server ended the response but not the turn: it wants another request.
    bool unfinished = false;
};

// What the running turn, or the last one, started from and has used.
struct TurnRecord {
    std::string snapshot;  // empty when the turn has no workspace snapshot
    std::size_t new_tokens = 0;
};

// A synchronous, stateful conversation. sendUserMessage() owns the
// complete model/tool loop and returns only when the turn completes, fails,
// or is interrupted. A future UI should call it on one worker thread.
class Agent {
public:
    explicit Agent(AgentConfig config);

    // The emitter must outlive this Agent. It is output-only: commands
    // and cancellation always travel through explicit methods below.
    Agent(AgentConfig config, AgentEventEmitter& events);

    ~Agent() = default;
    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;
    Agent(Agent&&) = delete;
    Agent& operator=(Agent&&) = delete;

    std::expected<AgentResponse, std::string> sendUserMessage(std::string_view message);

    // Creates or resumes durable conversation state. sendUserMessage() also
    // calls this lazily, while interactive clients call it before rendering.
    std::expected<void, std::string> initializeConversation();

    std::expected<std::vector<SavedTurn>, std::string> readHistoryBefore(std::size_t cursor,
                                                                         std::size_t maximum_bytes) const;
    [[nodiscard]] std::size_t savedTurnCount() const;

    // Summarizes all completed turns without sending a user message. Like
    // sendUserMessage(), this blocks and can be interrupted from another thread.
    std::expected<void, std::string> compactConversation();

    // Drops turn `turn` and every later turn, so the next message becomes
    // turn `turn` again. Returns that turn's user message for editing. With
    // `restore_files`, the files first go back to the turn's workspace
    // snapshot. With `fork`, this happens in a new conversation that starts
    // as a copy of this one, which stays as it is and can still be resumed.
    // Rejected while a turn is running.
    std::expected<std::string, std::string> rewindConversation(std::uint64_t turn, bool restore_files, bool fork);

    // Switches to a saved conversation of the working directory and to its
    // model. An error leaves the current conversation in place. Rejected
    // while a turn is running.
    std::expected<void, std::string> resumeConversation(std::string_view id);

    std::expected<std::string, std::string> reviewHooks(std::string_view arguments);

    // Interrupts an active turn or manual compaction.
    void interrupt() noexcept;

    // Queues a message for the running turn, which reads it after its current
    // tool calls. Messages queued before that are joined into one. Returns
    // false when no turn is left to read it. The thread that runs turns
    // calls takeSteer() after each one and sends what it returns, unless it is
    // empty, as the next message. So a turn that ends leaves nothing unread.
    // With `ended_commands` and no message waiting, it returns the news of a
    // background command that ended. The main loop asks for that while no turn
    // runs. After an interrupt there is none until the next turn starts.
    bool steer(std::string_view message);
    std::string takeSteer(std::string_view turn_id = {}, bool ended_commands = false);

    // Reset is rejected while a turn is active so conversation history is
    // always owned and modified by a single thread.
    std::expected<void, std::string> resetConversation();

    // How full the context window is: now, or during a turn as of its last request.
    [[nodiscard]] std::size_t contextPercent();

    // These are rejected while a turn is running, because the worker thread
    // reads the configuration and the context during a turn.
    std::expected<AgentStatus, std::string> status() const;
    std::expected<void, std::string> setReasoningEffort(std::string effort);
    // Switches the following turns to a catalog model and applies its context
    // limits. The change is saved in the conversation file, so a resumed
    // conversation continues with it.
    std::expected<void, std::string> setModel(std::string_view model);

    // Prevents future turns and interrupts one that is currently active.
    // Agent owns no worker thread, so the caller remains responsible for
    // joining the thread that called sendUserMessage().
    void shutdown() noexcept;

    [[nodiscard]] bool turnInProgress() const noexcept;

    // Only for the thread that runs turns, for example in an event handler.
    [[nodiscard]] const TurnRecord& turnRecord() const { return turn_record_; }

    // The ID that resumes this conversation, or nothing until
    // initializeConversation() has saved it.
    [[nodiscard]] std::optional<std::string> conversationId() const;

    // The model and reasoning effort of the next request. Unlike status(),
    // these can be read during a turn, for example by a tool.
    [[nodiscard]] Provider provider() const { return config_.provider; }
    [[nodiscard]] std::string model() const;
    [[nodiscard]] std::string reasoningEffort() const;

private:
    static constexpr std::string_view interrupted_message = "Turn was interrupted";

    struct ModelResponse {
        AgentResponse response;
        std::vector<std::string> output_items;
        std::string turn_state;
    };

    std::expected<std::stop_token, std::string> beginOperation();
    void installResumed(ResumedConversation resumed, ConversationFile file);
    std::expected<void, std::string> openConversation(const std::filesystem::path& path, bool keep_model);
    // Applies a catalog model and its context limits. Returns false when the catalog lacks it.
    bool useModel(std::string_view model);
    std::expected<AgentResponse, std::string> requestWithToolExecution(std::stop_token stop_token,
                                                                       std::string_view turn_id,
                                                                       std::size_t& turn_start,
                                                                       std::string_view snapshot);
    std::expected<AgentResponse, std::string> request(std::stop_token stop_token, std::string_view turn_id);
    [[nodiscard]] std::vector<std::string> requestHeaders(bool emit_events) const;
    // `received` is what the model sent, also when the request fails after part of it.
    std::expected<void, std::string> performRequest(const std::string& request_body, std::stop_token stop_token,
                                                    std::string_view turn_id, bool emit_events,
                                                    ModelResponse& received);
    std::expected<std::string, std::string> requestSummary(std::span<const std::string> items,
                                                           std::stop_token stop_token);
    std::expected<void, std::string> compactContext(std::stop_token stop_token, std::size_t& protected_start,
                                                    bool force);
    // The input is the user instructions, then items. A summary request adds
    // final_item and forbids tool calls, but is otherwise the same, so the
    // server can reuse the prompt it cached for the conversation.
    std::expected<std::string, std::string> buildRequestBody(std::span<const std::string> items,
                                                             std::string_view final_item = {}) const;
    // The size of the history and the user instructions message.
    [[nodiscard]] ContextUsage contextUsage() const;
    // Refuses `action` while a turn is running. The caller holds turn_mutex_.
    [[nodiscard]] std::expected<void, std::string> requireIdle(std::string_view action) const;
    HookTurn hookTurn(std::string_view id, const std::stop_token& token) const;
    // Adds a queued steering message to the turn unless a hook blocks it.
    void readSteer(const HookTurn& turn);
    void emitEvent(AgentEventType type, std::string_view turn_id, std::string_view text) const;

    AgentConfig config_;
    // config_.user_instructions as a user message item, or empty.
    std::string user_instructions_item_;
    ContextCompactor compactor_;
    AgentEventEmitter* events_ = nullptr;
    // What the model has seen of the conversation. Only the thread that runs
    // a turn changes it.
    struct Context {
        std::vector<std::string> items;
        std::vector<TurnBoundary> completed_turns;
        bool has_summary = false;
        std::uint64_t compaction_generation = 0;
        std::size_t reported_input_tokens = 0;
        std::string turn_state;
        std::uint64_t turn_number = 0;
    };
    Context context_;
    TurnRecord turn_record_;
    std::optional<ConversationFile> conversation_file_;
    bool conversation_initialized_ = false;
    Hooks hooks_{config_.provider};
    std::string_view session_source_ = "startup";
    // OpenAI installation id or Anthropic's optional, in-memory user metadata.
    std::string client_identity_;
    std::string session_id_;
    // For contextPercent(), which the UI thread calls during a turn.
    std::atomic<std::size_t> context_tokens_ = 0;

    mutable std::mutex turn_mutex_;
    bool turn_running_ = false;
    bool shutdown_requested_ = false;
    std::optional<std::stop_source> active_turn_stop_;
    // steer() may add to steer_ from a turn's start until takeSteer() finds it
    // empty after the turn.
    std::string steer_;
    bool steerable_ = false;
    bool interrupted_ = false;
};

}  // namespace microcodex
