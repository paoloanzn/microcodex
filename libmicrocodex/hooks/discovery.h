// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/files_and_output.h"

namespace microcodex {

enum class HookKind : std::uint8_t { SessionStart, UserPromptSubmit, PreToolUse, PostToolUse, Stop };

struct HookEvent {
    HookKind name;
    // The session source, submitted prompt or final assistant message.
    std::string_view text;
    const CodexToolCall* tool = nullptr;
    std::string_view output;
    bool stop_active = false;
};

}  // namespace microcodex

// Finds the command hooks that the user and the project declare in hooks.json
// files, and remembers which of them the user trusts. Hooks runs them.
namespace microcodex::hooks {

const char* label(HookKind event);
// The text without the whitespace JSON allows around it.
std::string_view trimmed(std::string_view text);
// Whether `text` is one JSON object.
bool object(std::string_view text);

// Keep the first field error and discard the whole declaration or result
// at its boundary. Absent optional fields still take their defaults.
struct Decoder {
    const char* error = nullptr;
    void require(bool valid, const char* message);

    std::string_view member(std::string_view data, const char* key);

    const char* field(std::string& target, std::string_view data, const char* key);

    // Map the two possible control words to +1 and -1. Zero means absent.
    struct Choices {
        const char* positive = "";
        const char* negative = "";
    };
    int choice(std::string_view data, const char* key, Choices words);

    bool flag(std::string_view data, const char* key, bool fallback = false);

    std::size_t number(std::string_view data, const char* key, std::size_t fallback);

    std::vector<std::string_view> array(std::string_view data, const char* key);
};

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

struct Registry {
    std::list<Handler> handlers;
    std::string warning;
    std::string trust_path;
    std::string cwd;

    void warn(const std::string& path, const char* reason);

    void declare(const std::string& path, HookKind event, const std::string& matcher, std::string_view data,
                 std::size_t group_index, std::size_t index);

    void loadGroup(Decoder& fields, const std::string& path, HookKind event, std::string_view group,
                   std::size_t group_index);

    void read(const io::File& file, const std::string& path);

    void readTrust();

    bool saveTrust(Handler& handler, Approval approval) const;

    [[nodiscard]] std::string list() const;
};

// Reads the hooks.json of CODEX_HOME and those of the project, and the trust
// log. Nothing when there is no such file.
std::optional<Registry> discover();

// The name hooks know a tool by.
std::string_view toolName(std::string_view name);
// Whether a trusted hook applies to an event.
bool selects(const Handler& handler, const HookEvent& event);

}  // namespace microcodex::hooks
