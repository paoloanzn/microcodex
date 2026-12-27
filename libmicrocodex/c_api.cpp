// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/turns/coding_agent_setup.h"

// The API of the library, on top of CodexApi, Session and OAuthLogin. A function with an `error`
// reports exceptions there. The others only throw when memory runs out, which
// ends the process.

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"
#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/dictation/recording.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/oauth_sign_in.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/sessions/interactive.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/ask_user_question.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/edit.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/context_compaction.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

// NOLINTBEGIN(readability-identifier-naming): the names are those of the C API.

struct microcodex_login {
    std::variant<microcodex::OAuthLogin, microcodex::OAuthDeviceCode> login;
};

struct microcodex_tool_call {
    std::string arguments;
    std::stop_token stop;
    std::expected<std::string, std::string> result = std::unexpected("The tool returned no output");
};

struct microcodex_config {
    // What an agent starts with. Without an access token it uses the saved login.
    microcodex::CodexApiConfig agent{.model = std::string(microcodex::default_coding_model),
                                     .interactive = true,
                                     .persist_conversation = false,
                                     .workspace_snapshots = false,
                                     .command_hooks = false};
    bool own_instructions = false;
    // Whether the models were asked for. There are none when that failed.
    bool models_loaded = false;
    bool coding_tools = false;
    std::string sub_agent_program;
    std::string resume_id;
};

struct microcodex_agent {
    microcodex_agent(microcodex::CodexApiConfig config, microcodex::CodexEventHandler handler)
        : events(std::move(handler)), api(std::move(config), events) {}

    microcodex::CodexEventEmitter events;
    microcodex::CodexApi api;
};

namespace microcodex {
namespace {

struct SessionCallbacks {
    microcodex_event_callback on_event;
    microcodex_event_callback on_turn_event;
    void* context;
};

// Hands what a session shows to the callbacks of the host application.
class CallbackView final : public SessionView {
public:
    explicit CallbackView(const SessionCallbacks& callbacks) : callbacks_(callbacks) {}

    void turnEvent(const CodexEvent& event) override;
    void show(const CodexEvent& event) override;
    void openPicker(OpenPicker picker) override;
    void askQuestions(const std::vector<UserQuestion>& questions) override;
    void busyChanged() override;

private:
    SessionCallbacks callbacks_;
};

}  // namespace
}  // namespace microcodex

struct microcodex_session {
    microcodex_session(microcodex::CodexApiConfig config, microcodex::SlashCommandRegistry registry,
                       const microcodex::SessionCallbacks& callbacks)
        : commands(std::move(registry)), view(callbacks), session(std::move(config), commands, view) {
        for (const microcodex::SlashCommand& command : commands.commands()) {
            // The texts are string literals, so they end with a null byte.
            // NOLINTBEGIN(bugprone-suspicious-stringview-data-usage)
            menu.push_back({.name = command.name.data(),
                            .description = command.description.data(),
                            .arguments = command.hint.empty() ? "" : command.hint.data(),
                            .during_turn = command.during_turn});
            // NOLINTEND(bugprone-suspicious-stringview-data-usage)
        }
    }

    microcodex::SlashCommandRegistry commands;
    std::vector<microcodex_command> menu;
    microcodex::CallbackView view;
    // Destroyed first: its worker uses the members above.
    microcodex::Session session;
};

