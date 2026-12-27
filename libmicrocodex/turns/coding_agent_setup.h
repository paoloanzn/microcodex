// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <string_view>

#include "libmicrocodex/turns/codex_api.h"

namespace microcodex {

// The model of a coding agent when the user chose none.
inline constexpr std::string_view default_coding_model = "gpt-6.3-astra";

// Turns `config` into that of a coding agent: the model instructions, the AGENTS.md
// files and the coding tools, with a connection of their own, before the tools
// it has. The arguments are those of makeCodingTools(); an empty program leaves
// out the agent tool.
void setUpCodingAgent(CodexApiConfig& config, bool interactive, std::string sub_agent_program);

}  // namespace microcodex
