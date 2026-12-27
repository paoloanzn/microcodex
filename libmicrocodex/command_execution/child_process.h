// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

struct ProcessResult {
    std::string output;  // not `stdout`: musl defines stdout and stderr as macros
    std::string errors;
    int error_code;
};

struct ProcessOptions {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    // The complete environment, or nothing for ours. See programEnvironment().
    char** environment = nullptr;
    // Only a hook has any. Nothing but the hook then decides when it ends: a
    // stop or its deadline also ends what it left running.
    std::string_view input;
};

// Runs a program until it ends, in its own process group, and collects its
// output. A stop sends SIGINT to the whole group, then SIGKILL after a second.
// A program with an environment of its own gets three seconds: long enough to
// stop its own commands first, as a MicroCodex sub-agent does.
std::expected<ProcessResult, std::string> runProcess(const std::vector<std::string>& arguments,
                                                     std::stop_token stop_token, const ProcessOptions& options = {});
// The same for a caller that reports an interrupted command as an error.
std::expected<ProcessResult, std::string> runToEnd(const std::vector<std::string>& arguments,
                                                   std::stop_token stop_token, const ProcessOptions& options = {});
// The same without a shell or the denylist, with /dev/null as standard input,
// the default SIGINT and SIGTERM handling, and variables (NAME=VALUE) added to
// the environment. It is killed after timeout_seconds, unless that is 0.
std::expected<ProcessResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                     std::stop_token stop_token, std::span<std::string> variables,
                                                     std::size_t timeout_seconds = 0);

// Our environment with `variables` (NAME=VALUE) replacing those of the same
// name, and without those named in `left_out`. It borrows `variables`.
std::vector<char*> programEnvironment(std::span<std::string> variables,
                                      std::span<const std::string_view> left_out = {});

// What a new process gets, beside its arguments. Descriptors that are -1 are
// left as they are.
struct ProcessSetup {
    int input = -1;
    int output = -1;
    int errors = -1;
    // The complete environment of a program or hook; a command inherits ours.
    char** environment = nullptr;
    // Leave the terminal's session, so nothing it runs can wait for the terminal.
    bool background = false;
};

// Forks and execs a command without waiting for it. Returns -1 and sets errno
// when fork() fails.
pid_t startProcess(std::vector<std::string> arguments, const ProcessSetup& setup);
// Signals the process group that `pid` leads.
void signalProcess(pid_t pid, int signal_number);
// Waits for the process to end and returns its wait status.
int reap(pid_t pid);
void killAndReap(pid_t pid);
// The exit code a shell would report for a wait status.
int exitCode(int status);

}  // namespace microcodex
