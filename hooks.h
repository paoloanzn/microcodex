// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "event-emitter.h"
#include "model-catalog.h"
#include "response-item.h"

namespace microcodex {

struct UpdateApi;

struct HookTurn {
    std::string_view session;
    std::string_view turn;
    std::string_view model;
    std::string_view transcript;
    AgentEventEmitter* events;
    const std::stop_token& token;
    static void addItem(std::vector<std::string>& items, std::string&& item);
    static void cancel(std::stop_source& source);
};

enum class HookKind : std::uint8_t { SessionStart, UserPromptSubmit, PreToolUse, PostToolUse, Stop };

struct HookEvent {
    HookKind name;
    // The session source, submitted prompt or final assistant message.
    std::string_view text;
    const ToolCall* tool = nullptr;
    std::string_view output;
    bool stop_active = false;
};

// Only the turn coordinator dispatches hooks. Tool workers may outlive
// their session and must never retain a reference to it.
class Hooks {
public:
    explicit Hooks(Provider provider);
    ~Hooks();
    Hooks(const Hooks&) = delete;
    Hooks& operator=(const Hooks&) = delete;
    Hooks(Hooks&&) = delete;
    Hooks& operator=(Hooks&&) = delete;

    [[nodiscard]] bool configured() const;
    static UpdateApi command(std::string_view arguments);
    std::string checkSubmission(const HookTurn& turn, std::string_view& source, std::string_view message);
    bool continueAfterStop(const HookTurn& turn, std::string_view message, bool active,
                           std::vector<std::string>& items);

    std::expected<std::string, std::string> review(std::string_view arguments);
    // Returns the blocking reason. Only an allowed PreToolUse can change the input.
    std::string run(const HookTurn& turn, const HookEvent& event, std::string* input = nullptr);
    void appendContext(const HookTurn& turn, std::vector<std::string>& items);
    void reset();

private:
    struct State;
    Provider provider_;
    std::unique_ptr<State> state_;
};

}  // namespace microcodex
