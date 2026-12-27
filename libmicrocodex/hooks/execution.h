// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/hooks/discovery.h"

namespace microcodex {

struct HookTurn {
    std::string_view session;
    std::string_view turn;
    std::string_view model;
    std::string_view transcript;
    // Shows the user what a hook said during a turn, unless it is null.
    void (*show_message)(const void* listener, std::string_view turn, std::string_view text);
    const void* listener;
    const std::stop_token& token;
};

// Only the turn coordinator dispatches hooks. Tool workers may outlive
// their session and must never retain a reference to it.
class Hooks {
public:
    // Without `enabled` there never are any hooks.
    explicit Hooks(bool enabled = true);
    ~Hooks();
    Hooks(const Hooks&) = delete;
    Hooks& operator=(const Hooks&) = delete;
    Hooks(Hooks&&) = delete;
    Hooks& operator=(Hooks&&) = delete;

    [[nodiscard]] bool configured() const;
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
    std::unique_ptr<State> state_;
};

}  // namespace microcodex
