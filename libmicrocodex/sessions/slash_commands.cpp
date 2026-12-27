// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/sessions/slash_commands.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/sessions/builtin_registry.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::string_view whitespace = " \t\r\n";

using builtin::isCommandNameCharacter;

bool isValidName(const std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, isCommandNameCharacter);
}

struct CommandLine {
    std::string_view name;
    std::string_view arguments;
};

// Splits "/name arguments" into its name and its trimmed arguments.
std::optional<CommandLine> parseCommandLine(const std::string_view input) {
    if (!input.starts_with('/')) return std::nullopt;
    const std::string_view rest = input.substr(1);
    const std::size_t name_end = std::min(rest.find_first_of(whitespace), rest.size());
    std::string_view arguments = rest.substr(name_end);
    const std::size_t first = arguments.find_first_not_of(whitespace);
    arguments = first == std::string_view::npos ? std::string_view{} : arguments.substr(first);
    arguments = arguments.substr(0, arguments.find_last_not_of(whitespace) + 1);
    return CommandLine{.name = rest.substr(0, name_end), .arguments = arguments};
}

}  // namespace

std::expected<void, std::string> SlashCommandRegistry::add(std::shared_ptr<const SlashCommand> command) {
    if (!command) return std::unexpected("Slash command cannot be null");
    const std::string_view name = command->name();
    if (!isValidName(name)) {
        return std::unexpected(concat({"Invalid slash command name '", name, "'"}));
    }
    const bool duplicate =
        std::ranges::any_of(commands_, [name](const auto& existing) { return existing->name() == name; });
    if (duplicate) return std::unexpected(concat({"Duplicate slash command '/", name, "'"}));
    commands_.push_back(std::move(command));
    return {};
}

std::optional<std::vector<CommandEffect>> SlashCommandRegistry::dispatch(const std::string_view input,
                                                                         const CommandSnapshot& snapshot) const {
    const std::optional<CommandLine> line = parseCommandLine(input);
    if (!line) return std::nullopt;
    const auto found =
        std::ranges::find_if(commands_, [line](const auto& command) { return command->name() == line->name; });
    if (found == commands_.end()) return std::nullopt;

    const SlashCommand& command = **found;
    const auto reject = [&command](const char* reason) {
        // An initializer_list would copy the entire effect variant, including pickers.
        std::vector<CommandEffect> effects;
        effects.emplace_back(ShowError{concat({"'/", command.name(), "' ", reason})});
        return effects;
    };
    if (snapshot.turn_running && !command.availableDuringTurn()) {
        return reject("is not available while a turn is running");
    }
    if (command.argumentHint().empty() && !line->arguments.empty()) return reject("takes no arguments");
    return command.run(line->arguments, snapshot);
}

std::vector<const SlashCommand*> SlashCommandRegistry::completions(const std::string_view input) const {
    std::vector<const SlashCommand*> matches;
    if (!input.starts_with('/')) return matches;
    const std::string_view prefix = input.substr(1);
    if (!std::ranges::all_of(prefix, isCommandNameCharacter)) return matches;
    for (const auto& command : commands_) {
        if (command->name().starts_with(prefix)) matches.push_back(command.get());
    }
    return matches;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
