// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/turns/coding_agent_setup.h"

// The C API on top of CodexApi and OAuthLogin. A function with an `error`
// reports exceptions there. The others only throw when memory runs out, which
// ends the process.

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/oauth_sign_in.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

// NOLINTBEGIN(readability-identifier-naming): the names are those of the C API.

struct microcodex_login {
    microcodex::OAuthLogin login;
};

struct microcodex_tool_call {
    std::string arguments;
    std::stop_token stop;
    std::expected<std::string, std::string> result = std::unexpected("The tool returned no output");
};

struct microcodex_config {
    std::string model{microcodex::default_coding_model};
    std::string reasoning_effort = "medium";
    std::optional<bool> fast_mode;
    std::optional<std::string> instructions;
    microcodex::OAuthCredentials credentials;
    std::string endpoint;
    std::vector<std::shared_ptr<const microcodex::ToolBase>> tools;
    bool coding_tools = false;
    std::string sub_agent_program;
    bool save_conversations = false;
    std::string resume_id;
};

struct microcodex_agent {
    microcodex_agent(microcodex::CodexApiConfig config, microcodex::CodexEventHandler handler)
        : events(std::move(handler)), api(std::move(config), events) {}

    microcodex::CodexEventEmitter events;
    microcodex::CodexApi api;
};

// NOLINTEND(readability-identifier-naming)

namespace microcodex {
namespace {

using Status = std::expected<void, std::string>;

std::string text(const char* string) { return string == nullptr ? std::string() : std::string(string); }

// A copy for the caller to free, or null when there is no memory for it.
char* copyString(const std::string_view string) {
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): C callers cannot use delete.
    auto* copy = static_cast<char*>(std::malloc(string.size() + 1));
    if (copy == nullptr) return nullptr;
    char* const end = std::ranges::copy(string, copy).out;
    *end = '\0';
    return copy;
}

// Runs `function`, which returns an std::expected, and hands its error to the C
// caller. Returns nothing after an error or an exception.
template <typename Function>
auto valueOrError(char** error,
                  const Function& function) noexcept -> std::optional<typename decltype(function())::value_type> {
    const auto fail = [error](const std::string_view message) {
        if (error != nullptr) *error = copyString(message);
    };
    try {
        auto result = function();
        if (result) return std::optional<typename decltype(function())::value_type>(std::move(*result));
        fail(result.error());
    } catch (const std::exception& exception) {
        fail(exception.what());
    } catch (...) {
        fail("Unknown error");
    }
    return std::nullopt;
}

template <typename Function>
bool succeeds(char** error, const Function& function) noexcept {
    return valueOrError(error,
                        [&function]() -> std::expected<bool, std::string> {
                            TRY_VOID(function());
                            return true;
                        })
        .has_value();
}

// A tool of the host application.
class CallbackTool final : public ToolBase {
public:
    CallbackTool(std::string name, std::string description, std::string parameters,
                 const microcodex_tool_callback callback, void* context)
        : name_(std::move(name)),
          description_(std::move(description)),
          parameters_(std::move(parameters)),
          callback_(callback),
          context_(context) {}

