// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "event-emitter.h"

#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace microcodex {

AgentEvent userMessageEvent(const std::string_view turn_id, std::string_view message) {
    const bool notice = message.starts_with("<turn_aborted>\n") || message.starts_with("<background_command>\n");
    if (notice) {
        message.remove_prefix(message.find('\n') + 1);
        message = message.substr(0, message.rfind('\n'));
    }
    return {.type = notice ? AgentEventType::Notice : AgentEventType::UserMessage,
            .turn_id = std::string(turn_id),
            .text = std::string(message)};
}

AgentEventEmitter::AgentEventEmitter(AgentEventHandler handler) : handler_(std::move(handler)) {}

void AgentEventEmitter::setHandler(AgentEventHandler handler) {
    const std::lock_guard lock(mutex_);
    handler_ = std::move(handler);
}

void AgentEventEmitter::clearHandler() {
    const std::lock_guard lock(mutex_);
    handler_ = {};
}

void AgentEventEmitter::emit(const AgentEvent& event) const noexcept {
    try {
        AgentEventHandler handler;
        {
            const std::lock_guard lock(mutex_);
            handler = handler_;
        }
        if (!handler) {
            return;
        }

        // Invoke outside the mutex. A handler may replace itself or ask
        // Agent to interrupt the active turn without deadlocking here.
        handler(event);
        // Presentation code must not be able to corrupt conversation state
        // or strand an in-flight turn by throwing through the emitter.
        // NOLINTNEXTLINE(bugprone-empty-catch): handler failures are deliberately dropped.
    } catch (...) {}
}

}  // namespace microcodex
