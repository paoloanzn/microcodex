// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/tools/bash.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/turns/codex_api.h"

namespace microcodex {

// The model of a coding agent when the user chose none.
inline constexpr std::string_view default_coding_model = "gpt-6.3-astra";

// What the built-in tools of one agent share with it. Give every agent its
// own: the CodexApi whose CodexApiConfig::tool_connection this is fills in
// `agent`, and closes `background` when it is destroyed.
struct ToolConnection {
    // The microcodex executable the agent tool starts for each sub-agent.
    // Sub-agents use the login that program saved.
    std::string sub_agent_program;
    // New sub-agents start on this agent's current model and effort.
    std::atomic<const CodexApi*> agent = nullptr;
    BackgroundCommands background;
};

// Creates the filesystem and command tools of a coding agent, and the agent
// tool when the connection names a sub_agent_program. `interactive` adds
// ask_user_question, which needs a user to answer it, so one-shot prompts leave
// it out. The tool definitions are immutable. Callers should still avoid
// overlapping filesystem mutations when executing their calls in parallel.
std::vector<std::shared_ptr<const ToolBase>> makeCodingTools(const std::shared_ptr<ToolConnection>& connection,
                                                             bool interactive);

// Provides the model instructions, the AGENTS.md files and the coding tools
// with a connection of their own. Everything in the result can be replaced,
// and tools can be added. Authentication is deliberately left to the caller.
// The arguments are as above; an empty program leaves out the agent tool.
CodexApiConfig makeCodingAgentConfig(std::string model, bool interactive, std::string sub_agent_program);

}  // namespace microcodex
