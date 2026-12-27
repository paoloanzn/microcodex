// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/command_execution/user_shell.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkostemp here.
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <expected>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"
#include "libmicrocodex/command_execution/denied_commands.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

std::string shellSingleQuote(const std::string_view value) {
    std::string quoted;
    quoted.reserve(value.size() + 8);
    for (const char character : value) {
        if (character == '\'') {
            quoted += "'\\''";
        } else {
            quoted += character;
        }
    }
    return quoted;
}

std::string shellRcPrefix(const std::string_view shell) {
    const std::string_view name = shell.substr(shell.rfind('/') + 1);
    if (name == "zsh") {
        return R"(if [[ -n "$ZDOTDIR" ]]; then __microcodex_rc="$ZDOTDIR/.zshrc"; else __microcodex_rc="$HOME/.zshrc"; fi; [[ -r "$__microcodex_rc" ]] && . "$__microcodex_rc"; unset __microcodex_rc; )";
    }
    if (name == "bash") {
        return R"(if [[ -z "$BASH_ENV" && -r "$HOME/.bashrc" ]]; then . "$HOME/.bashrc"; fi; )";
    }
    return R"(if [ -n "$ENV" ] && [ -r "$ENV" ]; then . "$ENV"; fi; )";
}

// Creates an empty private file in the user's temporary directory and sets
// `path` to it.
io::File temporaryFile(const std::string_view name, std::string& path) {
    std::string_view directory = "/tmp";
    for (const char* variable : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"}) {
        const std::string_view value = io::environmentValue(variable);
        if (value.empty()) continue;
        directory = value;
        break;
    }
    path = concat({directory, "/microcodex-", name, ".XXXXXX"});
    return io::File::adopt(mkostemp(path.data(), O_CLOEXEC));
}

class UserShellContext {
public:
    explicit UserShellContext(const std::stop_token stop_token) {
        const std::string_view configured = io::environmentValue("SHELL");
        shell_ = configured.empty() ? "/bin/sh" : configured;
        if (!io::isRegularFile(shell_)) shell_ = "/bin/sh";

        std::string path;
        if (!temporaryFile("shell-snapshot", path)) return;
        // Run the login shell once to export its environment. Shell startup is
        // best-effort: on any failure commands run in the login shell, which
        // still sources its interactive rc file.
        const std::string script =
            concat({shellRcPrefix(shell_), "unset PWD OLDPWD; export -p > '", shellSingleQuote(path), "'"});
        const auto captured = runProcess({shell_, "-lc", script}, stop_token,
                                         {.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10)});
        if (captured && captured->error_code == 0 && io::fileSize(path).value_or(0) != 0) {
            snapshot_ = std::move(path);
        } else {
            unlink(path.c_str());
        }
    }

    UserShellContext(const UserShellContext&) = delete;
    UserShellContext& operator=(const UserShellContext&) = delete;
    UserShellContext(UserShellContext&&) = delete;
    UserShellContext& operator=(UserShellContext&&) = delete;

    ~UserShellContext() {
        if (!snapshot_.empty()) unlink(snapshot_.c_str());
    }

    [[nodiscard]] std::vector<std::string> command(const std::string_view script) const {
        if (snapshot_.empty()) return {shell_, "-lc", concat({shellRcPrefix(shell_), script})};
        return {shell_, "-c",
                concat({"if . '", shellSingleQuote(snapshot_), "' >/dev/null 2>&1; then :; fi\n\n", script})};
    }

private:
    std::string shell_;
    // The file with the exported environment, or empty without one.
    std::string snapshot_;
};

const UserShellContext& userShellContext(const std::stop_token stop_token) {
    // Static initialization is thread-safe. Passing the first caller's stop
    // token keeps the one-time snapshot capture interruptible as well.
    static const UserShellContext context(stop_token);
    return context;
}

// The program and arguments that run `command` in the user's shell. Blocks
// lexically recognized destructive commands before starting it, for example:
// `rm -rf path`, `git reset --hard`, `git clean -fd`, or `mkfs.ext4 device`.
std::expected<std::vector<std::string>, std::string> shellArguments(const std::string& command,
                                                                    const std::stop_token stop_token) {
    if (command.empty()) return std::unexpected("command must not be empty");
    if (const auto reason = deniedBashCommandReason(command)) {
        return std::unexpected(concat({"command denied: ", *reason}));
    }
    return userShellContext(stop_token).command(command);
}

// Leaves an ended shell unreaped, so its process ID stays its own. A shell that
// cannot be waited for counts as ended.
bool hasExited(const BackgroundCommand& command) {
    siginfo_t info{};
    return waitid(P_PID, static_cast<id_t>(command.pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0 || info.si_pid != 0;
}

}  // namespace

std::expected<ProcessResult, std::string> runShellCommand(const std::string& command,
                                                          const std::stop_token stop_token) {
    TRY(arguments, shellArguments(command, stop_token));
    return runToEnd(arguments, stop_token);
}

std::expected<BackgroundCommand, std::string> BackgroundCommands::start(const std::string& text,
                                                                        const std::stop_token stop_token) {
    TRY(arguments, shellArguments(text, stop_token));
    std::string output;
    const io::File file = temporaryFile("output", output);
    if (!file) return std::unexpected(io::systemError("Could not create the output file"));
    const std::scoped_lock lock(mutex_);
    if (closed_) {
        unlink(output.c_str());
        return std::unexpected("The agent has ended");
    }
    outputs_.push_back(output);
    const pid_t pid =
        startProcess(std::move(arguments), {.output = file.get(), .errors = file.get(), .background = true});
    if (pid == -1) return std::unexpected(io::systemError("fork failed"));
    return commands_.emplace_back(BackgroundCommand{.pid = pid, .text = text, .output = std::move(output)});
}

std::vector<BackgroundCommand> BackgroundCommands::running() {
    const std::scoped_lock lock(mutex_);
    std::vector<BackgroundCommand> running = commands_;
    std::erase_if(running, hasExited);
    return running;
}

bool BackgroundCommands::stop(const pid_t pid) {
    const std::scoped_lock lock(mutex_);
    const auto command = std::ranges::find(commands_, pid, &BackgroundCommand::pid);
    if (command == commands_.end() || hasExited(*command)) return false;
    signalProcess(pid, command->stopped ? SIGKILL : SIGTERM);
    command->stopped = true;
    return true;
}

std::string BackgroundCommands::takeEnded() {
    const std::scoped_lock lock(mutex_);
    const auto command = std::ranges::find_if(commands_, hasExited);
    if (command == commands_.end()) return {};
    // The shell is still unreaped, so its group ID cannot name another
    // group yet. Whatever it left running stops with it.
    kill(-command->pid, SIGTERM);
    const int status = reap(command->pid);
    const std::string_view text = command->text;
    std::string message = concat({"<background_command>\nProcess ", std::to_string(command->pid),
                                  command->stopped ? " was stopped by the user" : " ended", " with exit code ",
                                  std::to_string(exitCode(status)), ": ", text.substr(0, text.find('\n')),
                                  "\nOutput: ", command->output, "\n</background_command>"});
    commands_.erase(command);
    return message;
}

void BackgroundCommands::close() {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
    for (const BackgroundCommand& command : commands_) signalProcess(command.pid, SIGTERM);
    // One second to clean up, as an interrupted command gets.
    for (int wait = 0; wait < 50 && !std::ranges::all_of(commands_, hasExited); ++wait) poll(nullptr, 0, 20);
    for (const BackgroundCommand& command : commands_) killAndReap(command.pid);
    for (const std::string& output : outputs_) unlink(output.c_str());
    commands_.clear();
    outputs_.clear();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
