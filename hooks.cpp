// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "hooks.h"

#include <bearssl_hash.h>

#include <fcntl.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cwctype>
#include <expected>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "api.h"
#include "bash.h"
#include "concat.h"
#include "conversation.h"
#include "event-emitter.h"
#include "io.h"
#include "json.h"
#include "response-item.h"
#include "size-policy.h"
#include "skills.h"
#include "slash-command.h"
#include "workspace-snapshot.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using View = std::string_view;
constexpr View start = "SessionStart";
constexpr View prompt = "UserPromptSubmit";
constexpr View pre = "PreToolUse";
constexpr View post = "PostToolUse";
constexpr View stop = "Stop";

[[gnu::noinline]] View trim(View text) {
    constexpr View space = " \t\r\n";
    text = text.substr(0, text.find_last_not_of(space) + 1);
    return text.empty() ? text : text.substr(text.find_first_not_of(space));
}

[[gnu::noinline]] bool object(View text) {
    std::size_t position = 0;
    return text.starts_with('{') && json::skipJsonValue(text, position) && position == text.size();
}

// Keep the first field error and discard the whole declaration or result
// at its boundary. Absent optional fields still take their defaults.
struct Decoder {
    const char* error = nullptr;
    [[gnu::noinline]] void require(bool valid, const char* message) {
        if (!valid && !error) error = message;
    }

    [[gnu::noinline]] View member(View data, View key) {
        const auto value = json::findJsonMember(data, key);
        require(value.has_value(), "Expected an object");
        return value ? value->value_or(View{}) : View{};
    }

    [[gnu::noinline]] std::string field(View data, View key) {
        const auto value = member(data, key);
        if (value.empty() || value == "null") return {};
        auto result = json::string(value);
        require(result && !result->contains('\0'), "Expected a string");
        return result ? std::move(*result) : std::string{};
    }

    [[gnu::noinline]] bool flag(View data, View key, bool fallback = false) {
        const auto value = member(data, key);
        if (value.empty()) return fallback;
        require(value == "true" || value == "false", "Expected a boolean");
        return value == "true";
    }

    [[gnu::noinline]] std::size_t number(View data, View key, std::size_t fallback) {
        const auto value = member(data, key);
        if (value.empty()) return fallback;
        const auto parsed = json::unsignedInteger<std::size_t>(value);
        require(parsed.has_value(), "Expected unsigned integer");
        return parsed.value_or(fallback);
    }

    [[gnu::noinline]] std::vector<View> array(View data, View key) {
        const auto value = member(data, key);
        if (value.empty()) return {};
        auto elements = json::jsonArrayElements(value);
        require(elements.has_value(), "Expected an array");
        return elements ? std::move(*elements) : std::vector<View>{};
    }
};

