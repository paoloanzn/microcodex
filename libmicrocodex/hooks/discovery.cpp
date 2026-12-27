// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/hooks/discovery.h"

#include <bearssl_hash.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "libmicrocodex/codex_home.h"
#include "libmicrocodex/conversations/workspace_snapshot.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::hooks {

namespace {

using View = std::string_view;
constexpr auto start = HookKind::SessionStart;
constexpr auto prompt = HookKind::UserPromptSubmit;
constexpr auto pre = HookKind::PreToolUse;
constexpr auto post = HookKind::PostToolUse;
constexpr auto stop = HookKind::Stop;

// Bind trust to the file, event, position and exact declaration. Use
// the same encoding when constructing the ID across registry reloads.
std::string fingerprint(const std::string_view identity) {
    std::array<unsigned char, br_sha256_SIZE> digest{};
    br_sha256_context context{};
    br_sha256_init(&context);
    br_sha256_update(&context, identity.data(), identity.size());
    br_sha256_out(&context, digest.data());
    std::string id;
    for (const unsigned char byte : digest) {
        id += hex_digits[byte >> 4U];
        id += hex_digits[byte & 15U];
    }
    return id;
}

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

    void atom(Offsets& offsets, unsigned depth) {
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

    Offsets expression(const Offsets& initial, unsigned depth) {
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

bool matches(View pattern, View name, bool* valid = nullptr) {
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

bool hasFiles(const std::string& home_file, std::size_t depth) {
    if (::access(home_file.c_str(), F_OK) == 0) return true;
    std::string path = ".codex/hooks.json";
    for (;;) {
        if (::access(path.c_str(), F_OK) == 0) return true;
        if (depth == 0) return false;
        --depth;
        path.insert(0, "../");
    }
}

}  // namespace

const char* label(const HookKind event) {
    static constexpr std::array names{"SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "Stop"};
    return std::span(names)[static_cast<std::size_t>(event)];
}

View trimmed(const View text) { return trim(text, " \t\r\n"); }

bool object(View text) {
    std::size_t position = 0;
    return text.starts_with('{') && json::skipJsonValue(text, position) && position == text.size();
}

void Decoder::require(bool valid, const char* message) {
    if (!valid && !error) error = message;
}

View Decoder::member(View data, const char* key) {
    const auto value = json::findJsonMember(data, key);
    require(value.has_value(), "Expected an object");
    return value ? value->value_or(View{}) : View{};
}

const char* Decoder::field(std::string& target, View data, const char* key) {
    const auto value = member(data, key);
    if (value.empty() || value == "null") return "";
    auto result = json::string(value);
    if (result && !result->contains('\0'))
        target = std::move(*result);
    else
        error = "Expected a string";
    return target.c_str();
}

int Decoder::choice(View data, const char* key, Choices words) {
    std::string storage;
    const char* word = field(storage, data, key);
    if (*word == '\0') return 0;
    if (std::strcmp(word, words.positive) == 0) return 1;
    if (std::strcmp(word, words.negative) == 0) return -1;
    error = key;
    return 0;
}

bool Decoder::flag(View data, const char* key, bool fallback) {
    const auto value = member(data, key);
    if (value.empty()) return fallback;
    require(value == "true" || value == "false", "Expected a boolean");
    return value == "true";
}

std::size_t Decoder::number(View data, const char* key, std::size_t fallback) {
    const auto value = member(data, key);
    if (value.empty()) return fallback;
    const auto parsed = json::unsignedInteger<std::size_t>(value);
    require(parsed.has_value(), "Expected unsigned integer");
    return parsed.value_or(fallback);
}

std::vector<View> Decoder::array(View data, const char* key) {
    const auto value = member(data, key);
    if (value.empty()) return {};
    auto elements = json::jsonArrayElements(value);
    require(elements.has_value(), "Expected an array");
    return elements ? std::move(*elements) : std::vector<View>{};
}

void Registry::warn(const std::string& path, const char* reason) {
    json::append(warning, "$: $\n", path, json::Raw{reason});
}

void Registry::declare(const std::string& path, HookKind event, const std::string& matcher, View data,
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
    fields.require(!trimmed(action.command).empty(), "Empty hook command");
    fields.require(!action.async || !action.fail_closed, "Async hooks cannot block on failure");
    if (fields.error) {
        handlers.pop_back();
        warn(path, fields.error);
        return;
    }
    handler.path = path;
    handler.matcher = matcher;
    std::string identity;
    json::append(identity, "$$$:$$$", path, json::Raw{label(event)}, group_index, index, matcher, json::Raw{data});
    handler.id = fingerprint(identity);
}

void Registry::loadGroup(Decoder& fields, const std::string& path, HookKind event, View group,
                         std::size_t group_index) {
    std::string matcher;
    if (event != prompt && event != stop) fields.field(matcher, group, "matcher");
    bool valid = true;
    static_cast<void>(matches(matcher, "", &valid));
    fields.require(valid, "Invalid matcher");
    if (fields.error) return;
    std::size_t index = 0;
    for (const auto data : fields.array(group, "hooks")) declare(path, event, matcher, data, group_index, index++);
}

void Registry::read(const io::File& file, const std::string& path) {
    constexpr auto max_bytes = std::size_t{1024} * 1024;
    const auto contents = file.readAt(0, std::min<std::size_t>(max_bytes + 1, file.size().value_or(0)));
    if (!contents || contents->size() > max_bytes || !object(trimmed(*contents))) {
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

void Registry::readTrust() {
    io::LineReader trust(trust_path);
    std::string line;
    while (trust.getline(line)) {
        if (line.size() != 65 || (line.front() != '+' && line.front() != '-')) continue;
        for (auto& handler : handlers) {
            if (line.ends_with(handler.id)) handler.approval = static_cast<Approval>(line.front());
        }
    }
}

bool Registry::saveTrust(Handler& handler, Approval approval) const {
    const io::File file(trust_path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
    const char prefix = static_cast<char>(approval);
    if (!file || !io::writeAll(file.get(), concat({View(&prefix, 1), handler.id, "\n"}))) return false;
    handler.approval = approval;
    return true;
}

std::string Registry::list() const {
    std::string result = warning;
    for (const auto& handler : handlers) {
        const bool trusted = handler.approval == Approval::Trusted;
        View status = handler.approval == Approval::Disabled ? "disabled" : "review";
        if (trusted) status = "trusted";
        json::append(result, "$ $ [$] $\n$\n/hooks $ $\n", json::Raw{label(handler.action.event)}, handler.matcher,
                     json::Raw{status}, handler.path, handler.action.command, json::Raw{trusted ? "disable" : "trust"},
                     json::Raw{View(handler.id).substr(0, 12)});
    }
    return result;
}

std::optional<Registry> discover() {
    const auto home = codexHomeDirectory().string();
    if (home.empty()) return std::nullopt;
    const auto home_file = concat({home, "/hooks.json"});
    const auto depth = gitRootDepth().value_or(0);
    // The common case needs only existence checks. Avoid opening files
    // or materializing an absolute working directory until a layer exists.
    if (!hasFiles(home_file, depth)) return std::nullopt;
    std::error_code error;
    const auto cwd = std::filesystem::current_path(error).string();
    if (error) return std::nullopt;

    std::optional<Registry> registry;
    auto load = [&](const std::string& path) {
        const io::File file(path, O_RDONLY | O_NONBLOCK);
        if (!file) return;
        if (!registry) registry.emplace();
        registry->read(file, path);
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
    if (!registry || registry->handlers.empty()) return registry;
    registry->cwd = cwd;
    registry->trust_path = concat({home, "/microcodex-hook-trust"});
    registry->readTrust();
    return registry;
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

// What the event's tool returned. A command's two streams are joined, as in
// Codex.
}  // namespace microcodex::hooks

MICROCODEX_SIZE_END
