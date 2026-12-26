// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/coding-tools.h"

#ifdef __APPLE__
#include <mach-o/dyld.h>

#include <cstdint>
#endif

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

std::expected<std::string, std::string> executablePath() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        return std::unexpected("Could not find the MicroCodex executable");
    }
    path.resize(path.find('\0'));
    return path;
#else
    return "/proc/self/exe";
#endif
}

namespace {

// Set in the environment of every sub-agent the agent tool starts.
constexpr std::string_view sub_agent_variable = "MICROCODEX_SUB_AGENT";
// How much of a failed sub-agent's stderr its result keeps, from the end.
constexpr std::size_t agent_error_tail_bytes = 4096;
constexpr std::string_view conversation_line_prefix = "[conversation ";

// The session whose model and effort new sub-agents start on. A process runs
// one CodexApi, connected before its first turn starts any tool thread.
const CodexApi* parent_session = nullptr;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

// What an agent tool call asks for. Everything but the task may be empty.
struct AgentRequest {
    std::string task;
    std::string agent_id;
    std::string model;
    std::string effort;
};

// The command that starts a sub-agent for a request, or resumes one.
std::expected<std::vector<std::string>, std::string> agentCommand(AgentRequest request) {
    auto& [task, agent_id, model, effort] = request;
    if (task.empty()) return std::unexpected("task must not be empty");
    if (!effort.empty()) TRY_VOID(validateReasoningEffort(effort, "effort"));
    // A new sub-agent starts on the parent's model; a follow-up keeps its
    // own unless the call names one.
    if (parent_session != nullptr) {
        if (model.empty() && agent_id.empty()) model = parent_session->model();
        if (effort.empty()) effort = parent_session->reasoningEffort();
    }
    TRY(executable, executablePath());

    std::vector<std::string> command{std::move(executable)};
    for (auto [flag, value] :
         {std::pair{"--model", &model}, std::pair{"--effort", &effort}, std::pair{"resume", &agent_id}}) {
        if (value->empty()) continue;
        command.emplace_back(flag);
        command.push_back(std::move(*value));
    }
    command.push_back(std::move(task));
    return command;
}

// Removes the "[conversation ID]" line a sub-agent ends its stderr with and
// returns the ID, or nothing when the sub-agent ended before saving one.
std::optional<std::string> takeConversationId(std::string& stderr_text) {
    const std::size_t start = stderr_text.rfind(conversation_line_prefix);
    if (start == std::string::npos || (start > 0 && stderr_text[start - 1] != '\n') || !stderr_text.ends_with("]\n")) {
        return std::nullopt;
    }
    const std::size_t id_start = start + conversation_line_prefix.size();
    std::string id = stderr_text.substr(id_start, stderr_text.size() - 2 - id_start);
    stderr_text.resize(start);
    return id;
}

}  // namespace

namespace builtin {
namespace {

constexpr std::array agent_parameters{
    text("task", "Everything the sub-agent needs to know: it sees none of this conversation."),
    optionalText("agent_id", "The agent_id of an earlier result, to send that sub-agent a follow-up."),
    optionalText("model", "Defaults to your model; a follow-up keeps the sub-agent's model."),
    optionalText("effort", "Reasoning effort, one of the --effort values. Defaults to yours."),
};

std::expected<std::string, std::string> runAgent(std::string task, std::string agent_id, std::string model,
                                                 std::string effort, const std::stop_token stop_token) {
    TRY(command, agentCommand({.task = std::move(task),
                               .agent_id = std::move(agent_id),
                               .model = std::move(model),
                               .effort = std::move(effort)}));
    // /context may have changed the context window since the start.
    std::array variables{
        std::string(sub_agent_variable) + "=1",
        "MICROCODEX_CONTEXT_WINDOW_TOKENS=" +
            std::to_string(parent_session == nullptr ? 0 : parent_session->requestedContextWindow()),
    };
    TRY(result, runProgram(command, stop_token, variables));

    std::string_view answer = result.output;
    if (answer.ends_with('\n')) answer.remove_suffix(1);
    const std::optional<std::string> id = takeConversationId(result.errors);
    const std::string_view errors(result.errors);
    std::string output;
    json::append(output, R"({"agent_id":$,"answer":$,"exit_code":$)", id, answer, result.error_code);
    if (result.error_code != 0) {
        json::append(output, R"(,"error":$)",
                     errors.substr(errors.size() - std::min(errors.size(), agent_error_tail_bytes)));
    }
    return output + '}';
}

}  // namespace

constexpr Definition agent_tool{
    .description =
        "Start a sub-agent: a separate MicroCodex session with your tools and working directory. It works on the "
        "task on its own and returns its final answer and an agent_id. Only use it when the user explicitly asks "
        "for sub-agents, delegation or parallel agents. Several agent calls in one response run in parallel, so "
        "never give two of them the same files to edit. Pass agent_id to send a sub-agent a follow-up with its "
        "conversation kept.",
    .parameters = schema<agent_parameters>,
    .execute = execute<runAgent, agent_parameters>,
    // Never nest sub-agents. Each runs a whole turn with its own tool limits.
    .parent_only = true,
    .timeout = std::chrono::seconds(0),
};

}  // namespace builtin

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
    explicit BuiltinTool(const Registration& entry) : entry_(entry) {}

    [[nodiscard]] std::string_view name() const override { return entry_.name; }
    [[nodiscard]] std::optional<std::chrono::seconds> timeout() const override { return entry_.definition.timeout; }
    [[nodiscard]] std::string toJsonString() const override {
        return detail::toolJsonString(
            {.name = name(), .description = entry_.definition.description, .parameters = entry_.definition.parameters});
    }

    [[nodiscard]] builtin::Result executeJson(const std::string_view arguments,
                                              const std::stop_token stop_token) const override {
        if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
        auto result = entry_.definition.execute(ToolArguments{arguments}, stop_token);
        if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
        return result;
    }

private:
    const Registration& entry_;
};

}  // namespace

std::vector<std::shared_ptr<const ToolBase>> makeCodingTools(const bool interactive) {
    std::vector<std::shared_ptr<const ToolBase>> tools;
    for (const auto& entry : coding_tools) {
        if (entry.definition.parent_only && isSubAgent()) continue;
        if (entry.definition.interactive_only && !interactive) continue;
        tools.push_back(std::make_shared<BuiltinTool>(entry));
    }
    return tools;
}

void connectAgentTool(const CodexApi& api) { parent_session = &api; }

bool isSubAgent() {
    const char* value = std::getenv(std::string(sub_agent_variable).c_str());
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

CodexApiConfig makeCodingAgentConfig(std::string model, const bool interactive) {
    CodexApiConfig config;
    config.model = std::move(model);
    config.instructions = std::string(codingAgentSystemPrompt());
    config.instructions += availableSkillsInstructions();
    config.user_instructions = loadInstructions();
    config.tools = makeCodingTools(interactive);
    return config;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