[[gnu::noinline]] std::string quote(View value) {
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

// Only this part of a declaration has to outlive a registry reload.
struct Command {
    View event;
    std::string command;
    std::size_t timeout_seconds = 0;
    std::size_t limit = 0;
    bool async = false;
    bool fail_closed = false;
};

// Values are the record prefixes in the trust log.
enum class Approval : char { Pending = 0, Trusted = '+', Disabled = '-' };

struct Handler {
    Command action;
    std::string path;
    std::string matcher;
    std::string status;
    std::string id;
    bool roots = false;
    Approval approval = Approval::Pending;
};

// An expression transforms a set of possible offsets in a tool name or
// session source. Start at every offset for an unanchored search. Alternation
// unions the results and repetition stops when no new offsets are reachable.
// Keeping one byte per offset avoids enumerating backtracking paths.
struct Matcher {
    using Offsets = std::string;
    View rest;
    View name;
    bool valid = true;

    bool take(char token) {
        if (!rest.starts_with(token)) return false;
        rest.remove_prefix(1);
        return true;
    }

    static void merge(Offsets& into, const Offsets& from) {
        for (std::size_t i = 0; i < into.size(); ++i)
            if (from[i] != 0) into[i] = 1;
    }

    void check(bool ok) { valid &= ok; }

    unsigned literal() {
        take('\\');
        if (rest.empty()) {
            valid = false;
            return 0;
        }
        const auto ch = static_cast<unsigned char>(rest.front());
        rest.remove_prefix(1);
        return ch;
    }

    // Hook targets are tool identifiers and session sources. Use the same
    // character set for literal, wildcard and bracket atoms.
    using Characters = std::array<bool, 256>;
    void namedClass(std::span<bool> chars) {
        const auto end = rest.find(":]");
        if (end == View::npos) {
            valid = false;
            return;
        }
        const auto tag = std::wctype(std::string(rest.substr(0, end)).c_str());
        if (tag == 0) {
            valid = false;
            return;
        }
        rest.remove_prefix(end + 2);
        for (std::size_t i = 0; i < chars.size(); ++i)
            if (std::iswctype(static_cast<std::wint_t>(i), tag) != 0) chars[i] = true;
    }

    void bracket(std::span<bool> chars) {
        const bool negate = take('^');
        for (;;) {
            if (rest.starts_with("[:")) {
                rest.remove_prefix(2);
                namedClass(chars);
            } else {
                const auto first = literal();
                auto last = first;
                if (!rest.starts_with("-]") && take('-')) last = literal();
                check(last >= first);
                for (auto i = first; i <= last; ++i) chars[i] = true;
            }
            if (!valid || take(']')) break;
        }
        if (negate)
            for (auto& ch : chars) ch = !ch;
    }

    [[gnu::noinline]] void atom(Offsets& offsets, unsigned depth) {
        check(!rest.empty() && !View("*+?{").contains(rest.front()));
        if (take('(')) {
            offsets = expression(offsets, depth + 1);
            check(take(')'));
            return;
        }
        if (take('^')) {
            std::fill(offsets.begin() + 1, offsets.end(), 0);
            return;
        }
        if (take('$')) {
            std::fill(offsets.begin(), offsets.end() - 1, 0);
            return;
        }
        Characters storage{};
        const std::span chars(storage);
        if (take('['))
            bracket(chars);
        else if (take('.'))
            std::ranges::fill(chars, true);
        else
            chars[literal()] = true;
        for (auto i = name.size(); i > 0; --i) {
            offsets[i] = chars[static_cast<unsigned char>(name[i - 1])] ? offsets[i - 1] : char{0};
        }
        offsets[0] = 0;
    }

    std::size_t count() {
        const auto digits = rest.substr(0, rest.find_first_not_of("0123456789"));
        const auto n = json::unsignedInteger<std::size_t>(digits);
        check(n.has_value());
        rest.remove_prefix(digits.size());
        return n.value_or(0);
    }

    void term(Offsets& offsets, unsigned depth) {
        const auto begin = rest;
        auto next = offsets;
        atom(next, depth);
        std::size_t low = 1;
        auto high = View::npos;
        if (take('{')) {
            low = count();
            high = low;
            if (take(',')) high = rest.starts_with('}') ? View::npos : count();
            check(take('}') && high >= low);
        } else if (take('*'))
            low = 0;
        else if (take('?')) {
            low = 0;
            high = 1;
        } else if (!take('+')) {
            offsets.swap(next);
            return;
        }

        const auto after = rest;
        for (std::size_t i = 0; valid && i < high && offsets != next; ++i) {
            if (i >= low) merge(next, offsets);
            if (offsets == next) break;
            offsets = next;
            if (i + 1 == high) break;
            rest = begin;
            atom(next, depth);
        }
        rest = after;
    }

    [[gnu::noinline]] Offsets expression(const Offsets& initial, unsigned depth) {
        if (depth >= 64) {
            valid = false;
            return initial;
        }
        Offsets result(initial.size(), 0);
        for (;;) {
            auto offsets = initial;
            while (valid && !rest.empty() && !View(")|").contains(rest.front())) term(offsets, depth);
            merge(result, offsets);
            if (!valid || !take('|')) break;
        }
        return result;
    }

    bool search() {
        const auto result = expression(Offsets(name.size() + 1, 1), 0);
        check(rest.empty());
        return result.contains(char{1});
    }
};

[[gnu::noinline]] bool matches(View pattern, View name, bool* valid = nullptr) {
    if (pattern.empty() || pattern == "*") return true;
    if (pattern.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_|") != View::npos) {
        Matcher matcher{.rest = pattern, .name = name};
        const bool found = matcher.search();
        if (valid) *valid = matcher.valid;
        return matcher.valid && found;
    }
    for (;;) {
        const auto bar = pattern.find('|');
        if (pattern.substr(0, bar) == name) return true;
        if (bar == View::npos) return false;
        pattern.remove_prefix(bar + 1);
    }
}

struct Declaration : Decoder {
    void parseHandler(Handler& handler, View data, View event, const std::string& path, const std::string& matcher,
                      View index) {
        require(field(data, "type") == "command", "Expected a command hook");
        const auto policy = field(data, "onFailure");
        require(policy.empty() || policy == "block" || policy == "continue", "Invalid onFailure");
        const auto seconds = number(data, "timeout", 600);
        require(seconds <= 31'536'000, "Timeout exceeds one year");
        auto& action = handler.action;
        action.event = event;
        action.command = field(data, "command");
        action.timeout_seconds = std::max(seconds, std::size_t{1});
        action.limit = number(data, "additionalContextLimit", 2500);
        action.async = flag(data, "async");
        action.fail_closed = policy == "block";
        require(!trim(action.command).empty(), "Empty hook command");
        require(!action.async || !action.fail_closed, "Async hooks cannot block on failure");
        handler.path = path;
        handler.matcher = matcher;
        handler.status = field(data, "statusMessage");
        handler.id = fingerprint(concat({quote(path), event, index, quote(matcher), data}));
        handler.roots = flag(data, "includeWorkspaceRoots");
    }
};

struct Registry {
    std::list<Handler> handlers;
    std::string warning;
    std::string trust_path;
    std::string cwd;

    void loadGroup(Decoder& fields, View group, View event, const std::string& path, std::size_t group_index) {
        const auto matcher = event == prompt || event == stop ? std::string{} : fields.field(group, "matcher");
        bool valid = true;
        static_cast<void>(matches(matcher, "", &valid));
        fields.require(valid, "Invalid matcher");
        if (fields.error) return;
        std::size_t index = 0;
        for (const auto data : fields.array(group, "hooks")) {
            const auto key = std::to_string(group_index) + ":" + std::to_string(index++);
            Declaration declaration;
            declaration.parseHandler(handlers.emplace_back(), data, event, path, matcher, key);
            if (declaration.error) {
                handlers.pop_back();
                warning += concat({quote(path), " ", event, ": ", declaration.error, "\n"});
            }
        }
    }

    [[gnu::noinline]] void read(const io::File& file, const std::string& path) {
        constexpr auto max_bytes = std::size_t{1024} * 1024;
        const auto contents = file.readAt(0, std::min<std::size_t>(max_bytes + 1, file.size().value_or(0)));
        if (!contents || contents->size() > max_bytes || !object(trim(*contents))) {
            warning += quote(path) + ": Invalid hooks.json or over 1 MiB\n";
            return;
        }
        Decoder fields;
        const auto hooks = fields.member(*contents, "hooks");
        if (hooks.empty()) return;
        for (const auto event : {start, prompt, pre, post, stop}) {
            std::size_t group_index = 0;
            for (const auto group : fields.array(hooks, event)) {
                loadGroup(fields, group, event, path, group_index++);
                if (fields.error) break;
            }
            if (fields.error) {
                warning += concat({quote(path), ": ", fields.error, "\n"});
                break;
            }
        }
    }

    [[gnu::noinline]] void readTrust() {
        io::LineReader trust(trust_path);
        std::string line;
        while (trust.getline(line)) {
            if (line.size() != 65 || (line.front() != '+' && line.front() != '-')) continue;
            for (auto& handler : handlers) {
                if (line.ends_with(handler.id)) {
                    handler.approval = static_cast<Approval>(line.front());
                }
            }
        }
    }

    bool saveTrust(Handler& handler, Approval approval) const {
        const io::File file(trust_path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
        const char prefix = static_cast<char>(approval);
        if (!file || !io::writeAll(file.get(), concat({View(&prefix, 1), handler.id, "\n"}))) return false;
        handler.approval = approval;
        return true;
    }

    [[nodiscard]] [[gnu::noinline]] std::string list() const {
        std::string result = warning;
        for (const auto& handler : handlers) {
            View status = handler.approval == Approval::Disabled ? "disabled" : "review";
            if (handler.approval == Approval::Trusted) status = "trusted";
            result += handler.action.event;
            result += ' ';
            json::appendJsonString(result, handler.matcher);
            result += concat({" [", status, "] "});
            json::appendJsonString(result, handler.path);
            result += '\n';
            json::appendJsonString(result, handler.action.command);
            result += handler.approval == Approval::Trusted ? "\n/hooks disable " : "\n/hooks trust ";
            result += View(handler.id).substr(0, 12);
            result += '\n';
        }
        return result;
    }
};

void notice(const HookTurn& turn, View text) {
    if (turn.events && !text.empty()) {
        turn.events->emit(
            {.type = CodexEventType::HookMessage, .turn_id = std::string(turn.turn), .text = std::string(text)});
    }
}

View toolName(View name) {
    if (name == "bash") return "Bash";
    if (name == "agent") return "spawn_agent";
    return name;
}

bool selects(const Handler& handler, const HookEvent& event) {
    if (handler.approval != Approval::Trusted || handler.action.event != event.name) return false;
    if (!event.tool) return handler.matcher.empty() || matches(handler.matcher, event.text);
    const auto& name = event.tool->name;
    if (matches(handler.matcher, name)) return true;
    const auto canonical = toolName(name);
    if (canonical != name && matches(handler.matcher, canonical)) return true;
    if ((name == "edit" || name == "write") && matches(handler.matcher, "apply_patch")) return true;
    std::string alias = name;
    if (!alias.empty() && alias.front() >= 'a' && alias.front() <= 'z') alias.front() -= 'a' - 'A';
    return alias != name && alias != canonical && matches(handler.matcher, alias);
}

[[gnu::noinline]] void property(std::string& text, const char* key, View value) {
    if (text.size() > 1) text += ',';
    json::appendJsonString(text, key);
    text += ':';
    json::appendJsonString(text, value);
}

void toolResponse(std::string& text, const HookEvent& event) {
    if (event.tool->name == "bash" && object(event.output)) {
        const auto out = json::requiredJsonString(event.output, "stdout");
        const auto err = json::requiredJsonString(event.output, "stderr");
        if (out && err) {
            property(text, "tool_response", *out + *err);
            return;
        }
    }
    property(text, "tool_response", event.output);
}

std::string payload(const HookTurn& turn, const HookEvent& event, View cwd, bool roots) {
    std::string text = "{";
    property(text, "hook_event_name", event.name);
    property(text, "session_id", turn.session);
    if (turn.transcript.empty())
        text += R"(,"transcript_path":null)";
    else
        property(text, "transcript_path", turn.transcript);
    property(text, "cwd", cwd);
    property(text, "model", turn.model);
    property(text, "permission_mode", "bypassPermissions");
    if (event.name == start)
        property(text, "source", event.text);
    else
        property(text, "turn_id", turn.turn);
    if (event.name == prompt) property(text, "prompt", event.text);
    if (event.tool) {
        const auto& call = *event.tool;
        const auto args = trim(call.arguments);
        property(text, "tool_name", toolName(call.name));
        property(text, "tool_use_id", call.call_id);
        text += R"(,"tool_input":)";
        text += object(args) ? args : "null";
        if (event.name == post) toolResponse(text, event);
    }
    if (event.name == stop) {
        text += R"(,"stop_hook_active":)";
        text += event.stop_active ? "true" : "false";
        if (event.text.empty())
            text += R"(,"last_assistant_message":null)";
        else
            property(text, "last_assistant_message", event.text);
    }
    if (roots && (event.tool || event.name == stop)) {
        text += R"(,"workspace_roots":[)";
        json::appendJsonString(text, cwd);
        text += ']';
    }
    text += '}';
    return text;
}

void spill(std::string& text, std::size_t limit) {
    if (limit == 0 || (text.size() + 3) / 4 <= limit) return;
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
}

struct Outcome {
    HookDecision decision;
    std::string context;
    std::string message;
    std::chrono::steady_clock::time_point finished;
};

struct Output : Decoder {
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
            require(permission == "allow" && object(updated), "Expected deny + reason or allow + updatedInput");
            decision.updated_input = updated;
        }
    }

    void parseOutput(Outcome& result, const Command& handler, View data) {
        const auto event = handler.event;
        if (data.empty()) return;
        if (!data.starts_with('{') && !data.starts_with('[')) {
            require(event != stop, "Invalid hook JSON");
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
            require(keep_going && !suppress && stop_reason.empty(), "Unsupported hook control");
            parsePre(data, effect, specific);
        } else if (!keep_going) {
            effect.stop = true;
            effect.block = stop_reason.empty() ? std::string(event) + " hook stopped execution" : stop_reason;
            if (event == post && !trim(reason).empty()) effect.block = reason;
        } else if (!decision.empty()) {
            require(event != start && decision == "block" && !trim(reason).empty(), "Expected block + reason");
            effect.block = trim(reason);
        }
        if (event == post) {
            require(!suppress && member(specific, "updatedMCPToolOutput").empty() &&
                        (!keep_going || !decision.empty() || reason.empty()),
                    "Unsupported hook control");
        }
        result.context = field(specific, "additionalContext");
    }
};

