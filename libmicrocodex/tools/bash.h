// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <cstddef>
#include <expected>
#include <mutex>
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
// the call, until its agent is gone.
struct BackgroundCommand {
    pid_t pid;
    std::string text;
    std::string output;    // the file that receives its stdout and stderr
    bool stopped = false;  // the user asked it to stop
};

// The background commands of one agent that the model has not been told have
// ended. Each leads its own process group and writes to its own file, so no
// thread has to watch it. Any thread can call these.
class BackgroundCommands {
public:
    BackgroundCommands() = default;
    BackgroundCommands(const BackgroundCommands&) = delete;
    BackgroundCommands& operator=(const BackgroundCommands&) = delete;
    BackgroundCommands(BackgroundCommands&&) = delete;
    BackgroundCommands& operator=(BackgroundCommands&&) = delete;
    ~BackgroundCommands() { close(); }

    std::expected<BackgroundCommand, std::string> start(const std::string& text, std::stop_token stop_token);
    // The ones that are still running, oldest first.
    std::vector<BackgroundCommand> running();
    // Sends SIGTERM to the command's process group and, when called again,
    // SIGKILL. Returns false when no such command is running.
    bool stop(pid_t pid);
    // The message that tells the model about one command that has ended, or an
    // empty string. Each ended command is reported once.
    std::string takeEnded();
    // Stops the commands, removes their output files and starts no more. A tool
    // call that ignores its stop can outlive the agent, but its commands do not.
    void close();

private:
    std::mutex mutex_;
    std::vector<BackgroundCommand> commands_;
    std::vector<std::string> outputs_;
    bool closed_ = false;
};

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
