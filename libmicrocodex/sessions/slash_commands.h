// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "libmicrocodex/command_execution/user_shell.h"
#include "libmicrocodex/turns/codex_api.h"

namespace microcodex {

constexpr bool isCommandNameCharacter(const char character) {
    return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-';
}

// Slash commands never change the UI or the agent themselves. A command
// returns effects, plain descriptions of what should happen, and Session is
// the only place that carries them out, for the terminal UI and for `serve`.
// New commands combine the effects below; only a new kind of effect needs
// changes there.

struct ShowNotice {
    std::string text;
};

struct ShowError {
    std::string text;
};

// Replace the editable input and leave the cursor at the end without submitting it.
struct SetComposerText {
    std::string text;
};

struct ResetConversation {};

// Request a summary on the worker, without starting a user turn.
struct CompactConversation {};

// Go back to just before turn `turn` and put its user message in the
// composer. With `fork`, that happens in a new conversation and this one
// stays as it is. Without a turn the UI opens a picker of recent user
// messages. Without `restore_files` the UI asks whether the files go back
// too, when the turn has a workspace snapshot.
struct RewindConversation {
    std::optional<std::uint64_t> turn;
    std::optional<bool> restore_files;
    bool fork = false;
};

// Continue the saved conversation `id`. Without one the UI opens a picker of
// this directory's conversations.
struct ResumeConversation {
    std::string id;
};

// Put the last answer on the user's clipboard.
struct CopyAnswer {};

// Stop the background command that has this process ID.
struct StopBackgroundCommand {
    pid_t pid;
};

struct Quit {};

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

// Changes agent settings on the UI thread. The registry only runs commands
// that are unavailable during a turn when no turn is running, so `apply` is
// never called concurrently with the worker. Success text is shown as a
// notice and failure text as an error.
struct UpdateApi {
    std::function<std::expected<std::string, std::string>(CodexApi&)> apply;
};

using CommandEffect =
    std::variant<ShowNotice, ShowError, ResetConversation, CompactConversation, RewindConversation, ResumeConversation,
                 StopBackgroundCommand, Quit, OpenPicker, UpdateApi, SetComposerText, CopyAnswer>;

// The facts a command may read. The agent state belongs to the worker
// thread during a turn, so `agent` is empty while one is running.
struct CommandSnapshot {
    bool turn_running = false;
    std::optional<CodexApiStatus> agent;
    std::vector<BackgroundCommand> background;
};

class SlashCommand {
public:
    SlashCommand() = default;
    virtual ~SlashCommand() = default;
    SlashCommand(const SlashCommand&) = delete;
    SlashCommand& operator=(const SlashCommand&) = delete;
    SlashCommand(SlashCommand&&) = delete;
    SlashCommand& operator=(SlashCommand&&) = delete;

    // Lowercase letters, digits and '-', typed after the '/'.
    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual std::string_view description() const = 0;
    // Shown after the name in the menu, such as "[level]". A command with no
    // hint takes no arguments.
    [[nodiscard]] virtual std::string_view argumentHint() const { return {}; }
    [[nodiscard]] virtual bool availableDuringTurn() const { return false; }
    // `arguments` is the text after the name, without surrounding whitespace.
    [[nodiscard]] virtual std::vector<CommandEffect> run(std::string_view arguments,
                                                         const CommandSnapshot& snapshot) const = 0;
};

class SlashCommandRegistry {
public:
    // Rejects an invalid or duplicate name. Commands are listed in the order
    // they are added.
    std::expected<void, std::string> add(std::shared_ptr<const SlashCommand> command);

    // Runs `input` when it names a registered command, after checking that
    // the command may run now and accepts arguments. Returns nothing when
    // `input` is not a command, so the caller can send it as a message.
    [[nodiscard]] std::optional<std::vector<CommandEffect>> dispatch(std::string_view input,
                                                                     const CommandSnapshot& snapshot) const;

    // The commands matching a composer input such as "/ef". Empty unless the
    // input is a '/' followed by the start of a command name.
    [[nodiscard]] std::vector<const SlashCommand*> completions(std::string_view input) const;

private:
    std::vector<std::shared_ptr<const SlashCommand>> commands_;
};

// The commands every interactive session starts with.
std::expected<SlashCommandRegistry, std::string> makeBuiltinSlashCommands();

}  // namespace microcodex