[[gnu::noinline]] void execute(Outcome& result, const Command& handler, View input, const std::stop_token token) {
    const auto command = runHookCommand(handler.command, input, handler.timeout_seconds, token);
    result.finished = std::chrono::steady_clock::now();
    std::string failure;
    if (!command)
        failure = command.error();
    else if (command->error_code == 0) {
        Output fields;
        fields.parseOutput(result, handler, trim(command->output));
        if (fields.error) failure = fields.error;
    } else if (command->error_code == 2 && handler.event != start && !trim(command->errors).empty()) {
        result.decision.block = trim(command->errors);
    } else {
        failure = "exit code " + std::to_string(command->error_code);
    }
    if (!failure.empty()) {
        result.message = concat({handler.event, " hook failed: ", failure});
        result.decision = {};
        result.context.clear();
        if (handler.fail_closed) result.decision.block = result.message;
    }
    spill(result.context, handler.limit);
}

struct ReviewHooks {
    std::string arguments;
    std::expected<std::string, std::string> operator()(CodexApi& api) const { return api.reviewHooks(arguments); }
};

struct Job {
    Outcome output;
    std::atomic<bool> done = false;
    std::jthread worker;

    Job() = default;
    Job(const Command& handler, std::string input, const std::stop_token token)
        : worker([this, handler, input = std::move(input), token](const std::stop_token cancel) {
              execute(output, handler, input, handler.async ? cancel : token);
              done = true;
          }) {}
};

}  // namespace