    [[nodiscard]] std::string_view name() const override { return name_; }
    [[nodiscard]] std::string toJsonString() const override {
        return detail::toolJsonString({.name = name_, .description = description_, .parameters = parameters_});
    }
    [[nodiscard]] std::expected<ToolResult, std::string> executeJson(const std::string_view arguments,
                                                                     const std::stop_token stop_token) const override {
        microcodex_tool_call call{.arguments = std::string(arguments), .stop = stop_token};
        callback_(context_, &call);
        TRY(output, std::move(call.result));
        return ToolResult{.output = std::move(output)};
    }

private:
    std::string name_;
    std::string description_;
    std::string parameters_;
    microcodex_tool_callback callback_;
    void* context_;
};

// Nothing for an event that only a Session has.
std::optional<microcodex_event_type> eventType(const CodexEventType type) {
    switch (type) {
        case CodexEventType::TurnStarted: return MICROCODEX_EVENT_TURN_STARTED;
        case CodexEventType::TextDelta: return MICROCODEX_EVENT_TEXT_DELTA;
        case CodexEventType::ToolStarted: return MICROCODEX_EVENT_TOOL_STARTED;
        case CodexEventType::ToolFinished: return MICROCODEX_EVENT_TOOL_FINISHED;
        case CodexEventType::TurnCompleted: return MICROCODEX_EVENT_TURN_COMPLETED;
        case CodexEventType::TurnInterrupted: return MICROCODEX_EVENT_TURN_INTERRUPTED;
        case CodexEventType::Error: return MICROCODEX_EVENT_ERROR;
        case CodexEventType::HookMessage:
        case CodexEventType::Notice: return MICROCODEX_EVENT_NOTICE;
        case CodexEventType::UserMessage: return MICROCODEX_EVENT_USER_MESSAGE;
        case CodexEventType::Conversation:
        case CodexEventType::Status:
        case CodexEventType::Draft:
        case CodexEventType::Copy:
        case CodexEventType::PullRequest: break;
    }
    return std::nullopt;
}

CodexEventHandler eventHandler(const microcodex_event_callback callback, void* context) {
    if (callback == nullptr) return {};
    return [callback, context](const CodexEvent& event) {
        const auto type = eventType(event.type);
        if (!type) return;
        const microcodex_event converted{.type = *type,
                                         .text = event.text.c_str(),
                                         .turn_id = event.turn_id.c_str(),
                                         .call_id = event.call_id.c_str(),
                                         .tool_name = event.tool_name.c_str(),
                                         .succeeded = event.succeeded};
        callback(context, &converted);
    };
}

// Every call makes new built-in tools, which belong to one agent.
std::expected<CodexApiConfig, std::string> agentConfig(const microcodex_config& from) {
    CodexApiConfig config;
    if (from.coding_tools) {
        config = makeCodingAgentConfig(from.model, false, from.sub_agent_program);
    } else {
        config.model = from.model;
        config.command_hooks = false;
    }
    if (from.instructions) config.instructions = *from.instructions;
    config.reasoning_effort = from.reasoning_effort;
    config.fast_mode = from.fast_mode;
    if (!from.endpoint.empty()) config.endpoint = from.endpoint;
    config.tools.insert(config.tools.end(), from.tools.begin(), from.tools.end());
    config.interactive = true;
    config.persist_conversation = from.save_conversations;
    // Only a rewind restores them, which this API does not have.
    config.workspace_snapshots = false;
    if (!from.resume_id.empty()) {
        TRY(path, conversationPath(from.resume_id));
        config.resume_conversation = std::move(path);
    }

    applyOAuthCredentials(config, from.credentials);
    if (config.access_token.empty()) {
        TRY(saved, loadOAuthCredentials());
        if (!saved) return std::unexpected("Not logged in");
        applyOAuthCredentials(config, *saved);
    }
    return config;
}

std::expected<std::unique_ptr<microcodex_agent>, std::string> makeAgent(const microcodex_config& from,
                                                                        const microcodex_event_callback callback,
                                                                        void* context) {
    TRY(config, agentConfig(from));
    const auto handler = eventHandler(callback, context);
    if (const auto loaded = loadModelCatalog(config); !loaded && handler) {
        handler({.type = CodexEventType::Notice, .text = concat({loaded.error(), ". Using built-in context limits."})});
    }
    selectModel(config, config.model);
    const bool resumes = config.resume_conversation.has_value();
    auto agent = std::make_unique<microcodex_agent>(std::move(config), handler);
    // A new conversation is only saved once there is something in it.
    if (resumes) TRY_VOID(agent->api.initializeConversation());
    return agent;
}

std::expected<std::string, std::string> sendMessage(CodexApi& api, const std::string_view message) {
    auto response = api.sendUserMessage(message);
    // A steering message the turn ended without reading starts the next one.
    for (std::string next = api.takeSteer(); !next.empty(); next = api.takeSteer()) {
        response = api.sendUserMessage(next);
    }
    TRY(answer, std::move(response));
    return std::move(answer.text);
}

Status addTool(microcodex_config& config, std::string name, std::string description, std::string parameters,
               const microcodex_tool_callback callback, void* context) {
    if (name.empty()) return std::unexpected("A tool needs a name");
    if (callback == nullptr) return std::unexpected("A tool needs a callback");
    std::size_t end = 0;
    if (const auto valid = json::skipJsonValue(parameters, end);
        !valid || !trimStart(parameters, all_whitespace).starts_with('{') ||
        !trim(std::string_view(parameters).substr(end)).empty()) {
        return std::unexpected(concat({"The parameters of the tool '", name, "' are not a JSON object"}));
    }
    config.tools.push_back(std::make_shared<CallbackTool>(std::move(name), std::move(description),
                                                          std::move(parameters), callback, context));
    return {};
}

}  // namespace
}  // namespace microcodex

using namespace microcodex;  // NOLINT(google-build-using-namespace): only definitions of the C API follow.

// NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): copyString() allocated it.
void microcodex_string_free(char* string) { std::free(string); }

bool microcodex_logged_in() { return valueOrError(nullptr, loadOAuthCredentials).value_or(std::nullopt).has_value(); }