struct microcodex_dictation {
    microcodex::Dictation dictation;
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

// What the exception being handled says. One copy for all functions of the API.
[[gnu::noinline]] std::string exceptionMessage() {
    try {
        throw;
    } catch (const std::exception& exception) {
        return exception.what();
    } catch (...) {
        return "Unknown error";
    }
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
    } catch (...) {
        fail(exceptionMessage());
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

microcodex_event_type eventType(const CodexEventType type) {
    switch (type) {
        case CodexEventType::TurnStarted: return MICROCODEX_EVENT_TURN_STARTED;
        case CodexEventType::TextDelta: return MICROCODEX_EVENT_TEXT_DELTA;
        case CodexEventType::ToolStarted: return MICROCODEX_EVENT_TOOL_STARTED;
        case CodexEventType::ToolFinished: return MICROCODEX_EVENT_TOOL_FINISHED;
        case CodexEventType::TurnCompleted: return MICROCODEX_EVENT_TURN_COMPLETED;
        case CodexEventType::TurnInterrupted: return MICROCODEX_EVENT_TURN_INTERRUPTED;
        case CodexEventType::HookMessage: return MICROCODEX_EVENT_HOOK;
        case CodexEventType::Notice: return MICROCODEX_EVENT_NOTICE;
        case CodexEventType::UserMessage: return MICROCODEX_EVENT_USER_MESSAGE;
        case CodexEventType::Conversation: return MICROCODEX_EVENT_CONVERSATION;
        case CodexEventType::Status: return MICROCODEX_EVENT_PROGRESS;
        case CodexEventType::Draft: return MICROCODEX_EVENT_DRAFT;
        case CodexEventType::Copy: return MICROCODEX_EVENT_COPY;
        case CodexEventType::PullRequest: return MICROCODEX_EVENT_PULL_REQUEST;
        case CodexEventType::Error: break;
    }
    return MICROCODEX_EVENT_ERROR;
}

// An event without any of its strings.
microcodex_event emptyEvent(const microcodex_event_type type) {
    return {.type = type, .text = "", .turn_id = "", .call_id = "", .tool_name = ""};
}

void reportEdit(const microcodex_event_callback callback, void* context, microcodex_event event,
                const EditResult& edit) {
    std::vector<std::vector<const char*>> lines(edit.hunks.size());
    std::vector<microcodex_hunk> hunks;
    for (const EditHunk& hunk : edit.hunks) {
        std::vector<const char*>& starts = lines[hunks.size()];
        for (const std::string& line : hunk.lines) starts.push_back(line.c_str());
        hunks.push_back({.old_start = hunk.old_start,
                         .new_start = hunk.new_start,
                         .lines = starts.data(),
                         .line_count = starts.size()});
    }
    const microcodex_edit converted{.path = edit.path.c_str(), .hunks = hunks.data(), .hunk_count = hunks.size()};
    event.edit = &converted;
    callback(context, &event);
}

void report(const microcodex_event_callback callback, void* context, const CodexEvent& event) {
    const microcodex_event converted{.type = eventType(event.type),
                                     .text = event.text.c_str(),
                                     .turn_id = event.turn_id.c_str(),
                                     .call_id = event.call_id.c_str(),
                                     .tool_name = event.tool_name.c_str(),
                                     .succeeded = event.succeeded,
                                     .text_length = event.text.size()};
    if (event.edit) {
        reportEdit(callback, context, converted, *event.edit);
    } else {
        callback(context, &converted);
    }
}

void CallbackView::turnEvent(const CodexEvent& event) { report(callbacks_.on_turn_event, callbacks_.context, event); }
void CallbackView::show(const CodexEvent& event) { report(callbacks_.on_event, callbacks_.context, event); }

void CallbackView::openPicker(const OpenPicker picker) {
    std::vector<microcodex_option> options;
    options.reserve(picker.options.size());
    for (const PickerOption& option : picker.options) {
        options.push_back({.label = option.label.c_str(),
                           .description = option.description.c_str(),
                           .command = option.command.c_str()});
    }
    const microcodex_picker converted{.title = picker.title.c_str(),
                                      .options = options.data(),
                                      .option_count = options.size(),
                                      .selected = picker.selected};
    microcodex_event event = emptyEvent(MICROCODEX_EVENT_PICKER);
    event.picker = &converted;
    callbacks_.on_event(callbacks_.context, &event);
}

void CallbackView::askQuestions(const std::vector<UserQuestion>& questions) {
    std::vector<std::vector<microcodex_option>> options(questions.size());
    std::vector<microcodex_question> converted;
    converted.reserve(questions.size());
    for (const UserQuestion& question : questions) {
        std::vector<microcodex_option>& choices = options[converted.size()];
        for (const QuestionOption& option : question.options) {
            choices.push_back(
                {.label = option.label.c_str(), .description = option.description.c_str(), .command = ""});
        }
        converted.push_back({.question = question.question.c_str(),
                             .header = question.header.c_str(),
                             .options = choices.data(),
                             .option_count = choices.size(),
                             .multi_select = question.multi_select});
    }
    microcodex_event event = emptyEvent(MICROCODEX_EVENT_QUESTIONS);
    event.questions = converted.data();
    event.question_count = converted.size();
    callbacks_.on_event(callbacks_.context, &event);
}

void CallbackView::busyChanged() {
    const microcodex_event event = emptyEvent(MICROCODEX_EVENT_BUSY_CHANGED);
    callbacks_.on_event(callbacks_.context, &event);
}

CodexEventHandler eventHandler(const microcodex_event_callback callback, void* context) {
    if (callback == nullptr) return {};
    return [callback, context](const CodexEvent& event) { report(callback, context, event); };
}

// Uses the saved login when `config` has none.
Status logIn(CodexApiConfig& config) {
    if (!config.access_token.empty()) return {};
    TRY(saved, loadOAuthCredentials());
    if (!saved) return std::unexpected("Not logged in");
    config.access_token = std::move(saved->access_token);
    config.account_id = std::move(saved->account_id);
    return {};
}

Status loadModels(microcodex_config& config) {
    CodexApiConfig request = config.agent;
    TRY_VOID(logIn(request));
    auto loaded = loadModelCatalog(request);
    config.agent.models = std::move(request.models);
    config.models_loaded = true;
    // The server may have asked for a new access token.
    if (!config.agent.access_token.empty()) config.agent.access_token = std::move(request.access_token);
    return loaded;
}

// Every call makes new built-in tools, which belong to one agent. `events` is told
// when the models have to be asked for here and that fails.
std::expected<CodexApiConfig, std::string> agentConfig(const microcodex_config& from, const bool in_session,
                                                       const CodexEventHandler& events) {
    CodexApiConfig config = from.agent;
    if (from.coding_tools) {
        setUpCodingAgent(config, in_session, from.sub_agent_program);
        if (from.own_instructions) config.instructions = from.agent.instructions;
    }
    if (!config.interactive) {
        config.instructions += "\n\nThis session ends with your turn, and background commands stop with it.";
    }
    if (!from.resume_id.empty()) {
        TRY(path, conversationPath(from.resume_id));
        config.resume_conversation = std::move(path);
    }

    TRY_VOID(logIn(config));
    if (!from.models_loaded) {
        if (const auto loaded = loadModelCatalog(config); !loaded && events) {
            events(
                {.type = CodexEventType::Notice, .text = concat({loaded.error(), ". Using built-in context limits."})});
        }
    }
    selectModel(config, config.model);
    return config;
}

std::expected<std::unique_ptr<microcodex_agent>, std::string> makeAgent(const microcodex_config& from,
                                                                        const microcodex_event_callback callback,
                                                                        void* context) {
    const auto handler = eventHandler(callback, context);
    TRY(config, agentConfig(from, false, handler));
    const bool resumes = config.resume_conversation.has_value();
    auto agent = std::make_unique<microcodex_agent>(std::move(config), handler);
    // A new conversation is only saved once there is something in it.
    if (resumes) TRY_VOID(agent->api.initializeConversation());
    return agent;
}

// The lists and texts that the C API hands out, as the caller sees them and with
// what they point to.
struct Conversations final : microcodex_conversations {
    explicit Conversations(std::vector<ConversationMetadata> conversations)
        : microcodex_conversations{}, saved(std::move(conversations)) {
        views.reserve(saved.size());
        for (const ConversationMetadata& conversation : saved) {
            views.push_back({.id = conversation.id.c_str(),
                             .created_at = conversation.created_at.c_str(),
                             .model = conversation.model.c_str(),
                             .working_directory = conversation.working_directory.c_str()});
        }
        items = views.data();
        count = views.size();
    }

    std::vector<ConversationMetadata> saved;
    std::vector<microcodex_conversation> views;
};

struct SavedItem {
    microcodex_saved_item_type type;
    std::string text;
    std::string role;
    std::string tool_name;
    std::string call_id;
};

struct SavedItems final : microcodex_saved_items {
    explicit SavedItems(std::vector<SavedItem> all) : microcodex_saved_items{}, saved(std::move(all)) {
        views.reserve(saved.size());
        for (const SavedItem& item : saved) {
            views.push_back({.type = item.type,
                             .text = item.text.c_str(),
                             .role = item.role.c_str(),
                             .tool_name = item.tool_name.c_str(),
                             .call_id = item.call_id.c_str()});
        }
        items = views.data();
        count = views.size();
    }

    std::vector<SavedItem> saved;
    std::vector<microcodex_saved_item> views;
};

struct AgentStatus final : microcodex_status {
    explicit AgentStatus(Session::Status status) : microcodex_status{}, now(std::move(status)) {
        model = now.model.c_str();
        reasoning_effort = now.effort.c_str();
        fast_mode = now.fast;
        context_tokens = now.context.tokens;
        context_limit_tokens = now.context.limit;
        context_percent = now.context.percent;
        context_window_tokens = now.context.window;
        background_commands = now.background_commands;
    }

    Session::Status now;
};

// Reads the conversation `id` without locking or changing it.
std::expected<ConversationFile, std::string> openConversation(const std::string_view id) {
    TRY(path, conversationPath(id));
    return ConversationFile::openReadOnly(path);
}

std::expected<microcodex_conversations*, std::string> findConversation(const std::string_view id) {
    TRY(file, openConversation(id));
    // It checks every record and reports the newest model.
    TRY(resumed, file.resume());
    return std::make_unique<Conversations>(std::vector{std::move(resumed.metadata)}).release();
}

std::expected<microcodex_conversations*, std::string> allConversations(const bool here) {
    TRY(list, listConversations(here));
    std::vector<ConversationMetadata> conversations;
    conversations.reserve(list.size());
    for (auto& [time, conversation] : list) conversations.push_back(std::move(conversation.metadata));
    return std::make_unique<Conversations>(std::move(conversations)).release();
}

Status addSavedItem(std::vector<SavedItem>& items, const std::string_view item) {
    TRY(message, responseMessage(item));
    if (message) {
        items.push_back(
            {.type = MICROCODEX_SAVED_MESSAGE, .text = std::move(message->text), .role = std::move(message->role)});
    }
    TRY(call, responseToolCall(item));
    if (call) {
        items.push_back({.type = MICROCODEX_SAVED_TOOL_CALL,
                         .text = std::move(call->arguments),
                         .tool_name = std::move(call->name),
                         .call_id = std::move(call->call_id)});
    }
    TRY(output, responseToolOutput(item));
    if (output) {
        items.push_back({.type = MICROCODEX_SAVED_TOOL_OUTPUT,
                         .text = std::move(output->output),
                         .call_id = std::move(output->call_id)});
    }
    return {};
}

std::expected<microcodex_saved_items*, std::string> readSavedItems(const std::string_view id) {
    TRY(file, openConversation(id));
    TRY_VOID(file.resume());
    TRY(turns, file.readTurnsBefore(file.turnCount(), std::numeric_limits<std::size_t>::max()));
    std::vector<SavedItem> items;
    for (const SavedTurn& turn : turns) {
        for (const std::string& item : turn.items) TRY_VOID(addSavedItem(items, item));
    }
    return std::make_unique<SavedItems>(std::move(items)).release();
}

std::expected<microcodex_session*, std::string> makeSession(const microcodex_config& from,
                                                            const SessionCallbacks& callbacks) {
    TRY(config, agentConfig(from, true, eventHandler(callbacks.on_event, callbacks.context)));
    TRY(commands, makeBuiltinSlashCommands());
    return std::make_unique<microcodex_session>(std::move(config), std::move(commands), callbacks).release();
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
    config.agent.tools.push_back(std::make_shared<CallbackTool>(std::move(name), std::move(description),
                                                                std::move(parameters), callback, context));
    return {};
}

}  // namespace
}  // namespace microcodex