struct Hooks::State {
    Registry registry;
    std::list<Job> background;
    std::vector<std::string> pending;
    bool warned = false;

    // Keep sessions that never open a hooks file free of registry and job
    // storage. A review reload replaces only declarations, not live jobs.
    static void discover(std::unique_ptr<State>& state) {
        if (state) {
            state->registry.handlers.clear();
            state->registry.warning.clear();
        }
        const auto home = codexHomeDirectory().string();
        if (home.empty()) return;
        std::error_code error;
        const auto cwd = std::filesystem::current_path(error).string();
        if (error) return;
        auto load = [&](const std::string& path) {
            const io::File file(path, O_RDONLY | O_NONBLOCK);
            if (!file) return;
            if (!state) state = std::make_unique<State>();
            state->registry.read(file, path);
        };
        load(home + "/hooks.json");
        // Project layers run from the Git root down to cwd.
        const View path = cwd == "/" ? View{} : View(cwd);
        auto root = path.size();
        for (auto levels = gitRootDepth().value_or(0); levels > 0 && root > 0; --levels)
            root = path.rfind('/', root - 1);
        for (auto end = root;;) {
            const auto layer = concat({path.substr(0, end), "/.codex"});
            if (layer != home) load(layer + "/hooks.json");
            if (end == path.size()) break;
            end = std::min(path.find('/', end + 1), path.size());
        }
        if (!state || state->registry.handlers.empty()) return;
        state->registry.cwd = cwd;
        state->registry.trust_path = home + "/microcodex-hook-trust";
        state->registry.readTrust();
    }

