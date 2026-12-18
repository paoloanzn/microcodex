// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "tools/bash-safety.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

// A hand-written matcher for the denied command patterns. It replaces five
// std::regex patterns (POSIX extended, case-insensitive) and keeps their
// semantics: a command word must start the input or follow whitespace or one
// of ;|&(), and a flag must follow whitespace within the same command segment
// and end the input or be followed by whitespace or ;|&.

namespace {

bool isSpace(const char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
bool isWordBreak(const char c) { return isSpace(c) || c == ';' || c == '|' || c == '&' || c == '(' || c == ')'; }
bool isFlagEnd(const char c) { return isSpace(c) || c == ';' || c == '|' || c == '&'; }
bool isAlpha(const char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isAlnum(const char c) { return isAlpha(c) || (c >= '0' && c <= '9'); }
char lower(const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool equalsIgnoringCase(const std::string_view text, const std::string_view word) {
    if (text.size() != word.size()) return false;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (lower(text[index]) != word[index]) return false;
    }
    return true;
}

bool endsWithIgnoringCase(const std::string_view text, const std::string_view suffix) {
    return text.size() >= suffix.size() && equalsIgnoringCase(text.substr(text.size() - suffix.size()), suffix);
}

// -[[:alpha:]]*f[[:alpha:]]*
bool isShortForceFlag(const std::string_view token) {
    if (token.size() < 2 || token.front() != '-') return false;
    bool force = false;
    for (const char c : token.substr(1)) {
        if (!isAlpha(c)) return false;
        force = force || lower(c) == 'f';
    }
    return force;
}

enum class Flag : unsigned char { RmForce, GitHard, GitCleanForce };

bool matchesFlag(const Flag flag, const std::string_view token) {
    switch (flag) {
        case Flag::RmForce:
        case Flag::GitCleanForce: return equalsIgnoringCase(token, "--force") || isShortForceFlag(token);
        case Flag::GitHard: return equalsIgnoringCase(token, "--hard");
    }
    return false;
}

// Matches `[[:space:]]+([^;|&\n]*[[:space:]])?FLAG($|[[:space:];|&])` from
// `start`, the end of the command words: a run of spaces, then any text
// without ;|& or a newline, then one space right before the flag. A flag
// token runs to whitespace, ;|& or the end of the input.
bool segmentHasFlag(const std::string_view command, const std::size_t start, const Flag flag) {
    if (start >= command.size() || !isSpace(command[start])) return false;
    std::size_t middle = start;  // where the text after the leading spaces begins
    while (middle < command.size() && isSpace(command[middle])) ++middle;
    for (std::size_t flag_start = start + 1; flag_start < command.size(); ++flag_start) {
        const std::size_t separator = flag_start - 1;  // the one space before the flag
        if (separator > middle) {
            const char c = command[separator - 1];
            if (c == ';' || c == '|' || c == '&' || c == '\n') return false;
        }
        if (!isSpace(command[separator])) continue;
        std::size_t end = flag_start;
        while (end < command.size() && !isFlagEnd(command[end])) ++end;
        if (matchesFlag(flag, command.substr(flag_start, end - flag_start))) return true;
    }
    return false;
}

// The next word after whitespace, as a token ending at a word break.
std::optional<std::pair<std::string_view, std::size_t>> nextWord(const std::string_view command, std::size_t position) {
    if (position >= command.size() || !isSpace(command[position])) return std::nullopt;
    while (position < command.size() && isSpace(command[position])) ++position;
    std::size_t end = position;
    while (end < command.size() && !isWordBreak(command[end])) ++end;
    return std::pair{command.substr(position, end - position), end};
}

bool isDestructiveSystemCommand(const std::string_view word) {
    if (equalsIgnoringCase(word, "fdisk") || equalsIgnoringCase(word, "parted") ||
        equalsIgnoringCase(word, "shutdown") || equalsIgnoringCase(word, "reboot") ||
        equalsIgnoringCase(word, "halt") || equalsIgnoringCase(word, "poweroff") || equalsIgnoringCase(word, "mkfs")) {
        return true;
    }
    if (word.size() < 6 || !equalsIgnoringCase(word.substr(0, 5), "mkfs.")) return false;
    return std::ranges::all_of(word.substr(5), [](const char c) { return isAlnum(c) || c == '_' || c == '-'; });
}

// The denied patterns, in the order their reasons take precedence.
enum class Denial : std::uint8_t { ForcedRemoval, GitResetHard, GitCleanForce, GitCheckoutPaths, SystemCommand, None };

Denial earlier(const Denial left, const Denial right) { return std::min(left, right); }

// `git reset ... --hard`, `git clean ... -f` and `git checkout --`, after the
// "git" word that ends at `end`.
Denial gitDenial(const std::string_view command, const std::size_t end) {
    const auto sub = nextWord(command, end);
    if (!sub) return Denial::None;
    const auto [name, sub_end] = *sub;
    Denial denial = Denial::None;
    if (equalsIgnoringCase(name, "reset") && segmentHasFlag(command, sub_end, Flag::GitHard)) {
        denial = earlier(denial, Denial::GitResetHard);
    }
    if (equalsIgnoringCase(name, "clean") && segmentHasFlag(command, sub_end, Flag::GitCleanForce)) {
        denial = earlier(denial, Denial::GitCleanForce);
    }
    if (equalsIgnoringCase(name, "checkout")) {
        const auto dashes = nextWord(command, sub_end);
        if (dashes && dashes->first == "--" &&
            (dashes->second == command.size() || isFlagEnd(command[dashes->second]))) {
            denial = earlier(denial, Denial::GitCheckoutPaths);
        }
    }
    return denial;
}

// The earliest pattern that the command word at [start, end) begins.
Denial wordDenial(const std::string_view command, const std::size_t start, const std::size_t end) {
    const std::string_view word = command.substr(start, end - start);
    Denial denial = Denial::None;
    const bool is_rm = equalsIgnoringCase(word, "rm") || (word.size() > 3 && endsWithIgnoringCase(word, "/rm"));
    if (is_rm && segmentHasFlag(command, end, Flag::RmForce)) denial = earlier(denial, Denial::ForcedRemoval);
    if (equalsIgnoringCase(word, "git")) denial = earlier(denial, gitDenial(command, end));
    const bool ends_command = end == command.size() || isFlagEnd(command[end]);
    if (ends_command && isDestructiveSystemCommand(word)) denial = earlier(denial, Denial::SystemCommand);
    return denial;
}

std::optional<std::string_view> reason(const Denial denial) {
    switch (denial) {
        case Denial::ForcedRemoval: return "forced file removal is blocked";
        case Denial::GitResetHard: return "git reset --hard is blocked";
        case Denial::GitCleanForce: return "forced git clean is blocked";
        case Denial::GitCheckoutPaths: return "git checkout -- is blocked";
        case Denial::SystemCommand: return "system or disk destructive command is blocked";
        case Denial::None: return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace

namespace microcodex {

std::optional<std::string_view> deniedBashCommandReason(const std::string_view command) {
    // Every command word is checked, and the pattern listed first wins, as
    // with the original sequence of regex searches.
    Denial denial = Denial::None;
    for (std::size_t start = 0; start < command.size(); ++start) {
        if (isWordBreak(command[start]) || (start > 0 && !isWordBreak(command[start - 1]))) continue;
        std::size_t end = start;
        while (end < command.size() && !isWordBreak(command[end])) ++end;
        denial = earlier(denial, wordDenial(command, start, end));
        start = end;
    }
    return reason(denial);
}

}  // namespace microcodex