microcodex_login* microcodex_login_start(char** error) {
    return valueOrError(error,
                        []() -> std::expected<microcodex_login*, std::string> {
                            TRY(login, OAuthLogin::start());
                            return std::make_unique<microcodex_login>(std::move(login)).release();
                        })
        .value_or(nullptr);
}

const char* microcodex_login_url(const microcodex_login* login) { return login->login.authorizationUrl().c_str(); }

bool microcodex_login_finish(microcodex_login* login, char** error) {
    return succeeds(error, [login]() -> Status {
        TRY(credentials, login->login.finish());
        return saveOAuthCredentials(credentials);
    });
}

void microcodex_login_free(microcodex_login* login) { const std::unique_ptr<microcodex_login> owner(login); }

const char* microcodex_tool_call_arguments(const microcodex_tool_call* call) { return call->arguments.c_str(); }
bool microcodex_tool_call_stopped(const microcodex_tool_call* call) { return call->stop.stop_requested(); }
void microcodex_tool_call_succeed(microcodex_tool_call* call, const char* output) { call->result = text(output); }
void microcodex_tool_call_fail(microcodex_tool_call* call, const char* message) {
    call->result = std::unexpected(text(message));
}

microcodex_config* microcodex_config_new() { return std::make_unique<microcodex_config>().release(); }
void microcodex_config_free(microcodex_config* config) { const std::unique_ptr<microcodex_config> owner(config); }

void microcodex_config_set_instructions(microcodex_config* config, const char* instructions) {
    config->instructions = text(instructions);
}
void microcodex_config_set_model(microcodex_config* config, const char* model) { config->model = text(model); }
bool microcodex_config_set_reasoning_effort(microcodex_config* config, const char* effort, char** error) {
    return succeeds(error, [&]() -> Status {
        TRY_VOID(validateReasoningEffort(text(effort), "Reasoning effort"));
        config->reasoning_effort = effort;
        return {};
    });
}
void microcodex_config_set_fast_mode(microcodex_config* config, const bool on) { config->fast_mode = on; }
void microcodex_config_set_credentials(microcodex_config* config, const char* access_token, const char* account_id) {
    config->credentials.access_token = text(access_token);
    config->credentials.account_id = text(account_id);
}
void microcodex_config_set_endpoint(microcodex_config* config, const char* url) { config->endpoint = text(url); }

bool microcodex_config_add_tool(microcodex_config* config, const char* name, const char* description,
                                const char* parameters, const microcodex_tool_callback callback, void* context,
                                char** error) {
    return succeeds(
        error, [&] { return addTool(*config, text(name), text(description), text(parameters), callback, context); });
}
void microcodex_config_use_coding_tools(microcodex_config* config, const char* sub_agent_program) {
    config->coding_tools = true;
    config->sub_agent_program = text(sub_agent_program);
}
void microcodex_config_save_conversations(microcodex_config* config) { config->save_conversations = true; }
void microcodex_config_resume(microcodex_config* config, const char* conversation_id) {
    config->resume_id = text(conversation_id);
    config->save_conversations = true;
}

microcodex_agent* microcodex_agent_new(const microcodex_config* config, const microcodex_event_callback on_event,
                                       void* context, char** error) {
    auto agent = valueOrError(error, [&] { return makeAgent(*config, on_event, context); });
    return agent ? agent->release() : nullptr;
}
void microcodex_agent_free(microcodex_agent* agent) { const std::unique_ptr<microcodex_agent> owner(agent); }

char* microcodex_agent_send(microcodex_agent* agent, const char* message, char** error) {
    const auto answer = valueOrError(error, [&] { return sendMessage(agent->api, text(message)); });
    return answer ? copyString(*answer) : nullptr;
}
bool microcodex_agent_steer(microcodex_agent* agent, const char* message) { return agent->api.steer(text(message)); }
void microcodex_agent_interrupt(microcodex_agent* agent) { agent->api.interrupt(); }

bool microcodex_agent_set_model(microcodex_agent* agent, const char* model, char** error) {
    return succeeds(error, [&] { return agent->api.setModel(text(model)); });
}
bool microcodex_agent_set_reasoning_effort(microcodex_agent* agent, const char* effort, char** error) {
    return succeeds(error, [&] { return agent->api.setReasoningEffort(text(effort)); });
}
bool microcodex_agent_set_fast_mode(microcodex_agent* agent, const bool on, char** error) {
    return succeeds(error, [&] { return agent->api.setFastMode(on); });
}
bool microcodex_agent_reset(microcodex_agent* agent, char** error) {
    return succeeds(error, [agent] { return agent->api.resetConversation(); });
}

char* microcodex_agent_conversation_id(const microcodex_agent* agent) {
    const auto id = agent->api.conversationId();
    return id ? copyString(*id) : nullptr;
}

MICROCODEX_SIZE_END
