// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <csignal>
#include <cstdint>
#include <exception>
#include <expected>
#include <string>
#include <thread>
#include <utility>

#include "api.h"
#include "conversation.h"

namespace microcodex::detail {

// Set when SIGHUP or SIGTERM asks the session to end. A main loop that looks
// at it returns normally, which stops the background commands. The commands
// would outlive a session that the signal killed.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): a signal handler can reach nothing else.
inline volatile std::sig_atomic_t end_requested = 0;

inline void watchEndRequests() {
    for (const int signal_number : {SIGHUP, SIGTERM}) {
        // A signal ignored on entry, as SIGHUP is under nohup, stays ignored.
        if (std::signal(signal_number, [](int /*signal*/) { end_requested = 1; }) == SIG_IGN) {
            static_cast<void>(std::signal(signal_number, SIG_IGN));
        }
    }
}

enum class Work : std::uint8_t {
    Turn,
    Compaction,
    ConversationList,
};

// The UI and serve both consume the response through events. Only the
// completion status and a conversation list cross back to their main loop. The owner must outlive
// this slot and cancel via CodexApi::interrupt() or shutdown().
class TurnWorker {
public:
    explicit TurnWorker(CodexApi& api) : api_(api) {}

    // Active until collected, even after the last event has been emitted.
    [[nodiscard]] bool active() const { return worker_.joinable(); }
    [[nodiscard]] bool ready() const { return active() && done_.load(); }

    // Only a turn has a message. Serve may reuse the slot after the previous
    // API operation has ended but before its thread has exited.
    void start(std::string message, const Work work = Work::Turn) {
        wait();
        done_ = false;
        failure_ = nullptr;
        worker_ = std::jthread([this, message = std::move(message), work = work]() mutable {
            // A steering message the turn ended without reading starts the next one.
            try {
                while (true) {
                    result_ = run(message, work);
                    message = api_.takeSteer();
                    if (message.empty()) break;
                    work = Work::Turn;
                }
            } catch (...) {
                failure_ = std::current_exception();
            }
            done_ = true;
        });
    }

    void wait() {
        if (active()) worker_.join();
    }

    std::expected<void, std::string> collect() {
        worker_.join();
        if (failure_) std::rethrow_exception(failure_);
        return std::move(result_);
    }

    // What Work::ConversationList found. Only valid after collect().
    ConversationList takeConversations() { return std::move(conversations_); }

private:
    [[nodiscard]] std::expected<void, std::string> run(const std::string& message, const Work work) {
        if (work == Work::Compaction) return api_.compactConversation();
        if (work == Work::ConversationList) {
            auto recent = listConversations(true);
            if (!recent) return std::unexpected(std::move(recent.error()));
            conversations_ = std::move(*recent);
            return {};
        }
        auto response = api_.sendUserMessage(message);
        if (!response) return std::unexpected(std::move(response.error()));
        return {};
    }

    CodexApi& api_;
    std::expected<void, std::string> result_;
    ConversationList conversations_;
    std::exception_ptr failure_;
    std::atomic<bool> done_{false};
    // Destroy first: join before destroying anything the worker writes.
    std::jthread worker_;
};

}  // namespace microcodex::detail
