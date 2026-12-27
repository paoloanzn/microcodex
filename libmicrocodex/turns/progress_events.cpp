// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/progress_events.h"

#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace microcodex {

CodexEvent userMessageEvent(const std::string_view turn_id, std::string_view message) {
    const bool notice = message.starts_with("<turn_aborted>\n") || message.starts_with("<background_command>\n");
    if (notice) {
        message.remove_prefix(message.find('\n') + 1);
        message = message.substr(0, message.rfind('\n'));
    }
    return {.type = notice ? CodexEventType::Notice : CodexEventType::UserMessage,
            .turn_id = std::string(turn_id),
            .text = std::string(message)};
}

CodexEventEmitter::CodexEventEmitter(CodexEventHandler handler) : handler_(std::move(handler)) {}

void CodexEventEmitter::setHandler(CodexEventHandler handler) {
    const std::lock_guard lock(mutex_);
    handler_ = std::move(handler);
}

void CodexEventEmitter::clearHandler() {
    const std::lock_guard lock(mutex_);
    handler_ = {};
}

void CodexEventEmitter::emit(const CodexEvent& event) const noexcept {
    try {
        CodexEventHandler handler;
        {
            const std::lock_guard lock(mutex_);
            handler = handler_;
        }
        if (!handler) {
            return;
        }

        // Invoke outside the mutex. A handler may replace itself or ask
        // CodexApi to interrupt the active turn without deadlocking here.
        handler(event);
        // Presentation code must not be able to corrupt conversation state
        // or strand an in-flight turn by throwing through the emitter.
        // NOLINTNEXTLINE(bugprone-empty-catch): handler failures are deliberately dropped.
    } catch (...) {}
}

}  // namespace microcodex
