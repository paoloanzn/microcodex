// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <exception>
#include <expected>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "api.h"

namespace microcodex::detail {

// The UI and serve both consume the response through events. Only the
// completion status crosses back to their main loop. The owner must outlive
// this slot and cancel via CodexApi::interrupt() or shutdown().
class TurnWorker {
public:
    explicit TurnWorker(CodexApi& api) : api_(api) {}

    // Active until collected, even after the last event has been emitted.
    [[nodiscard]] bool active() const { return worker_.joinable(); }
    [[nodiscard]] bool ready() const { return active() && done_.load(); }

    // No message requests compaction. Serve may reuse the slot after the
    // previous API operation has ended but before its thread has exited.
    void start(std::optional<std::string> message) {
        wait();
        done_ = false;
        failure_ = nullptr;
        worker_ = std::jthread([this, message = std::move(message)]() mutable {
            // A steering message the turn ended without reading starts the next one.
            try {
                while (true) {
                    result_ = run(message);
                    message = api_.takeSteer();
                    if (message->empty()) break;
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

private:
    [[nodiscard]] std::expected<void, std::string> run(const std::optional<std::string>& message) const {
        if (!message) return api_.compactConversation();
        auto response = api_.sendUserMessage(*message);
        if (!response) return std::unexpected(std::move(response.error()));
        return {};
    }

    CodexApi& api_;
    std::expected<void, std::string> result_;
    std::exception_ptr failure_;
    std::atomic<bool> done_{false};
    // Destroy first: join before destroying anything the worker writes.
    std::jthread worker_;
};

}  // namespace microcodex::detail