using namespace microcodex;  // NOLINT(google-build-using-namespace): only definitions of the C API follow.

// NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): copyString() allocated it.
void microcodex_string_free(char* string) { std::free(string); }

bool microcodex_logged_in(char** error) {
    return valueOrError(error, loadOAuthCredentials).value_or(std::nullopt).has_value();
}

bool microcodex_logout(bool* was_logged_in, char** error) {
    const auto deleted = valueOrError(error, logoutOAuth);
    if (was_logged_in != nullptr) *was_logged_in = deleted.value_or(false);
    return deleted.has_value();
}

microcodex_login* microcodex_login_start(char** error) {
    return valueOrError(error,
                        []() -> std::expected<microcodex_login*, std::string> {
                            TRY(login, OAuthLogin::start());
                            return std::make_unique<microcodex_login>(std::move(login)).release();
                        })
        .value_or(nullptr);
}

microcodex_login* microcodex_login_start_device(char** error) {
    return valueOrError(error,
                        []() -> std::expected<microcodex_login*, std::string> {
                            TRY(login, startOAuthDeviceLogin());
                            return std::make_unique<microcodex_login>(std::move(login)).release();
                        })
        .value_or(nullptr);
}

const char* microcodex_login_url(const microcodex_login* login) {
    if (const auto* device = std::get_if<OAuthDeviceCode>(&login->login)) return device->verification_url.c_str();
    return std::get<OAuthLogin>(login->login).authorizationUrl().c_str();
}
const char* microcodex_login_code(const microcodex_login* login) {
    const auto* device = std::get_if<OAuthDeviceCode>(&login->login);
    return device == nullptr ? nullptr : device->user_code.c_str();
}
int microcodex_login_port(const microcodex_login* login) {
    const auto* browser = std::get_if<OAuthLogin>(&login->login);
    return browser == nullptr ? 0 : browser->callbackPort();
}