    [[gnu::noinline]] void accept(const HookTurn& turn, Outcome& outcome) {
        notice(turn, outcome.message);
        if (!outcome.context.empty()) pending.push_back(std::move(outcome.context));
    }

    void launch(const HookTurn& turn, const HookEvent& event, std::list<Job>& jobs);
    [[gnu::noinline]] HookDecision dispatch(const HookTurn& turn, const HookEvent& event);

    [[gnu::noinline]] void collect(const HookTurn& turn) {
        std::erase_if(background, [&](auto& job) {
            if (!job.done) return false;
            accept(turn, job.output);
            return true;
        });
    }
};

[[gnu::noinline]] HookTurn CodexApi::hookTurn(const std::string_view id, const std::stop_token& token) const {
    return {
        .session = session_id_,
        .turn = id,
        .model = config_.model,
        .transcript = conversation_file_ ? std::string_view(conversation_file_->path().native()) : std::string_view{},
        .events = events_,
        .token = token};
}

[[gnu::noinline]] std::expected<std::string, std::string> CodexApi::reviewHooks(const std::string_view arguments) {
    const std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("Cannot review hooks during a turn");
    return hooks_.review(arguments);
}

[[gnu::noinline]] std::string Hooks::checkSubmission(const HookTurn& turn, std::string_view& source,
                                                     const std::string_view message) {
    // Defer SessionStart until the worker has a cancellation token. Never
    // invoke user commands or emit callbacks under the conversation lock.
    HookDecision decision;
    if (!source.empty()) {
        decision = run(turn, {.name = "SessionStart", .text = std::exchange(source, {})});
    }
    if (decision.block.empty()) decision = run(turn, {.name = "UserPromptSubmit", .text = message});
    return std::move(decision.block);
}

