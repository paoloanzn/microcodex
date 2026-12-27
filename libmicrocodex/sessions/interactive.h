// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/tools/ask_user_question.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"

namespace microcodex {

// Shows a session to its user: the terminal UI, or the JSON lines of `serve`.
class SessionView {
public:
    SessionView() = default;
    SessionView(const SessionView&) = delete;
    SessionView& operator=(const SessionView&) = delete;
    SessionView(SessionView&&) = delete;
    SessionView& operator=(SessionView&&) = delete;

    // An event of the running turn, called on the thread that runs it, or a
    // PullRequest, which has a thread of its own. All other calls come from the
    // thread that owns the session.
    virtual void turnEvent(const CodexEvent& event) = 0;

    virtual void show(const CodexEvent& event) = 0;
    virtual void openPicker(OpenPicker picker) = 0;
    // The turn asked these before it ended. Session::answer() replies.
    virtual void askQuestions(const std::vector<UserQuestion>& questions) = 0;
    // Session::busy() has changed. Every event of a turn comes between the two calls.
    virtual void busyChanged() = 0;

protected:
    ~SessionView() = default;
};

// An interactive session without its screen: the agent, the thread its turns
// run on, and what messages, slash commands and answers do. Every front end
// uses it, so a feature added here works in all of them.
class Session {
public:
    enum class Work : std::uint8_t { Turn, Compaction, Listing };

    // `commands` and `view` must outlive the session.
    Session(CodexApiConfig config, const SlashCommandRegistry& commands, SessionView& view);
    // Interrupts a running turn and waits for it.
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    // Creates or resumes the conversation and shows its history: the events its
    // turns had, without TurnStarted.
    std::expected<void, std::string> open();

    // Finishes work that has ended. With `may_start`, a background command that
    // ended then starts a turn. The main loop calls this over and over.
    void update(bool may_start);

    // Starts a turn, or steers the running one. Returns false while other work runs.
    bool send(std::string message);
    // Returns false when `line` does not name a slash command.
    bool runCommand(std::string_view line);
    // Sends one answer for each question last asked as the next message.
    std::expected<void, std::string> answer(const std::vector<std::string>& answers);
    void interrupt();

    [[nodiscard]] bool busy() const { return busy_; }
    // What the session does, or did last when it is not busy.
    [[nodiscard]] Work work() const { return work_; }
    // The user quit.
    [[nodiscard]] bool ended() const { return quit_; }

    [[nodiscard]] const SlashCommandRegistry& commands() const { return commands_; }

    struct Status {
        std::string model;
        std::string effort;
        bool fast = false;
        CodexApi::ContextUsage context{};
        std::size_t background_commands = 0;
    };
    // Also callable during a turn, from any thread.
    [[nodiscard]] Status status();

    // --- What slash commands do. See SlashCommand. ---

    // The agent itself. The worker thread owns it while the session is busy.
    CodexApi& agent() { return api_; }
    void openPicker(OpenPicker picker) { view_.openPicker(std::move(picker)); }
    // Replaces the text the user is writing, without sending it.
    void setDraft(std::string text) { show(CodexEventType::Draft, std::move(text)); }
    std::expected<void, std::string> newConversation();
    // Summarizes the conversation on the worker, without starting a user turn.
    void compact() { start(Work::Compaction); }
    // Goes back to just before turn `turn` and drafts its user message again.
    // With `fork`, that happens in a new conversation and this one stays as it
    // is. Without a turn it opens a picker of recent user messages. Without
    // `restore_files` it asks whether the files go back too, when the turn has
    // a workspace snapshot.
    std::expected<void, std::string> rewind(std::optional<std::uint64_t> turn, std::optional<bool> restore_files,
                                            bool fork);
    // Continues the saved conversation `id`. Without one it opens a picker of
    // this directory's conversations.
    std::expected<void, std::string> resume(std::string_view id);
    // Puts the last answer on the user's clipboard.
    std::expected<void, std::string> copyAnswer();
    void quit() { quit_ = true; }

private:
    void show(CodexEventType type, std::string text);
    std::expected<void, std::string> showSavedItem(const std::string& turn_id, const std::string& item);
    void reopen();
    void checkPullRequest(const std::stop_token& stop);

    // The worker thread.
    void handleTurnEvent(const CodexEvent& event);
    void showReceipt(const std::string& turn_id);
    void start(Work work, std::string message = {});
    void awaitStart() const;
    std::expected<void, std::string> run(const std::string& message);
    void finish();

    std::expected<void, std::string> openFilledPicker(OpenPicker picker, std::string_view empty);
    std::expected<void, std::string> openTurnPicker(bool fork);
    void openConversationPicker();
    bool askToRestoreFiles(std::uint64_t target, bool fork);

    const SlashCommandRegistry& commands_;
    SessionView& view_;
    CodexEventEmitter events_;
    CodexApi api_;

    // Written by the worker, and read once it has ended.
    std::expected<void, std::string> result_;
    ConversationList conversations_;
    // The turn's last ask_user_question call, and its questions once it succeeded.
    CodexEvent question_call_{};
    std::vector<UserQuestion> asked_;
    // For the turn's receipt.
    bool used_tools_ = false;
    std::size_t failed_commands_ = 0;
    std::stop_token stopping_;

    // What answer() replies to.
    std::vector<UserQuestion> questions_;
    Work work_ = Work::Turn;
    // Set before the worker starts and cleared after it was joined, so the
    // worker can read it.
    bool busy_ = false;
    bool quit_ = false;
    std::atomic<bool> done_ = false;
    // The check of the pull request that runs, and when the next one is due.
    std::atomic<bool> checking_ = false;
    std::chrono::steady_clock::time_point next_check_;
    std::string pull_request_;
    // Destroyed first: they use the members above.
    std::jthread checker_;
    std::jthread worker_;
};

}  // namespace microcodex
