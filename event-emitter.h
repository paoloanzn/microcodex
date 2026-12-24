// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "edit.h"

namespace microcodex {

enum class AgentEventType : std::uint8_t {
    TurnStarted,
    TextDelta,
    ToolStarted,
    ToolFinished,
    TurnCompleted,
    TurnInterrupted,
    Error,
    HookMessage,
    UserMessage,
    // What a Session tells its view about itself.
    Conversation,
    Notice,
    Status,
    Draft,
    Copy,
    PullRequest,
};

// Events are intentionally plain data so a UI can copy them into
// its own event queue without depending on Agent internals.
//
// text contains an assistant delta, tool arguments, tool output, final
// response, interruption reason, error, or the user's message depending on type.
// UserMessage has no turn_id when its message starts the next turn. For
// Conversation, which replaces everything shown before it, text is the ID. A
// Status is a Notice that only matters until the next one, and a Draft is a
// message for the user to edit. The text of a Copy goes to the clipboard. A
// PullRequest is the current branch's pull request and its state, or empty.
// call_id and tool_name are populated only for tool events. succeeded is
// meaningful only for ToolFinished. A successful edit also carries compact
// display data so the UI does not have to parse the model-facing tool output.
struct AgentEvent {
    AgentEventType type;
    std::string turn_id;
    std::string call_id;
    std::string tool_name;
    std::string text;
    std::shared_ptr<const EditResult> edit = nullptr;
    bool succeeded = true;
};

// The event that shows `message`: a UserMessage, or a Notice for one that the
// session wrote to the model in the user's place.
AgentEvent userMessageEvent(std::string_view turn_id, std::string_view message);

using AgentEventHandler = std::function<void(const AgentEvent&)>;

// This is the one-way boundary from Agent to its consumer. Commands
// travel in the opposite direction through explicit Agent methods.
class AgentEventEmitter {
public:
    AgentEventEmitter() = default;
    explicit AgentEventEmitter(AgentEventHandler handler);

    ~AgentEventEmitter() = default;
    AgentEventEmitter(const AgentEventEmitter&) = delete;
    AgentEventEmitter& operator=(const AgentEventEmitter&) = delete;
    AgentEventEmitter(AgentEventEmitter&&) = delete;
    AgentEventEmitter& operator=(AgentEventEmitter&&) = delete;

    void setHandler(AgentEventHandler handler);
    void clearHandler();
    void emit(const AgentEvent& event) const noexcept;

private:
    mutable std::mutex mutex_;
    AgentEventHandler handler_;
};

}  // namespace microcodex
