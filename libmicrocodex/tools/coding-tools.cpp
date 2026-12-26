// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/coding-tools.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/concat.h"
#include "libmicrocodex/instructions/skills.h"
#include "libmicrocodex/instructions/system-prompt.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/sessions/builtin-registry.h"
#include "libmicrocodex/size-policy.h"
#include "libmicrocodex/tools/bash.h"
#include "libmicrocodex/tools/builtin-tool.h"
#include "libmicrocodex/tools/tool.h"
#include "libmicrocodex/turns/api.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

struct Registration {
    std::string_view name;
    const builtin::Definition& definition;
};

constexpr auto coding_tools = std::to_array<Registration>({
    {.name = "read", .definition = builtin::read_tool},
    {.name = "write", .definition = builtin::write_tool},
    {.name = "edit", .definition = builtin::edit_tool},
    {.name = "glob", .definition = builtin::glob_tool},
    {.name = "bash", .definition = builtin::bash_tool},
    {.name = "agent", .definition = builtin::agent_tool},
    {.name = "ask_user_question", .definition = builtin::ask_user_question_tool},
});
static_assert(builtin::distinctNames(coding_tools));

// One implementation of the public interface for every built-in signature.
// Entries and their definitions have static storage, even if a timed-out
// tool outlives the session that registered it.
class BuiltinTool final : public ToolBase {
public:
    BuiltinTool(const Registration& entry, std::shared_ptr<ToolConnection> connection)
        : entry_(entry), connection_(std::move(connection)) {}

    [[nodiscard]] std::string_view name() const override { return entry_.name; }
    [[nodiscard]] std::optional<std::chrono::seconds> timeout() const override { return entry_.definition.timeout; }
    [[nodiscard]] std::string toJsonString() const override {
        return detail::toolJsonString(
            {.name = name(), .description = entry_.definition.description, .parameters = entry_.definition.parameters});
    }

    [[nodiscard]] builtin::Result executeJson(const std::string_view arguments,
                                              const std::stop_token stop_token) const override {
        if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
        auto result = entry_.definition.execute(ToolArguments{arguments}, stop_token, *connection_);
        if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
        return result;
    }

private:
    const Registration& entry_;
    std::shared_ptr<ToolConnection> connection_;
};

}  // namespace

std::vector<std::shared_ptr<const ToolBase>> makeCodingTools(const std::shared_ptr<ToolConnection>& connection,
                                                             const bool interactive) {
    std::vector<std::shared_ptr<const ToolBase>> tools;
    for (const auto& entry : coding_tools) {
        if (entry.definition.starts_sub_agents && connection->sub_agent_program.empty()) continue;
        if (entry.definition.interactive_only && !interactive) continue;
        tools.push_back(std::make_shared<BuiltinTool>(entry, connection));
    }
    return tools;
}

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
