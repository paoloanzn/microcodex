// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/coding_agent_setup.h"

#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "libmicrocodex/instructions/agents_md.h"
#include "libmicrocodex/instructions/skill_discovery.h"
#include "libmicrocodex/instructions/system_prompt.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/registration.h"
#include "libmicrocodex/turns/codex_api.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

void setUpCodingAgent(CodexApiConfig& config, const bool interactive, std::string sub_agent_program) {
    config.instructions = std::string(codingAgentSystemPrompt());
    config.skills = discoverCodexSkills();
    config.instructions += availableSkillsInstructions(config.skills);
    config.user_instructions = loadInstructions();
    config.tool_connection = std::make_shared<ToolConnection>();
    config.tool_connection->sub_agent_program = std::move(sub_agent_program);
    auto tools = makeCodingTools(config.tool_connection, interactive);
    config.tools.insert(config.tools.begin(), tools.begin(), tools.end());
}

}  // namespace microcodex

MICROCODEX_SIZE_END
