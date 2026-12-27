// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/hooks/execution.h"

#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <expected>
#include <list>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"
#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/hooks/discovery.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using hooks::Approval;
using hooks::Command;
using hooks::Decoder;
using hooks::label;
using hooks::object;
using hooks::Registry;
using hooks::toolName;
using hooks::trimmed;
using View = std::string_view;
constexpr auto start = HookKind::SessionStart;
constexpr auto prompt = HookKind::UserPromptSubmit;
constexpr auto pre = HookKind::PreToolUse;
constexpr auto post = HookKind::PostToolUse;
constexpr auto stop = HookKind::Stop;

void notice(const HookTurn& turn, View text) {
    if (turn.show_message != nullptr && !text.empty()) turn.show_message(turn.listener, turn.turn, text);
}

std::string toolResponse(const HookEvent& event) {
    if (event.tool->name == "bash" && object(event.output)) {
        const auto out = json::requiredJsonString(event.output, "stdout");
        const auto err = json::requiredJsonString(event.output, "stderr");
        if (out && err) return *out + *err;
    }
    return std::string(event.output);
}

std::string payload(const HookTurn& turn, const HookEvent& event, const View cwd, const bool roots) {
    std::string text;
    json::append(text, R"({"hook_event_name":$,"session_id":$,"transcript_path":$,"cwd":$,"model":$)",
                 label(event.name), turn.session, json::NullIfEmpty{turn.transcript}, cwd, turn.model);
    text += R"(,"permission_mode":"bypassPermissions")";
    if (event.name == start) {
        json::append(text, R"(,"source":$)", event.text);
    } else {
        json::append(text, R"(,"turn_id":$)", turn.turn);
    }
    if (event.name == prompt) json::append(text, R"(,"prompt":$)", event.text);
    if (event.tool != nullptr) {
        const CodexToolCall& call = *event.tool;
        const View arguments = trimmed(call.arguments);
        json::append(text, R"(,"tool_name":$,"tool_use_id":$,"tool_input":$)", toolName(call.name), call.call_id,
                     json::Raw{object(arguments) ? arguments : "null"});
        if (event.name == post) json::append(text, R"(,"tool_response":$)", toolResponse(event));
    }
    if (event.name == stop) {
        json::append(text, R"(,"stop_hook_active":$,"last_assistant_message":$)", event.stop_active,
                     json::NullIfEmpty{event.text});
    }
    if (roots && (event.tool != nullptr || event.name == stop)) json::append(text, R"(,"workspace_roots":[$])", cwd);
    return text + '}';
}

void spill(std::string& text, std::size_t limit) {
    if (limit == 0 || (text.size() + 3) / 4 <= limit) return;
    const View directory = io::environmentValue("TMPDIR");
    std::string path = concat({directory.empty() ? "/tmp" : directory, "/microcodex-hook.XXXXXX"});
    const auto file = io::File::adopt(mkstemp(path.data()));
    const bool saved = file && io::writeAll(file.get(), text);
    if (!saved && file) unlink(path.c_str());
    auto left = limit * 2;
    auto right = text.size() - left;
    while (left != 0 && (static_cast<unsigned char>(text[left]) & 0xc0) == 0x80) --left;
    while (right < text.size() && (static_cast<unsigned char>(text[right]) & 0xc0) == 0x80) ++right;
    const View all = text;
    text = concat({all.substr(0, left), saved ? "\n[Full hook output: " : "\n[Hook output truncated",
                   saved ? View(path) : View{}, "]\n", all.substr(right)});
}

struct HookDecision {
    std::string block;
    std::string updated_input;
    bool stop = false;
};

struct Outcome {
    HookDecision decision;
    std::string context;
    std::string message;
    std::chrono::steady_clock::time_point finished;
};

