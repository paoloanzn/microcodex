// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace microcodex {

// The agent that starts a sub-agent. A new sub-agent takes over its settings.
// They can be read during a turn.
class SubAgentParent {
public:
    SubAgentParent() = default;
    SubAgentParent(const SubAgentParent&) = delete;
    SubAgentParent& operator=(const SubAgentParent&) = delete;
    SubAgentParent(SubAgentParent&&) = delete;
    SubAgentParent& operator=(SubAgentParent&&) = delete;

    // The model, reasoning effort, fast mode and context window settings of its
    // next request. Fast mode is empty and the window zero for the model's default.
    [[nodiscard]] virtual std::string model() const = 0;
    [[nodiscard]] virtual std::string reasoningEffort() const = 0;
    [[nodiscard]] virtual std::optional<bool> fastModeChoice() const = 0;
    [[nodiscard]] virtual std::size_t requestedContextWindow() const = 0;

protected:
    ~SubAgentParent() = default;
};

// Set in the environment of every sub-agent the agent tool starts.
constexpr const char* sub_agent_variable = "MICROCODEX_SUB_AGENT";

}  // namespace microcodex