bool microcodex_login_finish(microcodex_login* login, char** error) {
    return succeeds(error, [login]() -> Status {
        auto* const browser = std::get_if<OAuthLogin>(&login->login);
        TRY(credentials,
            browser == nullptr ? finishOAuthDeviceLogin(std::get<OAuthDeviceCode>(login->login)) : browser->finish());
        if (const auto saved = saveOAuthCredentials(credentials); !saved) {
            return std::unexpected("The login could not be saved: " + saved.error());
        }
        return {};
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
    config->agent.instructions = text(instructions);
    config->own_instructions = true;
}
void microcodex_config_set_model(microcodex_config* config, const char* model) { config->agent.model = text(model); }
const char* microcodex_config_model(const microcodex_config* config) { return config->agent.model.c_str(); }
const char* microcodex_reasoning_efforts() {
    static const std::string efforts = reasoningEffortList();
    return efforts.c_str();
}
bool microcodex_config_set_reasoning_effort(microcodex_config* config, const char* effort, char** error) {
    return succeeds(error, [&]() -> Status {
        TRY_VOID(validateReasoningEffort(text(effort), "Reasoning effort"));
        config->agent.reasoning_effort = effort;
        return {};
    });
}
void microcodex_config_set_fast_mode(microcodex_config* config, const bool on) { config->agent.fast_mode = on; }
void microcodex_config_set_context_window(microcodex_config* config, const std::size_t tokens) {
    config->agent.context_window_tokens = tokens;
}
void microcodex_config_set_compact_at(microcodex_config* config, const std::size_t tokens) {
    config->agent.compact_at_tokens_override = tokens;
    // selectModel() does this too, but only for a model that the server lists.
    config->agent.compaction.compact_at_tokens = tokens;
}
void microcodex_config_set_retained_context(microcodex_config* config, const std::size_t tokens) {
    config->agent.compaction.retained_context_tokens = tokens;
}
bool microcodex_config_set_tool_timeout(microcodex_config* config, const std::size_t seconds, char** error) {
    return succeeds(error, [&]() -> Status {
        // Anything above a year is almost certainly a mistake, and it would
        // overflow std::chrono::seconds, which disables the limit.
        constexpr std::size_t one_year = std::size_t{365} * 24 * 60 * 60;
        if (seconds > one_year) return std::unexpected("The time limit of a tool must not exceed 31536000 (one year)");
        config->agent.tool_execution_timeout_seconds = seconds;
        return {};
    });
}
void microcodex_config_set_credentials(microcodex_config* config, const char* access_token, const char* account_id) {
    config->agent.access_token = text(access_token);
    config->agent.account_id = text(account_id);
}
void microcodex_config_set_endpoint(microcodex_config* config, const char* url) {
    if (url != nullptr && *url != '\0') config->agent.endpoint = url;
}
bool microcodex_config_load_models(microcodex_config* config, char** error) {
    return succeeds(error, [config] { return loadModels(*config); });
}
bool microcodex_config_uses_fast_mode(const microcodex_config* config) { return usesFastMode(config->agent); }

bool microcodex_config_add_tool(microcodex_config* config, const char* name, const char* description,
                                const char* parameters, const microcodex_tool_callback callback, void* context,
                                char** error) {
    return succeeds(
        error, [&] { return addTool(*config, text(name), text(description), text(parameters), callback, context); });
}
void microcodex_config_use_coding_tools(microcodex_config* config, const char* sub_agent_program) {
    config->coding_tools = true;
    config->agent.command_hooks = true;
    config->sub_agent_program = text(sub_agent_program);
}
void microcodex_config_save_conversations(microcodex_config* config) { config->agent.persist_conversation = true; }
void microcodex_config_resume(microcodex_config* config, const char* conversation_id) {
    config->resume_id = text(conversation_id);
    config->agent.persist_conversation = true;
}
void microcodex_config_save_snapshots(microcodex_config* config) { config->agent.workspace_snapshots = true; }
void microcodex_config_set_one_shot(microcodex_config* config) { config->agent.interactive = false; }
void microcodex_config_set_sub_agent(microcodex_config* config) { config->agent.sub_agent = true; }

microcodex_conversations* microcodex_conversations_list(const bool here, char** error) {
    return valueOrError(error, [here] { return allConversations(here); }).value_or(nullptr);
}
microcodex_conversations* microcodex_conversations_find(const char* id, char** error) {
    return valueOrError(error, [id] { return findConversation(text(id)); }).value_or(nullptr);
}
// The _new() functions made objects of the types below.
// NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast)
void microcodex_conversations_free(microcodex_conversations* conversations) {
    const std::unique_ptr<Conversations> owner(static_cast<Conversations*>(conversations));
}
void microcodex_saved_items_free(microcodex_saved_items* items) {
    const std::unique_ptr<SavedItems> owner(static_cast<SavedItems*>(items));
}
void microcodex_status_free(microcodex_status* status) {
    const std::unique_ptr<AgentStatus> owner(static_cast<AgentStatus*>(status));
}
// NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
microcodex_saved_items* microcodex_saved_items_read(const char* conversation_id, char** error) {
    return valueOrError(error, [conversation_id] { return readSavedItems(text(conversation_id)); }).value_or(nullptr);
}

char* microcodex_image(const char* path, const unsigned number, char** error) {
    const auto tag = valueOrError(error, [&] { return imageTag(text(path), number); });
    return tag ? copyString(*tag) : nullptr;
}
char* microcodex_shorten_images(const char* message, const microcodex_image_callback on_image, void* context) {
    std::vector<std::pair<std::string, std::string>> tags;
    const std::string shortened = shortenImageTags(text(message), &tags);
    if (on_image != nullptr) {
        for (const auto& [label, tag] : tags) {
            const microcodex_attached_image image{.label = label.c_str(), .text = tag.c_str()};
            on_image(context, &image);
        }
    }
    return copyString(shortened);
}
char* microcodex_clipboard_image() {
    constexpr const char* paste_command = R"(f=$(mktemp "${TMPDIR:-/tmp}/microcodex-image.XXXXXX") || exit
{ if command -v osascript; then osascript -e 'set p to the clipboard as «class PNGf»' \
-e "set f to open for access POSIX file \"$f\" with write permission" -e 'write p to f' -e 'close access f'
elif [ -n "$WAYLAND_DISPLAY" ] && command -v wl-paste; then wl-paste -t image/png >"$f"
else xclip -selection clipboard -t image/png -o >"$f"; fi; } >&2
if [ -s "$f" ]; then printf %s "$f"; else rm "$f"; fi)";
    const auto result = runProgram({"/bin/sh", "-c", paste_command}, {}, {}, 5);
    return result && !result->output.empty() ? copyString(result->output) : nullptr;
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

microcodex_session* microcodex_session_new(const microcodex_config* config, const microcodex_event_callback on_event,
                                           const microcodex_event_callback on_turn_event, void* context, char** error) {
    return valueOrError(error,
                        [&]() -> std::expected<microcodex_session*, std::string> {
                            if (on_event == nullptr || on_turn_event == nullptr) {
                                return std::unexpected("A session needs its callbacks");
                            }
                            return makeSession(
                                *config, {.on_event = on_event, .on_turn_event = on_turn_event, .context = context});
                        })
        .value_or(nullptr);
}
void microcodex_session_free(microcodex_session* session) { const std::unique_ptr<microcodex_session> owner(session); }

bool microcodex_session_open(microcodex_session* session, char** error) {
    return succeeds(error, [session] { return session->session.open(); });
}
void microcodex_session_update(microcodex_session* session, const bool may_start) {
    session->session.update(may_start);
}
bool microcodex_session_send(microcodex_session* session, const char* message) {
    return session->session.send(text(message));
}
bool microcodex_session_run_command(microcodex_session* session, const char* line) {
    return session->session.runCommand(text(line));
}
bool microcodex_session_answer(microcodex_session* session, const char* const* answers, const std::size_t count,
                               char** error) {
    return succeeds(error, [&] {
        const std::span given(answers, count);
        return session->session.answer(std::vector<std::string>(given.begin(), given.end()));
    });
}
void microcodex_session_interrupt(microcodex_session* session) { session->session.interrupt(); }

bool microcodex_session_busy(const microcodex_session* session) { return session->session.busy(); }
microcodex_work microcodex_session_work(const microcodex_session* session) {
    switch (session->session.work()) {
        case Session::Work::Compaction: return MICROCODEX_WORK_COMPACTION;
        case Session::Work::Listing: return MICROCODEX_WORK_LISTING;
        case Session::Work::Turn: break;
    }
    return MICROCODEX_WORK_TURN;
}
bool microcodex_session_ended(const microcodex_session* session) { return session->session.ended(); }

const microcodex_command* microcodex_session_commands(const microcodex_session* session, std::size_t* count) {
    *count = session->menu.size();
    return session->menu.data();
}
microcodex_status* microcodex_session_status(microcodex_session* session) {
    return std::make_unique<AgentStatus>(session->session.status()).release();
}

microcodex_dictation* microcodex_dictation_start(const microcodex_config* config) {
    const CodexApiConfig& agent = config->agent;
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): a Dictation cannot be moved into a std::unique_ptr.
    return new microcodex_dictation{
        .dictation = Dictation(agent.endpoint, {.access_token = agent.access_token, .account_id = agent.account_id})};
}
void microcodex_dictation_free(microcodex_dictation* dictation) {
    const std::unique_ptr<microcodex_dictation> owner(dictation);
}
bool microcodex_dictation_recording(const microcodex_dictation* dictation) { return dictation->dictation.recording(); }
void microcodex_dictation_finish(microcodex_dictation* dictation) { dictation->dictation.finish(); }
bool microcodex_dictation_done(microcodex_dictation* dictation) { return dictation->dictation.done(); }
char* microcodex_dictation_text(microcodex_dictation* dictation, char** error) {
    const auto heard = valueOrError(error, [dictation] { return dictation->dictation.result(); });
    return heard ? copyString(*heard) : nullptr;
}

MICROCODEX_SIZE_END
