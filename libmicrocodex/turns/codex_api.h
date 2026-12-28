// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libmicrocodex/command_execution/user_shell.h"
#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/instructions/skill_discovery.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/model_requests/response_stream.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/registration.h"
#include "libmicrocodex/tools/sub_agent.h"
#include "libmicrocodex/turns/context_compaction.h"
#include "libmicrocodex/turns/progress_events.h"

namespace microcodex {

struct CodexApiConfig {
    std::string access_token;
    std::string account_id;
    std::string model;
    std::string instructions;
    // The text of the AGENTS.md files. When set, every sampling request starts its
    // input with it as a user message. It is never added to the history or
    // saved, so a resumed conversation always uses the current files.
    std::string user_instructions;
    // The skills that a message can call with `$name`. See mentionedSkills().
    std::vector<SkillMetadata> skills;
    // User-facing thinking effort, one of reasoningEffortValues(). It is
    // sent as "reasoning": {"effort": ...}, except that "persistent" is sent
    // as "disabled" and "ultra" as "max".
    std::string reasoning_effort = "medium";
    // Whether the user turned fast mode on or off with --fast, MICROCODEX_FAST
    // or /fast. Without a choice, the catalog decides for each model. See
    // usesFastMode().
    std::optional<bool> fast_mode;
    std::string endpoint = "https://chatgpt.com/backend-api/codex/responses";
    long idle_timeout_seconds = 300;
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
    // real values are queried from /models before an online run. Keeping an
    // explicit fallback lets CodexApi initialize and load saved conversation
    // history without network access, even though it cannot sample a model.
    CompactionConfig compaction{
        .context_limit_tokens = 258'400,
        .compact_at_tokens = 244'800,
        .retained_context_tokens = 64'000,
    };
    // The /models catalog read at startup. setModel() accepts only these
    // models and takes their context limits from it. Empty when the catalog
    // could not be read, which makes setModel() refuse every model.
    std::vector<ModelContextLimits> models;
    // The context window asked for with MICROCODEX_CONTEXT_WINDOW_TOKENS or
    // /context, for every model. Zero uses each model's default.
    std::size_t context_window_tokens = 0;
    // MICROCODEX_COMPACT_AT_TOKENS. When set, it replaces the catalog's
    // compaction threshold for every model, including after setModel().
    std::optional<std::size_t> compact_at_tokens_override;
    // Whether more turns can follow one. Without them, a context that is
    // compacted in the background when a turn ends would never be used.
    bool interactive = false;
    bool persist_conversation = true;
    // Mark the saved conversation as a sub-agent's, so it is not offered to resume.
    bool sub_agent = false;
    // Save a workspace snapshot before each saved turn, when the working
    // directory is in a git work tree, so /rewind and /fork can restore files.
    // MICROCODEX_WORKSPACE_SNAPSHOTS=0 turns it off; sub-agents never take one.
    bool workspace_snapshots = true;
    // Run the user's trusted command hooks. See Hooks.
    bool command_hooks = true;
    std::optional<std::string> resume_conversation;
    std::vector<std::shared_ptr<const ToolBase>> tools;
    // What makeCodingTools() made the built-in tools with, or nothing without them.
    std::shared_ptr<ToolConnection> tool_connection;
};

// Reads the /models catalog into `config`, and renews the login first when the
// server refuses the access token. An error also says when the catalog lacks
// config.model. The built-in limits stay until selectModel().
std::expected<void, std::string> loadModelCatalog(CodexApiConfig& config);

// Sets the model and the context limits it gets with the window and threshold
// overrides. Returns false, changing nothing, when the catalog lacks the model.
bool selectModel(CodexApiConfig& config, std::string_view model);

// Whether requests ask for fast mode: the user's choice, or else the model's
// default. Never for a model that has no fast mode in the catalog.
bool usesFastMode(const CodexApiConfig& config);

// Settings and context usage reported by CodexApi::status().
struct CodexApiStatus {
    std::string model;
    std::string reasoning_effort;
    bool fast_mode = false;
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
    // The current context window, and the model's default and maximum. All are
    // zero when the catalog does not list the model.
    std::size_t context_window_tokens = 0;
    std::size_t default_context_window_tokens = 0;
    std::size_t maximum_context_window_tokens = 0;
};

// What the running turn, or the last one, started from and has used.
struct TurnRecord {
    std::string snapshot;  // empty when the turn has no workspace snapshot
    std::size_t new_tokens = 0;
};

// A synchronous, stateful Codex conversation. sendUserMessage() owns the
// complete model/tool loop and returns only when the turn completes, fails,
// or is interrupted. A future UI should call it on one worker thread.
class CodexApi final : public SubAgentParent {
public:
    explicit CodexApi(CodexApiConfig config);

