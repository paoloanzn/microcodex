// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/command_execution/user_shell.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/sessions/interactive.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/registration.h"
#include "libmicrocodex/turns/codex_api.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

// The result of a command that shows what it did itself.
CommandResult done(std::expected<void, std::string> result) {
    TRY_VOID(result);
    return {};
}

// 258400 -> "258,400".
std::string groupDigits(const std::size_t value) {
    const std::string digits = std::to_string(value);
    std::string grouped;
    for (std::size_t index = 0; index < digits.size(); ++index) {
        if (index != 0 && (digits.size() - index) % 3 == 0) grouped += ',';
        grouped += digits[index];
    }
    return grouped;
}

CommandResult effortCommand(const std::string_view arguments, Session& session) {
    if (arguments.empty()) {
        const std::string current = session.agent().reasoningEffort();
        OpenPicker picker{.title = "Reasoning effort"};
        for (const std::string_view level : reasoningEffortValues()) {
            if (level == current) picker.selected = picker.options.size();
            picker.options.push_back({
                .label = std::string(level),
                .description = level == current ? "current" : "",
                .command = "/effort " + std::string(level),
            });
        }
        session.openPicker(std::move(picker));
        return {};
    }
    TRY_VOID(validateReasoningEffort(arguments, "/effort"));
    TRY_VOID(session.agent().setReasoningEffort(std::string(arguments)));
    return concat({"Reasoning effort set to ", arguments});
}

CommandResult fastCommand(const std::string_view arguments, Session& session) {
    const bool on = arguments.empty() ? !session.agent().fastMode() : arguments == "on";
    if (!arguments.empty() && !on && arguments != "off") return std::unexpected("Usage: /fast [on|off]");
    TRY_VOID(session.agent().setFastMode(on));
    return on ? "Fast mode on" : "Fast mode off";
}

// The notice after a change of the context limits, followed by what the next
// request does about a context that no longer fits them.
std::string limitsNotice(std::string text, const CodexApiStatus& agent) {
    if (agent.compaction_pending) {
        text += concat({"\nThe context (", groupDigits(agent.context_tokens),
                        " tokens) is over this model's compaction limit, so it is compacted before the next request"});
    }
    return text;
}

std::string compactionText(const CodexApiStatus& agent) {
    return agent.compact_at_tokens == 0 ? ", automatic compaction off"
                                        : ", compacts at " + groupDigits(agent.compact_at_tokens);
}

