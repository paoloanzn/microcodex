// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "agent/event-emitter.h"

#include <memory>
#include <mutex>
#include <utility>

namespace microcodex {

// The emitter's state. The header shows only the public interface, so
// changes here never touch event-emitter.h or its users.
struct CodexEventEmitter::Impl {
    std::mutex mutex;
    CodexEventHandler handler;
};

CodexEventEmitter::CodexEventEmitter() : impl_(std::make_unique<Impl>()) {}
CodexEventEmitter::CodexEventEmitter(CodexEventHandler handler) : CodexEventEmitter() {
    impl_->handler = std::move(handler);
}
CodexEventEmitter::~CodexEventEmitter() = default;

void CodexEventEmitter::setHandler(CodexEventHandler handler) {
    const std::lock_guard lock(impl_->mutex);
    impl_->handler = std::move(handler);
}

void CodexEventEmitter::clearHandler() {
    const std::lock_guard lock(impl_->mutex);
    impl_->handler = {};
}

void CodexEventEmitter::emit(const CodexEvent& event) const noexcept {
    try {
        CodexEventHandler handler;
        {
            const std::lock_guard lock(impl_->mutex);
            handler = impl_->handler;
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
