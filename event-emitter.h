// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "edit.h"

namespace microcodex {

enum class CodexEventType : std::uint8_t {
    TurnStarted,
    TextDelta,
    ToolStarted,
    ToolFinished,
    TurnCompleted,
    TurnInterrupted,
    Error,
    HookMessage,
    Steered,
};

// Events are intentionally plain data so a UI can copy them into
// its own event queue without depending on CodexApi internals.
//
// text contains an assistant delta, tool arguments, tool output, final
// response, interruption reason, error, or steering message depending on type.
// Steered has no turn_id when its message starts the next turn. call_id and
// tool_name are populated only for tool events. succeeded is meaningful
// only for ToolFinished. A successful edit also carries compact display
// data so the UI does not have to parse the model-facing tool output.
struct CodexEvent {
    CodexEventType type;
    std::string turn_id;
    std::string call_id;
    std::string tool_name;
    std::string text;
    std::shared_ptr<const EditResult> edit = nullptr;
    bool succeeded = true;
};

using CodexEventHandler = std::function<void(const CodexEvent&)>;

// This is the one-way boundary from CodexApi to its consumer. Commands
// travel in the opposite direction through explicit CodexApi methods.
class CodexEventEmitter {
public:
    CodexEventEmitter() = default;
    explicit CodexEventEmitter(CodexEventHandler handler);

    ~CodexEventEmitter() = default;
    CodexEventEmitter(const CodexEventEmitter&) = delete;
    CodexEventEmitter& operator=(const CodexEventEmitter&) = delete;
    CodexEventEmitter(CodexEventEmitter&&) = delete;
    CodexEventEmitter& operator=(CodexEventEmitter&&) = delete;

    void setHandler(CodexEventHandler handler);
    void clearHandler();
    void emit(const CodexEvent& event) const noexcept;

private:
    mutable std::mutex mutex_;
    CodexEventHandler handler_;
};

}  // namespace microcodex