    // The emitter must outlive this CodexApi. It is output-only: commands
    // and cancellation always travel through explicit methods below.
    CodexApi(CodexApiConfig config, CodexEventEmitter& events);

    // Stops the background commands. No turn may be running.
    ~CodexApi();
    CodexApi(const CodexApi&) = delete;
    CodexApi& operator=(const CodexApi&) = delete;
    CodexApi(CodexApi&&) = delete;
    CodexApi& operator=(CodexApi&&) = delete;

    std::expected<CodexApiResponse, std::string> sendUserMessage(std::string_view message);

    // Creates or resumes durable conversation state. sendUserMessage() also
    // calls this lazily, while interactive clients call it before rendering.
    std::expected<void, std::string> initializeConversation();

    std::expected<std::vector<SavedTurn>, std::string> readHistoryBefore(std::size_t cursor,
                                                                         std::size_t maximum_bytes) const;
    [[nodiscard]] std::size_t savedTurnCount() const;

    // Compacts all completed turns without sending a user message. Like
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
    struct ContextUsage {
        std::size_t tokens;
        std::size_t limit;
        std::size_t window;  // Zero when the catalog has no entry for the model.
        std::size_t percent;
    };
    [[nodiscard]] ContextUsage contextUsage();

    // These are rejected while a turn is running, because the worker thread
    // reads the configuration and the context during a turn.
    std::expected<CodexApiStatus, std::string> status() const;
    std::expected<void, std::string> setReasoningEffort(std::string effort);
    // Turns fast mode on or off for the following turns, also after setModel().
    // An error when the current model has none to turn on. It is not saved.
    std::expected<void, std::string> setFastMode(bool on);
    // Switches the following turns to a catalog model and applies its context
    // limits. The change is saved in the conversation file, so a resumed
    // conversation continues with it.
    std::expected<void, std::string> setModel(std::string_view model);
    // Changes CodexApiConfig::context_window_tokens. It is not saved.
    std::expected<void, std::string> setContextWindow(std::size_t tokens);

    // The commands that the bash tool started with background set and that
    // still run, oldest first. Both can be called during a turn.
    [[nodiscard]] std::vector<BackgroundCommand> backgroundCommands() const;
    // See BackgroundCommands::stop().
    [[nodiscard]] bool stopBackgroundCommand(pid_t pid) const;

    // Prevents future turns and interrupts one that is currently active.
    // CodexApi owns no worker thread, so the caller remains responsible for
    // joining the thread that called sendUserMessage().
    void shutdown() noexcept;

    [[nodiscard]] bool turnInProgress() const noexcept;

    // Only for the thread that runs turns, for example in an event handler.
    [[nodiscard]] const TurnRecord& turnRecord() const { return turn_record_; }

    // The ID that resumes this conversation, or nothing until
    // initializeConversation() has saved it.
    [[nodiscard]] std::optional<std::string> conversationId() const;

    // Whether the next request uses fast mode. Like the settings below, it can
    // be read during a turn.
    [[nodiscard]] bool fastMode() const;

    // The model, reasoning effort, CodexApiConfig::fast_mode and
    // CodexApiConfig::context_window_tokens of the next request. Unlike
    // status(), these can be read during a turn, for example by a tool.
    [[nodiscard]] std::string model() const override;
    [[nodiscard]] std::string reasoningEffort() const override;
    [[nodiscard]] std::optional<bool> fastModeChoice() const override;
    [[nodiscard]] std::size_t requestedContextWindow() const override;

    // They stay as they are, so they can be read from any thread.
    [[nodiscard]] std::span<const SkillMetadata> skills() const { return config_.skills; }

private:
    static constexpr std::string_view interrupted_message = "Codex turn was interrupted";

