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

CodexApiConfig makeCodingAgentConfig(std::string model, const bool interactive, std::string sub_agent_program) {
    CodexApiConfig config;
    config.model = std::move(model);
    config.instructions = std::string(codingAgentSystemPrompt());
    config.instructions += availableSkillsInstructions();
    config.user_instructions = loadInstructions();
    config.tool_connection = std::make_shared<ToolConnection>();
    config.tool_connection->sub_agent_program = std::move(sub_agent_program);
    config.tools = makeCodingTools(config.tool_connection, interactive);
    return config;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
