// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

class Session;

constexpr bool isCommandNameCharacter(const char character) {
    return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-';
}

// One choice in a picker. Choosing it runs `command` exactly as if the user
// had typed it, so a picker needs no callbacks and validation stays in the
// command.
struct PickerOption {
    std::string label;
    std::string description;
    std::string command;
};

struct OpenPicker {
    std::string title;
    std::vector<PickerOption> options;
    std::size_t selected = 0;
};

// What a command answers: a text to show as a notice, or nothing when it is
// empty, or an error.
using CommandResult = std::expected<std::string, std::string>;

// A command does its work by calling the session, which is the same for the
// terminal UI and for `serve`. The texts must outlive the registry.
struct SlashCommand {
    // Lowercase letters, digits and '-', typed after the '/'.
    std::string_view name;
    std::string_view description;
    // Shown after the name in the menu, such as "[level]". A command with no
    // hint takes no arguments.
    std::string_view hint;
    // `arguments` is the text after the name, without surrounding whitespace.
    CommandResult (*run)(std::string_view arguments, Session& session);
    // Whether it can also run while the session is busy. It must not use
    // Session::agent() then.
    bool during_turn = false;
};

class SlashCommandRegistry {
public:
    // Rejects an invalid or duplicate name. Commands are listed in the order
    // they are added.
    std::expected<void, std::string> add(const SlashCommand& command);

    // Runs `input` when it names a registered command, after checking that
    // the command may run now and accepts arguments. Returns nothing when
    // `input` is not a command, so the caller can send it as a message.
    [[nodiscard]] std::optional<CommandResult> dispatch(std::string_view input, Session& session) const;

    // The commands matching a composer input such as "/ef". Empty unless the
    // input is a '/' followed by the start of a command name.
    [[nodiscard]] std::vector<const SlashCommand*> completions(std::string_view input) const;

private:
    std::vector<SlashCommand> commands_;
};

// The commands every interactive session starts with.
std::expected<SlashCommandRegistry, std::string> makeBuiltinSlashCommands();

}  // namespace microcodex
