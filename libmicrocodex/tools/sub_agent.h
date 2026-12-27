// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <string>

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

    // The model, reasoning effort and context window setting of its next
    // request. The window is zero for the model's default.
    [[nodiscard]] virtual std::string model() const = 0;
    [[nodiscard]] virtual std::string reasoningEffort() const = 0;
    [[nodiscard]] virtual std::size_t requestedContextWindow() const = 0;

protected:
    ~SubAgentParent() = default;
};

// Whether the agent tool of another MicroCodex started this process. Such a
// process gets no ToolConnection::sub_agent_program, so sub-agents never nest.
bool isSubAgent();

}  // namespace microcodex