CommandResult contextCommand(const std::string_view arguments, Session& session) {
    TRY(agent, session.agent().status());
    const std::size_t maximum = agent.maximum_context_window_tokens;
    if (maximum == 0) return std::unexpected("/context: the models catalog has no context window for " + agent.model);
    if (arguments.empty()) {
        OpenPicker picker{.title = concat({"Context window: ", groupDigits(agent.context_window_tokens), " tokens"})};
        // The default, a size in between, and the maximum, without repeats.
        std::size_t previous = 0;
        for (const std::size_t tokens :
             {agent.default_context_window_tokens, std::min(std::size_t{500'000}, maximum), maximum}) {
            if (tokens <= previous) continue;
            previous = tokens;
            const bool standard = tokens == agent.default_context_window_tokens;
            std::string note;
            if (tokens == maximum) note = "maximum";
            if (standard) note = "default";
            if (tokens == agent.context_window_tokens) picker.selected = picker.options.size();
            picker.options.push_back({
                .label = groupDigits(tokens),
                .description = std::move(note),
                .command = "/context " + (standard ? "default" : std::to_string(tokens)),
            });
        }
        session.openPicker(std::move(picker));
        return {};
    }
    const auto tokens =
        arguments == "default" ? std::optional<std::size_t>(0) : json::unsignedInteger<std::size_t>(arguments);
    if (!tokens) return std::unexpected("Usage: /context [tokens|default]");
    TRY_VOID(session.agent().setContextWindow(*tokens));
    TRY(status, session.agent().status());
    return limitsNotice(concat({"Context window set to ", groupDigits(status.context_window_tokens), " tokens",
                                compactionText(status)}),
                        status);
}

CommandResult modelCommand(const std::string_view arguments, Session& session) {
    TRY(agent, session.agent().status());
    if (agent.models.empty()) {
        return std::unexpected(
            "/model: the model list is not available, because the models catalog "
            "could not be read at startup");
    }
    if (arguments.empty()) {
        OpenPicker picker{.title = "Model"};
        for (const std::string& model : agent.models) {
            if (model == agent.model) picker.selected = picker.options.size();
            picker.options.push_back({
                .label = model,
                .description = model == agent.model ? "current" : "",
                .command = "/model " + model,
            });
        }
        session.openPicker(std::move(picker));
        return {};
    }
    if (std::ranges::find(agent.models, arguments) == agent.models.end()) {
        std::string list;
        for (const std::string& model : agent.models) {
            if (!list.empty()) list += ", ";
            list += model;
        }
        return std::unexpected(concat({"/model: unsupported model '", arguments, "' (expected one of: ", list, ")"}));
    }
    TRY_VOID(session.agent().setModel(std::string(arguments)));
    TRY(status, session.agent().status());
    return limitsNotice(concat({"Model set to ", arguments}), status);
}

// /rewind and /fork: [turn] [files|chat], where `files` also restores the
// files and `chat` leaves them as they are.
CommandResult rewindOrFork(const std::string_view arguments, Session& session, const bool fork) {
    if (arguments.empty()) return done(session.rewind({}, {}, fork));
    std::string_view turn_text = arguments;
    std::optional<bool> restore_files;
    for (const bool files : {true, false}) {
        const std::string_view mode = files ? " files" : " chat";
        if (!turn_text.ends_with(mode)) continue;
        turn_text.remove_suffix(mode.size());
        restore_files = files;
        break;
    }
    auto turn = json::unsignedInteger<std::uint64_t>(turn_text);
    if (!turn || *turn == 0) {
        return std::unexpected(fork ? "Usage: /fork [turn] [files|chat]" : "Usage: /rewind [turn] [files|chat]");
    }
    return done(session.rewind(turn, restore_files, fork));
}

CommandResult rewindCommand(const std::string_view arguments, Session& session) {
    return rewindOrFork(arguments, session, false);
}

CommandResult forkCommand(const std::string_view arguments, Session& session) {
    return rewindOrFork(arguments, session, true);
}

CommandResult resumeCommand(const std::string_view arguments, Session& session) {
    return done(session.resume(arguments));
}

CommandResult psCommand(const std::string_view arguments, Session& session) {
    constexpr std::string_view stop = "stop ";
    if (arguments.empty()) {
        const std::vector<BackgroundCommand> running = session.agent().backgroundCommands();
        if (running.empty()) return "No background command is running";
        OpenPicker picker{.title = "Stop a background command"};
        for (const BackgroundCommand& command : running) {
            const std::string pid = std::to_string(command.pid);
            picker.options.push_back({
                .label = pid,
                .description = (command.stopped ? "stopping  " : "") + command.text.substr(0, command.text.find('\n')),
                .command = "/ps stop " + pid,
            });
        }
        session.openPicker(std::move(picker));
        return {};
    }
    const auto pid = arguments.starts_with(stop) ? json::unsignedInteger<std::uint32_t>(arguments.substr(stop.size()))
                                                 : std::nullopt;
    if (!pid) return std::unexpected("Usage: /ps [stop pid]");
    if (!session.agent().stopBackgroundCommand(static_cast<pid_t>(*pid))) {
        return std::unexpected(concat({"No background command ", std::to_string(*pid), " is running"}));
    }
    return {};
}

CommandResult statusCommand(std::string_view /*arguments*/, Session& session) {
    TRY(agent, session.agent().status());
    std::string text = concat(
        {"Model: ", agent.model, "\nReasoning effort: ", agent.reasoning_effort,
         "\nFast mode: ", agent.fast_mode ? "on" : "off", "\nSaved turns: ", std::to_string(agent.saved_turns),
         "\nContext: ", groupDigits(agent.context_tokens), " of ", groupDigits(agent.context_limit_tokens), " tokens"});
    if (agent.context_limit_tokens != 0) {
        const double percent =
            100.0 * static_cast<double>(agent.context_tokens) / static_cast<double>(agent.context_limit_tokens);
        const auto tenths = static_cast<std::uint64_t>(std::llround(percent * 10.0));
        text += concat({" (", std::to_string(tenths / 10), ".", std::to_string(tenths % 10), "%)"});
    }
    return text + compactionText(agent);
}

CommandResult hooksCommand(const std::string_view arguments, Session& session) {
    return session.agent().reviewHooks(arguments);
}

CommandResult compactCommand(std::string_view /*arguments*/, Session& session) {
    session.compact();
    return {};
}

CommandResult newCommand(std::string_view /*arguments*/, Session& session) { return done(session.newConversation()); }

CommandResult copyCommand(std::string_view /*arguments*/, Session& session) { return done(session.copyAnswer()); }

CommandResult quitCommand(std::string_view /*arguments*/, Session& session) {
    session.quit();
    return {};
}

constexpr auto commands = std::to_array<SlashCommand>({
    {.name = "model", .description = "Choose the model for the next turns", .hint = "[name]", .run = modelCommand},
    {.name = "effort", .description = "Choose how hard the model thinks", .hint = "[level]", .run = effortCommand},
    {.name = "fast",
     .description = "Turn faster answers on or off, which can use more of your plan",
     .hint = "[on|off]",
     .run = fastCommand},
    {.name = "context",
     .description = "Choose the size of the context window",
     .hint = "[tokens|default]",
     .run = contextCommand},
    {.name = "compact", .description = "Summarize the conversation context now", .hint = {}, .run = compactCommand},
    {.name = "rewind",
     .description = "Go back to an earlier message and edit it",
     .hint = "[turn] [files|chat]",
     .run = rewindCommand},
    {.name = "fork",
     .description = "Start a new conversation from an earlier message",
     .hint = "[turn] [files|chat]",
     .run = forkCommand},
    {.name = "resume",
     .description = "Continue an earlier conversation of this directory",
     .hint = "[id]",
     .run = resumeCommand},
    {.name = "new", .description = "Start a new conversation", .hint = {}, .run = newCommand},
    {.name = "copy", .description = "Copy the last answer", .hint = {}, .run = copyCommand},
    {.name = "status", .description = "Show the model, effort and context usage", .hint = {}, .run = statusCommand},
    {.name = "ps",
     .description = "List background commands and stop one",
     .hint = "[stop pid]",
     .run = psCommand,
     .during_turn = true},
    {.name = "hooks",
     .description = "Review and manage command hooks",
     .hint = "[trust|disable id]",
     .run = hooksCommand},
    {.name = "quit", .description = "Exit MicroCodex", .hint = {}, .run = quitCommand, .during_turn = true},
});
static_assert(builtin::distinctNames(commands));
static_assert(std::ranges::all_of(commands, [](const auto& command) {
    return std::ranges::all_of(command.name, isCommandNameCharacter);
}));

}  // namespace

std::expected<SlashCommandRegistry, std::string> makeBuiltinSlashCommands() {
    SlashCommandRegistry registry;
    for (const auto& command : commands) {
        // Preserve the original completions and prompt handling when no hooks exist.
        if (command.run == hooksCommand && !Hooks{}.configured()) continue;
        TRY_VOID(registry.add(command));
    }
    return registry;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