struct Output : Decoder {
    void parsePre(HookDecision& effect, View specific) {
        const auto permission = choice(specific, "permissionDecision", {.positive = "deny", .negative = "allow"});
        std::string explanation;
        field(explanation, specific, "permissionDecisionReason");
        const auto updated = member(specific, "updatedInput");
        if (permission == 1 && updated.empty() && !trimmed(explanation).empty())
            effect.block = trimmed(explanation);
        else if (permission == -1 && object(updated))
            effect.updated_input = updated;
        else
            require(permission == 0 && explanation.empty() && updated.empty(), "Invalid PreToolUse decision");
    }

    static void stopExecution(HookDecision& effect, HookKind event, std::string& reason, std::string& stop_reason) {
        effect.stop = true;
        if (event == post && !trimmed(reason).empty())
            effect.block = std::move(reason);
        else if (!stop_reason.empty())
            effect.block = std::move(stop_reason);
        else
            effect.block = concat({label(event), " hook stopped execution"});
    }

    void parseOutput(Outcome& result, HookKind event, View data) {
        if (data.empty()) return;
        if (data.front() != '{' && data.front() != '[') {
            require(event != stop, "Invalid hook JSON");
            if (event == start || event == prompt) result.context = data;
            return;
        }
        require(object(data), "Invalid hook JSON");
        field(result.message, data, "systemMessage");
        auto specific = member(data, "hookSpecificOutput");
        if (specific.empty() || specific == "null")
            specific = "{}";
        else
            require(event != stop && choice(specific, "hookEventName", {.positive = label(event)}) == 1,
                    "Incorrect hookEventName");
        const auto keep = flag(data, "continue", true);
        const auto suppress = flag(data, "suppressOutput");
        std::string stop_reason;
        std::string reason;
        field(stop_reason, data, "stopReason");
        field(reason, data, "reason");
        field(result.context, specific, "additionalContext");
        auto& effect = result.decision;
        if (event == post)
            require(!suppress && member(specific, "updatedMCPToolOutput").empty(), "Unsupported hook control");
        if (event == pre) {
            require(keep && !suppress && stop_reason.empty(), "Unsupported hook control");
            parsePre(effect, specific);
            if (!effect.updated_input.empty() || !effect.block.empty()) return;
        }
        if (!keep) {
            stopExecution(effect, event, reason, stop_reason);
        } else if (choice(data, "decision", {.positive = "block"}) == 1) {
            require(event != start && !trimmed(reason).empty(), "Expected block + reason");
            effect.block = trimmed(reason);
        } else if (event == post || event == pre)
            require(reason.empty(), "Expected block + reason");
    }
};

// Match Codex's non-inheritable credentials for hook processes.
constexpr auto withheld_variables = std::to_array<std::string_view>({
    "CODEX_EXEC_SERVER_NOISE_AUTH_TOKEN",
    "NODE_REPL_AUTH_TOKEN",
    "CODEX_GUARDIAN_DECISIONS_API_KEY",
    "OPENAI_FEDERATION_RULE_ID",
    "OPENAI_IDENTITY_TOKEN_FILE",
    "OPENAI_IDENTITY_TOKEN_SOURCE",
    "OPENAI_SPIFFE_AUDIENCE",
    "OPENAI_SPIFFE_ID",
    "OPENAI_WORKLOAD_IDENTITY_CONTEXT",
});

// Only for reviewed declarations. The event goes to stdin, never into shell source.
std::expected<ProcessResult, std::string> runHookCommand(const std::string& command, const std::string_view input,
                                                         const std::size_t timeout_seconds,
                                                         const std::stop_token stop_token) {
    const std::string_view shell = io::environmentValue("SHELL");
    std::vector<char*> environment = programEnvironment({}, withheld_variables);
    return runProcess({std::string(shell.empty() ? "/bin/sh" : shell), "-lc", command}, stop_token,
                      {.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds),
                       .environment = environment.data(),
                       .input = input});
}