[[gnu::noinline]] bool Hooks::continueAfterStop(const HookTurn& turn, const std::string_view message, const bool active,
                                                std::vector<std::string>& items) {
    auto decision = run(turn, {.name = "Stop", .text = message, .stop_active = active});
    if (turn.token.stop_requested() || decision.stop || decision.block.empty()) return false;
    notice(turn, decision.block);
    items.push_back(userMessageItem(decision.block));
    return true;
}

[[gnu::noinline]] UpdateApi Hooks::command(const std::string_view arguments) {
    return UpdateApi{ReviewHooks{.arguments = std::string(arguments)}};
}

Hooks::Hooks() { State::discover(state_); }
bool Hooks::configured() const { return state_ != nullptr; }
Hooks::~Hooks() { reset(); }

void Hooks::reset() {
    if (!state_) return;
    for (auto& job : state_->background) job.worker.request_stop();
    state_->background.clear();
    state_->pending.clear();
}

[[gnu::noinline]] std::expected<std::string, std::string> Hooks::review(View arguments) {
    if (arguments.empty()) {
        State::discover(state_);
        if (!state_ || (state_->registry.handlers.empty() && state_->registry.warning.empty()))
            return "No command hooks found.";
        return state_->registry.list();
    }
    const bool trust = arguments.starts_with("trust ");
    if (state_ && (trust || arguments.starts_with("disable "))) {
        auto& registry = state_->registry;
        const auto id = arguments.substr(trust ? 6 : 8);
        for (auto& handler : registry.handlers) {
            if (id.size() != 12 || !handler.id.starts_with(id)) continue;
            if (!registry.saveTrust(handler, trust ? Approval::Trusted : Approval::Disabled))
                return std::unexpected("Cannot save hook trust");
            return concat({handler.action.event, trust ? " hook trusted" : " hook disabled"});
        }
    }
    return std::unexpected("Use /hooks [trust|disable ID]");
}

[[gnu::noinline]] HookDecision Hooks::run(const HookTurn& turn, const HookEvent& event) {
    if (!state_ || turn.token.stop_requested()) return {};
    return state_->dispatch(turn, event);
}

void Hooks::State::launch(const HookTurn& turn, const HookEvent& event, std::list<Job>& jobs) {
    // Execute one synchronous command on the turn worker. Launch the
    // others first so they still run concurrently. List nodes keep the
    // addresses captured by running workers stable.
    const Handler* first = nullptr;
    for (const auto& handler : registry.handlers) {
        if (!selects(handler, event)) continue;
        notice(turn, handler.status);
        if (handler.action.async && background.size() >= 8) {
            notice(turn, "Async hook limit reached");
            continue;
        }
        if (!handler.action.async && !first) {
            first = &handler;
            jobs.emplace_back();
            continue;
        }
        auto& queue = handler.action.async ? background : jobs;
        queue.emplace_back(handler.action, payload(turn, event, registry.cwd, handler.roots), turn.token);
    }
    if (first)
        execute(jobs.front().output, first->action, payload(turn, event, registry.cwd, first->roots), turn.token);
}

HookDecision Hooks::State::dispatch(const HookTurn& turn, const HookEvent& event) {
    HookDecision decision;
    if (!warned) {
        warned = true;
        notice(turn, registry.warning);
        if (std::ranges::any_of(registry.handlers, [](const auto& h) { return h.approval == Approval::Pending; })) {
            notice(turn, "Untrusted hooks skipped. Review with /hooks.");
        }
    }
    collect(turn);
    std::list<Job> jobs;
    launch(turn, event, jobs);

    // Present results in declaration order. A denial wins over all
    // rewrites, otherwise the last rewrite to finish wins.
    std::chrono::steady_clock::time_point latest;
    for (auto& job : jobs) {
        if (job.worker.joinable()) job.worker.join();
        auto& outcome = job.output;
        accept(turn, outcome);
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

[[gnu::noinline]] void Hooks::appendContext(const HookTurn& turn, std::vector<std::string>& items) {
    state_->collect(turn);
    for (const auto& context : state_->pending) {
        items.push_back(concat({R"({"type":"message","role":"developer","content":[{"type":"input_text","text":)",
                                quote(context), "}]}"}));
    }
    state_->pending.clear();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
