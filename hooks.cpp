// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "hooks.h"

#include <bearssl_hash.h>
#include <regex.h>

#include <fcntl.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "bash.h"
#include "concat.h"
#include "event-emitter.h"
#include "io.h"
#include "json.h"
#include "size-policy.h"
#include "skills.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using View = std::string_view;
constexpr View start = "SessionStart";
constexpr View prompt = "UserPromptSubmit";
constexpr View pre = "PreToolUse";
constexpr View post = "PostToolUse";
constexpr View stop = "Stop";

View trim(View text) {
    constexpr View space = " \t\r\n";
    text = text.substr(0, text.find_last_not_of(space) + 1);
    return text.empty() ? text : text.substr(text.find_first_not_of(space));
}

void require(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

bool object(View text) {
    std::size_t position = 0;
    return text.starts_with('{') && json::skipJsonValue(text, position) && position == text.size();
}

View member(View data, View key) {
    const auto value = json::findJsonMember(data, key);
    require(value.has_value(), "Expected an object");
    return value->value_or(View{});
}

std::string field(View data, View key) {
    const auto value = member(data, key);
    if (value.empty() || value == "null") return {};
    auto result = json::string(value);
    require(result && !result->contains('\0'), "Expected a string");
    return std::move(*result);
}

bool flag(View data, View key, bool fallback = false) {
    const auto value = member(data, key);
    if (value.empty()) return fallback;
    require(value == "true" || value == "false", "Expected a boolean");
    return value == "true";
}

std::size_t number(View data, View key, std::size_t fallback) {
    const auto value = member(data, key);
    if (value.empty()) return fallback;
    const auto parsed = json::unsignedInteger<std::size_t>(value);
    if (!parsed) throw std::runtime_error("Expected a non-negative integer");
    return *parsed;
}

std::vector<View> array(View data, View key) {
    const auto value = member(data, key);
    if (value.empty()) return {};
    auto elements = json::jsonArrayElements(value);
    require(elements.has_value(), "Expected a list of hooks");
    return std::move(*elements);
}

std::string quote(View value) {
    std::string text;
    json::appendJsonString(text, value);
    return text;
}

// Bind a review to a particular declaration and location. A project
// cannot borrow an approval by copying another project's hooks.json.
std::string fingerprint(View identity) {
    std::array<unsigned char, br_sha256_SIZE> digest{};
    br_sha256_context context{};
    br_sha256_init(&context);
    br_sha256_update(&context, identity.data(), identity.size());
    br_sha256_out(&context, digest.data());
    constexpr View digits = "0123456789abcdef";
    std::string result;
    for (const auto byte : digest) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

struct Handler {
    View event;
    std::string path;
    std::string matcher;
    std::string command;
    std::string status;
    std::string id;
    std::size_t timeout_seconds;
    std::size_t limit;
    bool roots;
    bool async;
    bool fail_closed;
    bool trusted = false;
    bool disabled = false;
};

bool matches(const std::string& pattern, const std::string& name) {
    if (pattern.empty() || pattern == "*") return true;
    if (pattern.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_|") == View::npos) {
        return ("|" + pattern + "|").contains("|" + name + "|");
    }
    regex_t compiled{};
    require(regcomp(&compiled, pattern.c_str(), REG_EXTENDED | REG_NOSUB) == 0, "Invalid matcher");
    const bool match = regexec(&compiled, name.c_str(), 0, nullptr, 0) == 0;
    regfree(&compiled);
    return match;
}

Handler parseHandler(View data, View event, const std::string& path, const std::string& matcher, View index) {
    require(field(data, "type") == "command", "Only command hooks are supported");
    const auto policy = field(data, "onFailure");
    require(policy.empty() || policy == "block" || policy == "continue", "Invalid onFailure");
    const auto seconds = number(data, "timeout", 600);
    require(seconds <= 31'536'000, "Timeout exceeds one year");
    Handler handler{
        .event = event,
        .path = path,
        .matcher = matcher,
        .command = field(data, "command"),
        .status = field(data, "statusMessage"),
        .id = fingerprint(concat({quote(path), event, index, quote(matcher), data})),
        .timeout_seconds = std::max(seconds, std::size_t{1}),
        .limit = number(data, "additionalContextLimit", 2500),
        .roots = flag(data, "includeWorkspaceRoots"),
        .async = flag(data, "async"),
        .fail_closed = policy == "block",
    };
    require(!trim(handler.command).empty(), "Empty hook command");
    require(!handler.async || !handler.fail_closed, "Async hooks cannot block on failure");
    return handler;
}

struct Registry {
    std::vector<Handler> handlers;
    std::string warning;
    std::string trust_path;
    std::string cwd;

    void load(const std::string& path) {
        const io::File file(path, O_RDONLY | O_NONBLOCK);
        if (!file) return;
        try {
            constexpr auto max_bytes = std::size_t{1024} * 1024;
            const auto size = file.size().value_or(0);
            if (size > max_bytes) throw std::runtime_error("Oversized hooks.json");
            const auto contents = file.readAt(0, static_cast<std::size_t>(size));
            if (!contents) throw std::runtime_error("Cannot read hooks.json");
            require(object(trim(*contents)), "Invalid or oversized hooks.json");
            const auto hooks = member(*contents, "hooks");
            if (hooks.empty()) return;
            for (const auto event : {start, prompt, pre, post, stop}) {
                std::size_t group_index = 0;
                for (const auto group : array(hooks, event)) {
                    const auto matcher = event == prompt || event == stop ? std::string{} : field(group, "matcher");
                    static_cast<void>(matches(matcher, ""));
                    std::size_t index = 0;
                    for (const auto data : array(group, "hooks")) {
                        const auto key = std::to_string(group_index) + ":" + std::to_string(index++);
                        try {
                            handlers.push_back(parseHandler(data, event, path, matcher, key));
                        } catch (const std::exception& error) {
                            warning += concat({quote(path), " ", event, ": ", error.what(), "\n"});
                        }
                    }
                    ++group_index;
                }
            }
        } catch (const std::exception& error) {
            warning += concat({quote(path), ": ", error.what(), "\n"});
        }
    }

    void discover() {
        std::error_code error;
        auto dir = std::filesystem::current_path(error);
        const auto home = codexHomeDirectory();
        if (error || home.empty()) return;
        cwd = dir.string();
        trust_path = (home / "microcodex-hook-trust").string();
        load((home / "hooks.json").string());
        std::vector<std::filesystem::path> layers;
        while (true) {
            layers.push_back(dir / ".codex");
            if (std::filesystem::exists(dir / ".git", error)) break;
            if (dir == dir.root_path()) {
                layers.resize(1);
                break;
            }
            dir = dir.parent_path();
        }
        std::ranges::reverse(layers);
        for (const auto& layer : layers) {
            if (layer != home) load((layer / "hooks.json").string());
        }
        if (handlers.empty()) return;
        io::LineReader trust(trust_path);
        std::string line;
        while (trust.getline(line)) {
            if (line.size() != 65 || (line.front() != '+' && line.front() != '-')) continue;
            for (auto& handler : handlers) {
                if (line.ends_with(handler.id)) {
                    handler.trusted = line.front() == '+';
                    handler.disabled = !handler.trusted;
                }
            }
        }
    }

    [[nodiscard]] std::string list() const {
        std::string result = warning;
        for (const auto& handler : handlers) {
            View status = handler.disabled ? "disabled" : "review";
            if (handler.trusted) status = "trusted";
            result += concat({handler.event, " ", quote(handler.matcher), " [", status, "] ", quote(handler.path), "\n",
                              quote(handler.command), "\n/hooks ", handler.trusted ? "disable " : "trust ",
                              View(handler.id).substr(0, 12), "\n"});
        }
        if (result.empty()) return "No command hooks found.";
        return result;
    }
};

void notice(const HookTurn& turn, View text) {
    if (turn.events && !text.empty()) {
        turn.events->emit(
            {.type = CodexEventType::HookMessage, .turn_id = std::string(turn.turn), .text = std::string(text)});
    }
}

std::string toolName(const std::string& name) {
    if (name == "bash") return "Bash";
    if (name == "agent") return "spawn_agent";
    return name;
}

bool selects(const Handler& handler, const HookEvent& event) {
    if (!handler.trusted || handler.event != event.name) return false;
    if (!event.tool) return handler.matcher.empty() || matches(handler.matcher, std::string(event.text));
    const auto& name = event.tool->name;
    if (matches(handler.matcher, name) || matches(handler.matcher, toolName(name))) return true;
    if ((name == "edit" || name == "write") && matches(handler.matcher, "apply_patch")) return true;
    std::string alias = name;
    if (!alias.empty() && alias.front() >= 'a' && alias.front() <= 'z') alias.front() -= 'a' - 'A';
    return matches(handler.matcher, alias);
}

std::string toolResponse(const HookEvent& event) {
    if (event.tool->name == "bash" && object(event.output)) {
        const auto out = json::requiredJsonString(event.output, "stdout");
        const auto err = json::requiredJsonString(event.output, "stderr");
        if (out && err) return quote(*out + *err);
    }
    return quote(event.output);
}

std::string payload(const HookTurn& turn, const HookEvent& event, View cwd, bool roots) {
    std::string text =
        concat({R"({"hook_event_name":)", quote(event.name), R"(,"session_id":)", quote(turn.session),
                R"(,"transcript_path":)", turn.transcript.empty() ? "null" : quote(turn.transcript), R"(,"cwd":)",
                quote(cwd), R"(,"model":)", quote(turn.model), R"(,"permission_mode":"bypassPermissions")"});
    if (event.name == start) {
        text += R"(,"source":)" + quote(event.text);
    } else {
        text += R"(,"turn_id":)" + quote(turn.turn);
    }
    if (event.name == prompt) text += R"(,"prompt":)" + quote(event.text);
    if (event.tool) {
        const auto& call = *event.tool;
        const auto args = trim(call.arguments);
        text += concat({R"(,"tool_name":)", quote(toolName(call.name)), R"(,"tool_use_id":)", quote(call.call_id),
                        R"(,"tool_input":)", object(args) ? args : "null"});
        if (event.name == post) text += R"(,"tool_response":)" + toolResponse(event);
    }
    if (event.name == stop) {
        text += concat({R"(,"stop_hook_active":)", event.stop_active ? "true" : "false",
                        R"(,"last_assistant_message":)", event.text.empty() ? "null" : quote(event.text)});
    }
    if (roots && (event.tool || event.name == stop)) text += R"(,"workspace_roots":[)" + quote(cwd) + "]";
    return text + "}";
}

std::string spill(std::string text, std::size_t limit) {
    if (limit == 0 || (text.size() + 3) / 4 <= limit) return text;
    std::error_code error;
    auto path = (std::filesystem::temp_directory_path(error) / "microcodex-hook.XXXXXX").string();
    const int fd = error ? -1 : mkstemp(path.data());
    const bool saved = fd != -1 && io::writeAll(fd, text);
    if (fd != -1) close(fd);
    if (!saved && fd != -1) unlink(path.c_str());
    auto left = limit * 2;
    auto right = text.size() - left;
    while (left != 0 && (static_cast<unsigned char>(text[left]) & 0xc0) == 0x80) --left;
    while (right < text.size() && (static_cast<unsigned char>(text[right]) & 0xc0) == 0x80) ++right;
    text.replace(left, right - left, saved ? "\n[Full hook output: " + path + "]\n" : "\n[Hook output truncated]\n");
    return text;
}

struct Outcome {
    HookDecision decision;
    std::string context;
    std::string message;
    std::chrono::steady_clock::time_point finished;
};

void parsePre(View data, HookDecision& decision, View specific) {
    const auto permission = field(specific, "permissionDecision");
    const auto reason = field(specific, "permissionDecisionReason");
    const auto updated = member(specific, "updatedInput");
    if (permission.empty() && reason.empty() && updated.empty()) {
        const auto legacy = field(data, "decision");
        const auto feedback = field(data, "reason");
        if (legacy.empty() && feedback.empty()) return;
        require(legacy == "block" && !trim(feedback).empty(), "Invalid PreToolUse decision");
        decision.block = trim(feedback);
    } else if (permission == "deny" && updated.empty() && !trim(reason).empty()) {
        decision.block = trim(reason);
    } else {
        require(permission == "allow" && object(updated), "Expected deny with a reason or allow with updatedInput");
        decision.updated_input = updated;
    }
}

void parseOutput(Outcome& result, const Handler& handler, View data) {
    const auto event = handler.event;
    if (data.empty()) return;
    if (!data.starts_with('{') && !data.starts_with('[')) {
        require(event != stop, "Invalid stop hook JSON");
        if (event == start || event == prompt) result.context = data;
        return;
    }
    require(object(data), "Invalid hook JSON");
    result.message = field(data, "systemMessage");
    auto specific = member(data, "hookSpecificOutput");
    if (specific.empty() || specific == "null")
        specific = "{}";
    else
        require(event != stop && field(specific, "hookEventName") == event, "Incorrect hookEventName");
    const auto keep_going = flag(data, "continue", true);
    const auto suppress = flag(data, "suppressOutput");
    const auto stop_reason = field(data, "stopReason");
    const auto decision = field(data, "decision");
    const auto reason = field(data, "reason");
    auto& effect = result.decision;
    if (event == pre) {
        require(keep_going && !suppress && stop_reason.empty(), "Unsupported PreToolUse control");
        parsePre(data, effect, specific);
    } else if (!keep_going) {
        effect.stop = true;
        effect.block = stop_reason.empty() ? std::string(event) + " hook stopped execution" : stop_reason;
        if (event == post && !trim(reason).empty()) effect.block = reason;
    } else if (!decision.empty()) {
        require(event != start && decision == "block" && !trim(reason).empty(), "Expected block with a reason");
        effect.block = trim(reason);
    }
    if (event == post) {
        require(!suppress && member(specific, "updatedMCPToolOutput").empty() &&
                    (!keep_going || !decision.empty() || reason.empty()),
                "Unsupported PostToolUse control");
    }
    result.context = field(specific, "additionalContext");
}

Outcome execute(const Handler& handler, View input, const std::stop_token token) {
    Outcome result;
    try {
        const auto command = runHookCommand(handler.command, input, handler.timeout_seconds, token);
        result.finished = std::chrono::steady_clock::now();
        if (!command) throw std::runtime_error(command.error());
        if (command->error_code == 0) {
            parseOutput(result, handler, trim(command->output));
        } else if (command->error_code == 2 && handler.event != start && !trim(command->errors).empty()) {
            result.decision.block = trim(command->errors);
        } else {
            throw std::runtime_error("exit code " + std::to_string(command->error_code));
        }
    } catch (const std::exception& error) {
        result = {.message = concat({handler.event, " hook failed: ", error.what()})};
        if (handler.fail_closed) result.decision.block = result.message;
    }
    if (handler.async) result.decision = {};
    if (!result.context.empty()) result.context = spill(std::move(result.context), handler.limit);
    return result;
}

struct Job {
    Outcome output;
    std::atomic<bool> done = false;
    std::jthread worker;

    Job(const Handler& handler, std::string input, const std::stop_token token)
        : worker([this, handler, input = std::move(input), token](const std::stop_token cancel) {
              output = execute(handler, input, handler.async ? cancel : token);
              done = true;
          }) {}
};

}  // namespace

struct Hooks::State {
    Registry registry;
    std::vector<std::unique_ptr<Job>> background;
    std::vector<std::string> pending;
    bool warned = false;

    void accept(const HookTurn& turn, Outcome& outcome) {
        notice(turn, outcome.message);
        if (!outcome.context.empty()) pending.push_back(std::move(outcome.context));
    }

    void collect(const HookTurn& turn) {
        std::erase_if(background, [&](auto& job) {
            if (!job->done) return false;
            accept(turn, job->output);
            return true;
        });
    }
};

Hooks::Hooks() : state_(std::make_unique<State>()) { state_->registry.discover(); }
Hooks::~Hooks() { reset(); }

void Hooks::reset() {
    for (auto& job : state_->background) job->worker.request_stop();
    state_->background.clear();
    state_->pending.clear();
}

std::expected<std::string, std::string> Hooks::review(View arguments) {
    auto& registry = state_->registry;
    if (arguments.empty()) {
        registry = {};
        registry.discover();
        return registry.list();
    }
    const bool trust = arguments.starts_with("trust ");
    if (trust || arguments.starts_with("disable ")) {
        const auto id = arguments.substr(trust ? 6 : 8);
        for (auto& handler : registry.handlers) {
            if (id.size() != 12 || !handler.id.starts_with(id)) continue;
            const io::File file(registry.trust_path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
            if (!file || !io::writeAll(file.get(), concat({trust ? "+" : "-", handler.id, "\n"}))) {
                return std::unexpected("Cannot save hook trust");
            }
            handler.trusted = trust;
            handler.disabled = !trust;
            return concat({handler.event, trust ? " hook trusted" : " hook disabled"});
        }
    }
    return std::unexpected("Run /hooks to review commands, then /hooks trust <id> or /hooks disable <id>");
}

HookDecision Hooks::run(const HookTurn& turn, const HookEvent& event) {
    auto& registry = state_->registry;
    HookDecision decision;
    if (turn.token.stop_requested() || (registry.handlers.empty() && registry.warning.empty())) return decision;
    if (!state_->warned) {
        state_->warned = true;
        notice(turn, registry.warning);
        if (std::ranges::any_of(registry.handlers, [](const auto& h) { return !h.trusted && !h.disabled; })) {
            notice(turn, "Untrusted hooks skipped. Review with /hooks.");
        }
    }
    state_->collect(turn);
    std::vector<std::unique_ptr<Job>> jobs;
    for (const auto& handler : registry.handlers) {
        if (!selects(handler, event)) continue;
        notice(turn, handler.status);
        if (handler.async && state_->background.size() >= 8) {
            notice(turn, "Async hook limit reached");
            continue;
        }
        auto& queue = handler.async ? state_->background : jobs;
        queue.push_back(std::make_unique<Job>(handler, payload(turn, event, registry.cwd, handler.roots), turn.token));
    }

    // Present results in declaration order. A denial wins over all
    // rewrites, otherwise the last rewrite to finish wins.
    std::chrono::steady_clock::time_point latest;
    for (auto& job : jobs) {
        job->worker.join();
        auto& outcome = job->output;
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
    if (!decision.block.empty()) decision.updated_input.clear();
    return decision;
}

void Hooks::appendContext(const HookTurn& turn, std::vector<std::string>& items) {
    state_->collect(turn);
    for (const auto& context : state_->pending) {
        items.push_back(concat({R"({"type":"message","role":"developer","content":[{"type":"input_text","text":)",
                                quote(context), "}]}"}));
    }
    state_->pending.clear();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
