// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "hooks.h"

#include <bearssl_hash.h>
#include <pthread.h>

#include <fcntl.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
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
constexpr auto start = HookKind::SessionStart;
constexpr auto prompt = HookKind::UserPromptSubmit;
constexpr auto pre = HookKind::PreToolUse;
constexpr auto post = HookKind::PostToolUse;
constexpr auto stop = HookKind::Stop;

[[gnu::noinline]] const char* label(HookKind event) {
    static constexpr auto names =
        std::to_array<const char*>({"SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "Stop"});
    return std::span(names)[static_cast<std::size_t>(event)];
}

[[gnu::noinline]] View trim(View text) {
    constexpr View whitespace = " \t\r\n";
    while (!text.empty() && whitespace.contains(text.front())) text.remove_prefix(1);
    while (!text.empty() && whitespace.contains(text.back())) text.remove_suffix(1);
    return text;
}

[[gnu::noinline]] void append(std::string& to, const char* text) { to += text; }
[[gnu::noinline]] void assign(std::string& to, View text) { to.assign(text); }
[[gnu::noinline]] void quote(std::string& to, View text) { json::appendJsonString(to, text); }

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

    [[gnu::noinline]] View member(View data, const char* key) {
        const auto value = json::findJsonMember(data, key);
        require(value.has_value(), "Expected an object");
        return value ? value->value_or(View{}) : View{};
    }

    [[gnu::noinline]] const char* field(std::string& target, View data, const char* key) {
        const auto value = member(data, key);
        if (value.empty() || value == "null") return "";
        auto result = json::string(value);
        if (result && !result->contains('\0'))
            target = std::move(*result);
        else
            error = "Expected a string";
        return target.c_str();
    }

    // Map the two possible control words to +1 and -1. Zero means absent.
    struct Choices {
        const char* positive = "";
        const char* negative = "";
    };
    [[gnu::noinline]] int choice(View data, const char* key, Choices words) {
        std::string storage;
        const char* word = field(storage, data, key);
        if (*word == '\0') return 0;
        if (std::strcmp(word, words.positive) == 0) return 1;
        if (std::strcmp(word, words.negative) == 0) return -1;
        error = key;
        return 0;
    }

    [[gnu::noinline]] bool flag(View data, const char* key, bool fallback = false) {
        const auto value = member(data, key);
        if (value.empty()) return fallback;
        require(value == "true" || value == "false", "Expected a boolean");
        return value == "true";
    }

    [[gnu::noinline]] std::size_t number(View data, const char* key, std::size_t fallback) {
        const auto value = member(data, key);
        if (value.empty()) return fallback;
        const auto parsed = json::unsignedInteger<std::size_t>(value);
        require(parsed.has_value(), "Expected unsigned integer");
        return parsed.value_or(fallback);
    }

    [[gnu::noinline]] std::vector<View> array(View data, const char* key) {
        const auto value = member(data, key);
        if (value.empty()) return {};
        auto elements = json::jsonArrayElements(value);
        require(elements.has_value(), "Expected an array");
        return elements ? std::move(*elements) : std::vector<View>{};
    }
};

// Bind trust to the file, event, position and exact declaration. Use
// the same encoding when constructing the ID across registry reloads.
[[gnu::noinline]] void fingerprint(std::string& id, const std::string& identity) {
    std::array<unsigned char, br_sha256_SIZE> digest{};
    br_sha256_context context{};
    br_sha256_init(&context);
    br_sha256_update(&context, identity.data(), identity.size());
    br_sha256_out(&context, digest.data());
    constexpr View digits = "0123456789abcdef";
    for (const auto byte : digest) {
        id += digits[byte >> 4];
        id += digits[byte & 15];
    }
}

// Only this part of a declaration has to outlive a registry reload.
struct Command {
    HookKind event{};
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

struct Registry {
    std::list<Handler> handlers;
    std::string warning;
    std::string trust_path;
    std::string cwd;

    [[gnu::noinline]] void warn(const std::string& path, const char* reason) {
        quote(warning, path);
        append(warning, ": ");
        append(warning, reason);
        warning += '\n';
    }

    [[gnu::noinline]] void declare(const std::string& path, HookKind event, const std::string& matcher, View data,
                                   std::size_t group_index, std::size_t index) {
        Decoder fields;
        auto& handler = handlers.emplace_back();
        auto& action = handler.action;
        action.event = event;
        fields.field(action.command, data, "command");
        fields.field(handler.status, data, "statusMessage");
        action.timeout_seconds = std::max(fields.number(data, "timeout", 600), std::size_t{1});
        action.limit = fields.number(data, "additionalContextLimit", 2500);
        action.async = fields.flag(data, "async");
        handler.roots = fields.flag(data, "includeWorkspaceRoots");
        action.fail_closed = fields.choice(data, "onFailure", {.positive = "block", .negative = "continue"}) == 1;
        fields.require(fields.choice(data, "type", {.positive = "command"}) == 1, "Expected a command hook");
        fields.require(action.timeout_seconds <= 31'536'000, "Timeout exceeds one year");
        fields.require(!trim(action.command).empty(), "Empty hook command");
        fields.require(!action.async || !action.fail_closed, "Async hooks cannot block on failure");
        if (fields.error) {
            handlers.pop_back();
            warn(path, fields.error);
            return;
        }
        handler.path = path;
        handler.matcher = matcher;
        std::string identity;
        quote(identity, path);
        append(identity, label(event));
        identity += std::to_string(group_index);
        identity += ':';
        identity += std::to_string(index);
        quote(identity, matcher);
        identity += data;
        fingerprint(handler.id, identity);
    }

    void loadGroup(Decoder& fields, const std::string& path, HookKind event, View group, std::size_t group_index) {
        std::string matcher;
        if (event != prompt && event != stop) fields.field(matcher, group, "matcher");
        bool valid = true;
        static_cast<void>(matches(matcher, "", &valid));
        fields.require(valid, "Invalid matcher");
        if (fields.error) return;
        std::size_t index = 0;
        for (const auto data : fields.array(group, "hooks")) declare(path, event, matcher, data, group_index, index++);
    }

    [[gnu::noinline]] void read(const io::File& file, const std::string& path) {
        constexpr auto max_bytes = std::size_t{1024} * 1024;
        const auto contents = file.readAt(0, std::min<std::size_t>(max_bytes + 1, file.size().value_or(0)));
        if (!contents || contents->size() > max_bytes || !object(trim(*contents))) {
            warn(path, "Invalid hooks.json or over 1 MiB");
            return;
        }
        Decoder fields;
        const auto hooks = fields.member(*contents, "hooks");
        if (hooks.empty()) return;
        for (const auto event : {start, prompt, pre, post, stop}) {
            std::size_t group_index = 0;
            for (const auto group : fields.array(hooks, label(event))) {
                loadGroup(fields, path, event, group, group_index++);
                if (fields.error) break;
            }
            if (fields.error) {
                warn(path, fields.error);
                return;
            }
        }
    }

    [[gnu::noinline]] void readTrust() {
        io::LineReader trust(trust_path);
        std::string line;
        while (trust.getline(line)) {
            if (line.size() != 65 || (line.front() != '+' && line.front() != '-')) continue;
            for (auto& handler : handlers) {
                if (std::memcmp(&line[1], handler.id.data(), 64) == 0) {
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
            append(result, label(handler.action.event));
            result += ' ';
            json::appendJsonString(result, handler.matcher);
            append(result, " [");
            result += status;
            append(result, "] ");
            json::appendJsonString(result, handler.path);
            result += '\n';
            json::appendJsonString(result, handler.action.command);
            append(result, handler.approval == Approval::Trusted ? "\n/hooks disable " : "\n/hooks trust ");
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
    const View name = event.tool->name;
    if (matches(handler.matcher, name)) return true;
    const auto canonical = toolName(name);
    if (canonical != name && matches(handler.matcher, canonical)) return true;
    if ((name == "edit" || name == "write") && matches(handler.matcher, "apply_patch")) return true;
    if (name == "bash" || name.empty() || name.front() < 'a' || name.front() > 'z') return false;
    std::string alias(name);
    alias.front() -= 'a' - 'A';
    return matches(handler.matcher, alias);
}

[[gnu::noinline]] void property(std::string& text, const char* key, View value) {
    if (text.size() > 1) text += ',';
    json::appendJsonString(text, key);
    text += ':';
    json::appendJsonString(text, value);
}

void toolResponse(std::string& text, const HookEvent& event) {
    if (View(event.tool->name) == "bash" && object(event.output)) {
        const auto out = json::requiredJsonString(event.output, "stdout");
        const auto err = json::requiredJsonString(event.output, "stderr");
        if (out && err) {
            property(text, "tool_response", concat({*out, *err}));
            return;
        }
    }
    property(text, "tool_response", event.output);
}

std::string payload(const HookTurn& turn, const HookEvent& event, View cwd, bool roots) {
    std::string text;
    text += '{';
    property(text, "hook_event_name", label(event.name));
    property(text, "session_id", turn.session);
    if (turn.transcript.empty())
        append(text, R"(,"transcript_path":null)");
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
        append(text, R"(,"tool_input":)");
        text += object(args) ? args : "null";
        if (event.name == post) toolResponse(text, event);
    }
    if (event.name == stop) {
        append(text, R"(,"stop_hook_active":)");
        append(text, event.stop_active ? "true" : "false");
        if (event.text.empty())
            append(text, R"(,"last_assistant_message":null)");
        else
            property(text, "last_assistant_message", event.text);
    }
    if (roots && (event.tool || event.name == stop)) {
        append(text, R"(,"workspace_roots":[)");
        json::appendJsonString(text, cwd);
        text += ']';
    }
    text += '}';
    return text;
}

void spill(std::string& text, std::size_t limit) {
    if (limit == 0 || (text.size() + 3) / 4 <= limit) return;
    const char* dir = std::getenv("TMPDIR");
    auto path = concat({dir && *dir != '\0' ? dir : "/tmp", "/microcodex-hook.XXXXXX"});
    const int fd = mkstemp(path.data());
    const bool saved = fd != -1 && io::writeAll(fd, text);
    if (fd != -1) close(fd);
    if (!saved && fd != -1) unlink(path.c_str());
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
        if (permission == 1 && updated.empty() && !trim(explanation).empty())
            assign(effect.block, trim(explanation));
        else if (permission == -1 && object(updated))
            assign(effect.updated_input, updated);
        else
            require(permission == 0 && explanation.empty() && updated.empty(), "Invalid PreToolUse decision");
    }

    static void stopExecution(HookDecision& effect, HookKind event, std::string& reason, std::string& stop_reason) {
        effect.stop = true;
        if (event == post && !trim(reason).empty())
            effect.block = std::move(reason);
        else if (!stop_reason.empty())
            effect.block = std::move(stop_reason);
        else {
            append(effect.block, label(event));
            append(effect.block, " hook stopped execution");
        }
    }

    void parseOutput(Outcome& result, HookKind event, View data) {
        if (data.empty()) return;
        if (data.front() != '{' && data.front() != '[') {
            require(event != stop, "Invalid hook JSON");
            if (event == start || event == prompt) assign(result.context, data);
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
            require(event != start && !trim(reason).empty(), "Expected block + reason");
            assign(effect.block, trim(reason));
        } else if (event == post || event == pre)
            require(reason.empty(), "Expected block + reason");
    }
};

[[gnu::noinline]] void execute(Outcome& result, const Command& handler, View input, const std::stop_token token) {
    auto command = runHookCommand(handler.command, input, handler.timeout_seconds, token);
    result.finished = std::chrono::steady_clock::now();
    if (command && command->error_code == 2 && handler.event != start && !trim(command->errors).empty()) {
        assign(result.decision.block, trim(command->errors));
        return;
    }
    Output fields;
    if (command && command->error_code == 0) {
        fields.parseOutput(result, handler.event, trim(command->output));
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
    result.message.clear();
    append(result.message, label(handler.event));
    append(result.message, " hook failed: ");
    result.message += failure;
    result.decision.updated_input.clear();
    result.decision.block.clear();
    result.decision.stop = false;
    result.context.clear();
    if (handler.fail_closed) result.decision.block = result.message;
}

struct ReviewHooks {
    std::string arguments;
    std::expected<std::string, std::string> operator()(CodexApi& api) const { return api.reviewHooks(arguments); }
};

// No job borrows the session or registry once launched. The thread has a
// stable list node until joined, even across a configuration reload.
struct Job {
    Command action;
    std::string input;
    std::stop_token token;
    Outcome output;
    std::atomic<bool> done = false;
    pthread_t thread{};
    bool running = false;

    Job(Command command, std::string data, const std::stop_token cancel)
        : action(std::move(command)), input(std::move(data)), token(cancel) {}
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;
    Job(Job&&) = delete;
    Job& operator=(Job&&) = delete;
    ~Job() { join(); }

    void join() {
        if (running) pthread_join(thread, nullptr);
        running = false;
    }

    static void* work(void* context) {
        auto& self = *static_cast<Job*>(context);
        execute(self.output, self.action, self.input, self.token);
        self.done = true;
        return nullptr;
    }

    void launch() {
        running = pthread_create(&thread, nullptr, work, this) == 0;
        if (!running) {
            output.message = "Cannot launch hook";
            if (action.fail_closed) output.decision.block = output.message;
            done = true;
        }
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
        if (state) {
            state->registry.handlers.clear();
            state->registry.warning.clear();
        }
        const auto home = codexHomeDirectory().string();
        if (home.empty()) return;
        const auto home_file = concat({home, "/hooks.json"});
        const auto depth = gitRootDepth().value_or(0);
        // The common case needs only existence checks. Avoid opening files
        // or materializing an absolute working directory until a layer exists.
        if (!state && !hasFiles(home_file, depth)) return;
        loadLayers(state, home, depth, home_file);
    }

    static bool hasFiles(const std::string& home_file, std::size_t depth) {
        if (::access(home_file.c_str(), F_OK) == 0) return true;
        std::string path = ".codex/hooks.json";
        for (;;) {
            if (::access(path.c_str(), F_OK) == 0) return true;
            if (depth == 0) return false;
            --depth;
            path.insert(0, "../");
        }
    }

    [[gnu::cold]] static void loadLayers(std::unique_ptr<State>& state, View home, std::size_t depth,
                                         const std::string& home_file) {
        std::error_code error;
        const auto cwd = std::filesystem::current_path(error).string();
        if (error) return;
        auto load = [&](const std::string& path) {
            const io::File file(path, O_RDONLY | O_NONBLOCK);
            if (!file) return;
            if (!state) state = std::make_unique<State>();
            state->registry.read(file, path);
        };
        load(home_file);
        // Project layers run from the Git root down to cwd.
        const View path = View(cwd) == "/" ? View{} : View(cwd);
        auto root = path.size();
        for (auto levels = depth; levels > 0 && root > 0; --levels) root = path.rfind('/', root - 1);
        for (auto end = root;;) {
            const auto layer = concat({path.substr(0, end), "/.codex"});
            if (View(layer) != home) load(concat({layer, "/hooks.json"}));
            if (end == path.size()) break;
            end = std::min(path.find('/', end + 1), path.size());
        }
        if (!state) return;
        if (state->registry.handlers.empty()) {
            if (state->registry.warning.empty() && state->background.empty() && state->pending.empty()) state.reset();
            return;
        }
        state->registry.cwd = cwd;
        state->registry.trust_path = concat({home, "/microcodex-hook-trust"});
        state->registry.readTrust();
    }

    [[gnu::noinline]] void accept(const HookTurn& turn, Outcome& outcome) {
        notice(turn, outcome.message);
        if (!outcome.context.empty()) HookTurn::addItem(pending, std::move(outcome.context));
    }

    void launch(const HookTurn& turn, const HookEvent& event, std::list<Job>& jobs);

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
    std::string reason;
    if (!source.empty()) reason = run(turn, {.name = start, .text = std::exchange(source, {})});
    if (reason.empty()) reason = run(turn, {.name = prompt, .text = message});
    if (turn.token.stop_requested()) reason = "Codex turn was interrupted";
    if (!reason.empty() && turn.events)
        turn.events->emit(
            {.type = turn.token.stop_requested() ? CodexEventType::TurnInterrupted : CodexEventType::Error,
             .turn_id = std::string(turn.turn),
             .text = reason,
             .succeeded = false});
    return reason;
}

[[gnu::noinline]] bool Hooks::continueAfterStop(const HookTurn& turn, const std::string_view message, const bool active,
                                                std::vector<std::string>& items) {
    auto reason = run(turn, {.name = stop, .text = message, .stop_active = active});
    if (turn.token.stop_requested() || reason.empty()) return false;
    notice(turn, reason);
    HookTurn::addItem(items, userMessageItem(reason));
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
    if (!state_->background.empty()) {
        HookTurn::cancel(state_->cancel);
        state_->background.clear();
        state_->cancel = std::stop_source{};
    }
    state_->pending.clear();
}

[[gnu::noinline]] std::expected<std::string, std::string> Hooks::review(View arguments) {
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
        if (!selects(handler, event)) continue;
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
    if (!jobs.empty()) Job::work(&jobs.front());
}

[[gnu::noinline]] std::string Hooks::run(const HookTurn& turn, const HookEvent& event, std::string* input) {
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

[[gnu::noinline]] void Hooks::appendContext(const HookTurn& turn, std::vector<std::string>& items) {
    state_->collect(turn);
    for (const auto& context : state_->pending) {
        std::string text;
        append(text, R"({"type":"message","role":"developer","content":[{"type":"input_text","text":)");
        quote(text, context);
        append(text, "}]}");
        HookTurn::addItem(items, std::move(text));
    }
    state_->pending.clear();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
