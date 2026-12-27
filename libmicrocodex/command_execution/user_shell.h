// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <expected>
#include <mutex>
#include <stop_token>
#include <string>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"

namespace microcodex {

// Runs a command in the user's shell, with the environment a login shell has,
// and waits for it. Refuses the commands on the denylist.
std::expected<ProcessResult, std::string> runShellCommand(const std::string& command, std::stop_token stop_token);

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

}  // namespace microcodex