void execute(Outcome& result, const Command& handler, View input, const std::stop_token token) {
    auto command = runHookCommand(handler.command, input, handler.timeout_seconds, token);
    result.finished = std::chrono::steady_clock::now();
    if (command && command->error_code == 2 && handler.event != start && !trimmed(command->errors).empty()) {
        result.decision.block = trimmed(command->errors);
        return;
    }
    Output fields;
    if (command && command->error_code == 0) {
        fields.parseOutput(result, handler.event, trimmed(command->output));
        if (!fields.error) {
            spill(result.context, handler.limit);
            return;
        }
    }
    std::string failure;
    if (!command)
        failure = std::move(command.error());
    else if (fields.error)
        failure = fields.error;
    else
        failure = concat({"exit code ", std::to_string(command->error_code)});
    result.message = concat({label(handler.event), " hook failed: ", failure});
    result.decision = {};
    result.context.clear();
    if (handler.fail_closed) result.decision.block = result.message;
}

// One command that runs, or has run, for an event. It borrows nothing from the
// session or the registry, so a configuration reload cannot affect it. Its
// address must not change while its thread runs.
struct Job {
    Command action;
    std::string input;
    std::stop_token token;
    Outcome output;
    std::atomic<bool> done = false;
    // Destroyed first: it joins the thread that uses the members above.
    std::jthread thread;

    Job(Command command, std::string data, const std::stop_token cancel)
        : action(std::move(command)), input(std::move(data)), token(cancel) {}

    void run() {
        execute(output, action, input, token);
        done = true;
    }

    void launch() {
        try {
            thread = std::jthread([this] { run(); });
        } catch (const std::system_error&) {
            output.message = "Cannot launch hook";
            if (action.fail_closed) output.decision.block = output.message;
            done = true;
        }
    }

    void join() {
        if (thread.joinable()) thread.join();
    }
};

}  // namespace

struct Hooks::State {
    Registry registry;
    std::list<Job> background;
    std::stop_source cancel;
    std::vector<std::string> pending;
    bool warned = false;

    // Keep sessions that never open a hooks file free of registry and job
    // storage. A review reload replaces only declarations, not live jobs.
    static void discover(std::unique_ptr<State>& state) {
        auto found = hooks::discover();
        if (!state && !found) return;
        if (!state) state = std::make_unique<State>();
        state->registry = std::move(found).value_or(Registry{});
        if (state->registry.handlers.empty() && state->registry.warning.empty() && state->background.empty() &&
            state->pending.empty()) {
            state.reset();
        }
    }

    void accept(const HookTurn& turn, Outcome& outcome) {
        notice(turn, outcome.message);
        if (!outcome.context.empty()) pending.push_back(std::move(outcome.context));
    }

    void launch(const HookTurn& turn, const HookEvent& event, std::list<Job>& jobs);

    void collect(const HookTurn& turn) {
        std::erase_if(background, [&](auto& job) {
            if (!job.done) return false;
            accept(turn, job.output);
            return true;
        });
    }
};

std::string Hooks::checkSubmission(const HookTurn& turn, std::string_view& source, const std::string_view message) {
    // Defer SessionStart until the worker has a cancellation token. Never
    // invoke user commands or emit callbacks under the conversation lock.
    std::string reason;
    if (!state_) return reason;
    if (!source.empty()) reason = run(turn, {.name = start, .text = std::exchange(source, {})});
    if (reason.empty()) reason = run(turn, {.name = prompt, .text = message});
    if (turn.token.stop_requested()) reason = "Codex turn was interrupted";
    return reason;
}

bool Hooks::continueAfterStop(const HookTurn& turn, const std::string_view message, const bool active,
                              std::vector<std::string>& items) {
    auto reason = run(turn, {.name = stop, .text = message, .stop_active = active});
    if (turn.token.stop_requested() || reason.empty()) return false;
    notice(turn, reason);
    items.push_back(userMessageItem(reason));
    return true;
}

Hooks::Hooks(const bool enabled) {
    if (enabled) State::discover(state_);
}
bool Hooks::configured() const { return state_ != nullptr; }
Hooks::~Hooks() { reset(); }

