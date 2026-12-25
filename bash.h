// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <cstddef>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

struct BashCommandResult {
    std::string output;  // not `stdout`: musl defines stdout and stderr as macros
    std::string errors;
    int error_code;
};

std::expected<BashCommandResult, std::string> bash(const std::string& cmd);
std::expected<BashCommandResult, std::string> bash(const std::string& cmd, std::stop_token stop_token);

// A command that the bash tool started with background set. It runs on after
// the call, and is stopped when MicroCodex exits.
struct BackgroundCommand {
    pid_t pid;
    std::string text;
    std::string output;    // the file that receives its stdout and stderr
    bool stopped = false;  // the user asked it to stop
};

// The ones that are still running, oldest first.
std::vector<BackgroundCommand> backgroundCommands();
// Sends SIGTERM to the command's process group and, when called again,
// SIGKILL. Returns false when no such command is running.
bool stopBackgroundCommand(pid_t pid);
// The message that tells the model about one command that has ended, or an
// empty string. Each ended command is reported once.
std::string takeEndedCommand();

// Only for reviewed hook declarations. The event goes to stdin, never into shell source.
std::expected<BashCommandResult, std::string> runHookCommand(const std::string& command, std::string_view input,
                                                             std::size_t timeout_seconds, std::stop_token stop_token);

// Runs a program directly, without a shell or the denylist, in its own
// process group, with /dev/null as standard input, the default SIGINT and
// SIGTERM handling, and variables (NAME=VALUE) added to its environment. A
// stop sends SIGINT to the whole group, then SIGKILL three seconds later:
// long enough for a program that first stops its own commands, such as a
// MicroCodex sub-agent. It is killed after timeout_seconds, unless that is 0.
std::expected<BashCommandResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                         std::stop_token stop_token, std::span<std::string> variables,
                                                         std::size_t timeout_seconds = 0);

}  // namespace microcodex