    std::expected<std::stop_token, std::string> beginOperation();
    void installResumed(ResumedConversation resumed, ConversationFile file);
    std::expected<void, std::string> openConversation(const std::string& path, bool keep_model);
    // Applies a catalog model and its context limits. Returns false when the catalog lacks it.
    bool useModel(std::string_view model);
    std::expected<CodexApiResponse, std::string> requestWithToolExecution(std::stop_token stop_token,
                                                                          std::string_view turn_id,
                                                                          std::size_t& turn_start,
                                                                          std::string_view snapshot);
    std::expected<CodexApiResponse, std::string> request(std::stop_token stop_token, std::string_view turn_id);
    // `received` is what the model sent, also when the request fails after part of it.
    std::expected<void, std::string> performRequest(const std::string& request_body, std::stop_token stop_token,
                                                    std::string_view turn_id, bool emit_events,
                                                    ModelResponse& received);
    [[nodiscard]] std::vector<std::string> requestHeaders() const;

    // Why the context is compacted: it may have reached the threshold, a
    // request did not fit, or the user asked for it.
    enum class Compaction : std::uint8_t { Check, Overflow, Manual };
    // Compacts the items before `cut` when it is time to. `turn_start` is
    // where the running turn starts, and it moves with the items.
    std::expected<void, std::string> compactContext(std::stop_token stop_token, std::size_t& turn_start,
                                                    std::size_t cut, Compaction reason);
    // Returns the item that stands for `items`: the server's, or a summary
    // when the server cannot compact.
    std::expected<std::string, std::string> requestCompaction(std::span<const std::string> items,
                                                              std::stop_token stop_token);
    std::expected<void, std::string> installCompaction(std::string item, std::size_t cut, std::size_t& turn_start,
                                                       const std::stop_token& stop_token);
    // Takes the running turn back out of the context.
    void restoreContext(std::size_t turn_start);
    // Starts to compact the whole context on another thread when it is large
    // enough, so that the result is there before it is needed.
    void compactInBackground();
    // The input is the user instructions, then items. A compaction request
    // adds final_item, but is otherwise the same, so the server can reuse the
    // prompt it cached for the conversation. Only a summary forbids tool calls.
    std::expected<std::string, std::string> buildRequestBody(std::span<const std::string> items,
                                                             std::string_view final_item = {}) const;
    // The size of the history and the user instructions message.
    [[nodiscard]] std::size_t contextTokens() const;
    // Refuses `action` while a turn is running. The caller holds turn_mutex_.
    [[nodiscard]] std::expected<void, std::string> requireIdle(std::string_view action) const;
    HookTurn hookTurn(std::string_view id, const std::stop_token& token) const;
    // Adds a message to the context, and after it the skills it calls.
    void addUserMessage(std::string_view turn_id, std::string_view message);
    // Adds a queued steering message to the turn unless a hook blocks it.
    void readSteer(const HookTurn& turn);
    void emitEvent(CodexEventType type, std::string_view turn_id, std::string_view text) const;

    CodexApiConfig config_;
    // config_.user_instructions as a user message item, or empty.
    std::string user_instructions_item_;
    CodexEventEmitter* events_ = nullptr;
    // What the model has seen of the conversation. Only the thread that runs
    // a turn changes it.
    struct Context {
        std::vector<std::string> items;
        std::vector<TurnBoundary> completed_turns;
        // The items at the start that stand for compacted ones, and how many
        // items of the first turn after them they cover.
        std::size_t head = 0;
        std::uint64_t skipped_items = 0;
        std::uint64_t compaction_generation = 0;
        // A context is compacted in the background at most once.
        bool background_tried = false;
        std::size_t reported_input_tokens = 0;
        std::string turn_state;
        std::uint64_t turn_number = 0;
    };
    Context context_;
    // Once the running turn itself is compacted: its items that are no longer
    // in the context, and the context to return to if the turn fails.
    std::vector<std::string> compacted_turn_items_;
    std::optional<Context> context_before_turn_;
    // Cleared for a model or endpoint that cannot compact.
    bool server_compaction_ = true;
    TurnRecord turn_record_;
    std::optional<ConversationFile> conversation_file_;
    bool conversation_initialized_ = false;
    Hooks hooks_;
    std::string_view session_source_ = "startup";
    std::string installation_id_;
    std::string session_id_;
    // For contextUsage(), which the UI thread calls during a turn.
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

    // A compaction request on its own thread. It borrows nothing from the
    // conversation, which goes on meanwhile.
    struct BackgroundCompaction {
        // The compacted items are those before this index.
        std::size_t cut;
        std::string endpoint;
        std::vector<std::string> headers;
        std::string body;
        ModelResponse received;
        std::atomic<bool> done = false;
        // Destroyed first: it stops and joins the thread that uses the members above.
        std::jthread thread;
    };
    std::unique_ptr<BackgroundCompaction> background_;
};

}  // namespace microcodex
