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

#include "libmicrocodex/conversations/jsonl-file.h"
#include "libmicrocodex/sessions/slash-command.h"
#include "libmicrocodex/tools/ask-user-question.h"
#include "libmicrocodex/turns/api.h"
#include "libmicrocodex/turns/event-emitter.h"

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
    // The user quit, or a signal asked the program to end.
    [[nodiscard]] bool ended() const;

    [[nodiscard]] const SlashCommandRegistry& commands() const { return commands_; }

    struct Status {
        std::string model;
        std::string effort;
        CodexApi::ContextUsage context{};
        std::size_t background_commands = 0;
    };
    // Also callable during a turn, from any thread.
    [[nodiscard]] Status status();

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

    void openPicker(OpenPicker picker, std::string_view empty);
    void openTurnPicker(bool fork);
    void openConversationPicker();
    bool askToRestoreFiles(std::uint64_t target, bool fork);

    // Carry out what a slash command decided, one function for each effect.
    void apply(ShowNotice& notice) { show(CodexEventType::Notice, std::move(notice.text)); }
    void apply(ShowError& error) { show(CodexEventType::Error, std::move(error.text)); }
    void apply(SetComposerText& draft) { show(CodexEventType::Draft, std::move(draft.text)); }
    void apply(const Quit& /*quit*/) { quit_ = true; }
    void apply(const ResetConversation& reset);
    void apply(const CompactConversation& /*compact*/) { start(Work::Compaction); }
    void apply(const RewindConversation& rewind);
    void apply(const ResumeConversation& resume);
    void apply(const CopyAnswer& copy);
    void apply(const StopBackgroundCommand& stop);
    void apply(OpenPicker& picker) { view_.openPicker(std::move(picker)); }
    void apply(UpdateApi& update);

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
