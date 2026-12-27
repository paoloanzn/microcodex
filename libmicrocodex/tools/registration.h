// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "libmicrocodex/command_execution/user_shell.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/sub_agent.h"

namespace microcodex {

// What the built-in tools of one agent share with it. Give every agent its
// own: the CodexApi whose CodexApiConfig::tool_connection this is fills in
// `agent`, and closes `background` when it is destroyed.
struct ToolConnection {
    // The microcodex executable the agent tool starts for each sub-agent.
    // Sub-agents use the login that program saved.
    std::string sub_agent_program;
    // New sub-agents start on this agent's current model and effort.
    std::atomic<const SubAgentParent*> agent = nullptr;
    BackgroundCommands background;
};

// Creates the filesystem and command tools of a coding agent, and the agent
// tool when the connection names a sub_agent_program. `interactive` adds
// ask_user_question, which needs a user to answer it, so one-shot prompts leave
// it out. The tool definitions are immutable. Callers should still avoid
// overlapping filesystem mutations when executing their calls in parallel.
std::vector<std::shared_ptr<const ToolBase>> makeCodingTools(const std::shared_ptr<ToolConnection>& connection,
                                                             bool interactive);

}  // namespace microcodex

namespace microcodex::builtin {

// Validate the full registry, including entries not enabled in this session.
// Dynamically supplied extensions still need their own runtime checks.
template <typename Entry, std::size_t Count>
consteval bool distinctNames(const std::array<Entry, Count>& entries) {
    for (std::size_t index = 0; index < Count; ++index) {
        const auto name = entries.at(index).name;
        if (name.empty()) return false;
        for (std::size_t prior = 0; prior < index; ++prior) {
            if (name == entries.at(prior).name) return false;
        }
    }
    return true;
}

}  // namespace microcodex::builtin