void Hooks::reset() {
    if (!state_) return;
    if (!state_->background.empty()) {
        state_->cancel.request_stop();
        state_->background.clear();
        state_->cancel = std::stop_source{};
    }
    state_->pending.clear();
}

std::expected<std::string, std::string> Hooks::review(View arguments) {
    if (arguments.empty()) {
        State::discover(state_);
        if (!state_ || (state_->registry.handlers.empty() && state_->registry.warning.empty()))
            return "No command hooks found.";
        return state_->registry.list();
    }
    const bool trust = arguments.size() == 18 && arguments.substr(0, 6) == "trust ";
    if (state_ && (trust || (arguments.size() == 20 && arguments.substr(0, 8) == "disable "))) {
        auto& registry = state_->registry;
        const auto id = arguments.substr(arguments.size() - 12);
        for (auto& handler : registry.handlers) {
            if (std::memcmp(handler.id.data(), id.data(), 12) != 0) continue;
            if (!registry.saveTrust(handler, trust ? Approval::Trusted : Approval::Disabled))
                return std::unexpected("Cannot save hook trust");
            return concat({label(handler.action.event), trust ? " hook trusted" : " hook disabled"});
        }
    }
    return std::unexpected("Use /hooks [trust|disable ID]");
}

void Hooks::State::launch(const HookTurn& turn, const HookEvent& event, std::list<Job>& jobs) {
    // Execute one synchronous command on the turn worker. Launch the
    // others first so they still run concurrently. List nodes keep the
    // addresses captured by running workers stable.
    for (const auto& handler : registry.handlers) {
        if (!hooks::selects(handler, event)) continue;
        notice(turn, handler.status);
        const bool async = handler.action.async;
        if (async && background.size() >= 8) {
            notice(turn, "Async hook limit reached");
            continue;
        }
        auto& queue = async ? background : jobs;
        auto& job = queue.emplace_back(handler.action, payload(turn, event, registry.cwd, handler.roots),
                                       async ? cancel.get_token() : turn.token);
        if (async || jobs.size() > 1) job.launch();
    }
    if (!jobs.empty()) jobs.front().run();
}

std::string Hooks::run(const HookTurn& turn, const HookEvent& event, std::string* input) {
    if (!state_ || turn.token.stop_requested()) return {};
    auto& registry = state_->registry;
    HookDecision decision;
    if (!state_->warned) {
        state_->warned = true;
        notice(turn, registry.warning);
        if (std::ranges::any_of(registry.handlers, [](const auto& h) { return h.approval == Approval::Pending; }))
            notice(turn, "Untrusted hooks skipped. Review with /hooks.");
    }
    state_->collect(turn);
    std::list<Job> jobs;
    state_->launch(turn, event, jobs);

    // Present results in declaration order. A denial wins over all
    // rewrites, otherwise the last rewrite to finish wins.
    std::chrono::steady_clock::time_point latest;
    for (auto& job : jobs) {
        job.join();
        auto& outcome = job.output;
        state_->accept(turn, outcome);
        auto& effect = outcome.decision;
        decision.stop |= effect.stop;
        if (!effect.block.empty()) {
            if (!decision.block.empty()) decision.block += "\n";
            decision.block += effect.block;
        }
        if (!effect.updated_input.empty() && outcome.finished >= latest) {
            decision.updated_input = std::move(effect.updated_input);
            latest = outcome.finished;
        }
    }
    if (decision.stop && event.name == stop) return {};
    if (input && decision.block.empty() && !decision.updated_input.empty()) *input = std::move(decision.updated_input);
    return std::move(decision.block);
}

void Hooks::appendContext(const HookTurn& turn, std::vector<std::string>& items) {
    state_->collect(turn);
    for (const auto& context : state_->pending) {
        std::string text = json::object(
            R"({"type":"message","role":"developer","content":[{"type":"input_text","text":$}]})", context);
        items.push_back(std::move(text));
    }
    state_->pending.clear();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
