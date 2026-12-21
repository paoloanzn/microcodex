// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "event-emitter.h"
#include "response-item.h"

namespace microcodex {

struct UpdateApi;

struct HookTurn {
    std::string_view session;
    std::string_view turn;
    std::string_view model;
    std::string_view transcript;
    CodexEventEmitter* events;
    const std::stop_token& token;
};

struct HookEvent {
    std::string_view name;
    // The session source, submitted prompt or final assistant message.
    std::string_view text;
    const CodexToolCall* tool = nullptr;
    std::string_view output;
    bool stop_active = false;
};

struct HookDecision {
    std::string block;
    std::string updated_input;
    bool stop = false;
};

// Only the turn coordinator dispatches hooks. Tool workers may outlive
// their session and must never retain a reference to it.
class Hooks {
public:
    Hooks();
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
    HookDecision run(const HookTurn& turn, const HookEvent& event);
    void appendContext(const HookTurn& turn, std::vector<std::string>& items);
    void reset();

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace microcodex
