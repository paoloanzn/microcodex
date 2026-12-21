// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "bash.h"

#include <fcntl.h>
#include <poll.h>    // IWYU pragma: keep
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "bash-safety.h"
#include "builtin-tool.h"
#include "concat.h"
#include "json.h"
#include "size-policy.h"
#include "tool.h"

MICROCODEX_SIZE_BEGIN

// glibc declares it in <unistd.h>, macOS in no header. It is the C runtime's
// own variable, so it cannot be const.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace {

using microcodex::concat;

void closeDescriptor(int& descriptor) {
    if (descriptor != -1) {
        close(descriptor);
        descriptor = -1;
    }
}

void signalProcess(const pid_t pid, const int signal_number) {
    // The child creates its own process group before exec. Signalling the
    // group also reaches commands that spawn descendants. Fall back to the
    // child itself if group creation lost a race or was unavailable.
    if (getpgid(pid) == pid) {
        if (kill(-pid, signal_number) == 0 || errno == ESRCH) {
            return;
        }
    }
    kill(pid, signal_number);
}

void killAndReap(const pid_t pid) {
    signalProcess(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
}

std::string systemError(const std::string_view operation, const int error_number) {
    return concat({operation, ": ", std::generic_category().message(error_number)});
}

using PipeDescriptors = std::array<int, 2>;

// Commands start in parallel, and one that inherits another's pipe keeps it
// open for as long as it runs, so every pipe closes on exec.
bool outputPipe(PipeDescriptors& descriptors) {
#ifdef __linux__
    return pipe2(descriptors.data(), O_CLOEXEC) == 0;
#else
    if (pipe(descriptors.data()) != 0) return false;
    for (int descriptor : descriptors) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl is variadic.
        if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) == -1) {
            for (int& end : descriptors) closeDescriptor(end);
            return false;
        }
    }
    return true;
#endif
}

void createPipes(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe) {
    if (!outputPipe(stdout_pipe)) {
        throw std::runtime_error(systemError("pipe failed", errno));
    }
    if (!outputPipe(stderr_pipe)) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        throw std::runtime_error(systemError("pipe failed", error_number));
    }
}

// Runs in the forked child: redirects output into the pipes and execs the
// command. Only async-signal-safe calls are allowed here. A program, run by
// runProgram(), comes with its complete environment. A background command
// leaves the terminal's session, so nothing it runs can wait for the terminal.
[[noreturn]] void execChild(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe, std::vector<char*>& argv,
                            char** program_environment, PipeDescriptors& input, const bool background) {
    closeDescriptor(stdout_pipe[0]);
    closeDescriptor(stderr_pipe[0]);

    // A separate group lets interruption terminate the whole command
    // tree instead of leaving grandchildren running in the background.
    if (background) {
        setsid();
    } else {
        setpgid(0, 0);
    }
    if (dup2(stdout_pipe[1], STDOUT_FILENO) == -1 || dup2(stderr_pipe[1], STDERR_FILENO) == -1) {
        _exit(126);
    }
    closeDescriptor(stdout_pipe[1]);
    closeDescriptor(stderr_pipe[1]);
    // The forking thread may block signals (a headless run waits for them
    // with sigwait()), and the mask survives exec.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child runs a single thread.
    sigprocmask(SIG_SETMASK, &no_signals, nullptr);
    if (input[0] != -1) {
        closeDescriptor(input[1]);
        if (dup2(input[0], STDIN_FILENO) == -1) _exit(126);
        closeDescriptor(input[0]);
    } else if (program_environment != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
        int null_input = open("/dev/null", O_RDONLY);
        if (null_input == -1 || dup2(null_input, STDIN_FILENO) == -1) _exit(126);
        closeDescriptor(null_input);
    }
    if (program_environment != nullptr) {
        // An ignored SIGINT survives exec, as in a background job; a stop
        // must still reach the program. Nothing can report a failure here.
        static_cast<void>(std::signal(SIGINT, SIG_DFL));
        static_cast<void>(std::signal(SIGTERM, SIG_DFL));
        // Replacing the pointer is a plain store, so unlike setenv() it is
        // safe here, and execvp() passes it on.
        environ = program_environment;
    }

    execvp(argv.front(), argv.data());

    // execvp() returns only on failure. Use the C system call here
    // because C++ streams are not safe after fork in a multithreaded process.
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child runs a single thread and must not allocate.
    const char* message = std::strerror(errno);
    // Nothing can report a failed write from here, so the results are dropped.
    [[maybe_unused]] const ssize_t message_written = ::write(STDERR_FILENO, message, std::strlen(message));
    [[maybe_unused]] const ssize_t newline_written = ::write(STDERR_FILENO, "\n", 1);
    _exit(127);
}

// Everything the parent tracks while it waits for the child and drains its
// stdout and stderr pipes.
struct ChildProcess {
    static constexpr nfds_t stream_count = 3;
    pid_t pid = -1;
    std::array<pollfd, stream_count> descriptors{};
    bool hook = false;
    int open_streams = 2;
    int status = 0;
    bool exited = false;
    bool sent_interrupt = false;
    bool sent_kill = false;
    bool timed_out = false;
    std::chrono::seconds interrupt_grace{1};  // three for a program, which stops its own commands first
    std::chrono::steady_clock::time_point interrupt_time;
};

// Kills the child at the deadline, interrupts it on stop, and escalates an
// interrupt that has been ignored for its grace period.
void signalChild(ChildProcess& child, const std::stop_token& stop_token,
                 const std::optional<std::chrono::steady_clock::time_point>& deadline) {
    if (child.exited) {
        // A background descendant may still hold the output pipes open.
        if (child.hook && deadline && (stop_token.stop_requested() || std::chrono::steady_clock::now() >= *deadline)) {
            kill(-child.pid, SIGKILL);
            for (auto& stream : child.descriptors) closeDescriptor(stream.fd);
            child.open_streams = 0;
            child.timed_out = true;
        }
        return;
    }
    if (deadline && std::chrono::steady_clock::now() >= *deadline && !child.sent_kill) {
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
        child.timed_out = true;
    }
    if (stop_token.stop_requested() && !child.sent_interrupt) {
        signalProcess(child.pid, SIGINT);
        child.sent_interrupt = true;
        child.interrupt_time = std::chrono::steady_clock::now();
    }
    if (child.sent_interrupt && !child.sent_kill &&
        std::chrono::steady_clock::now() - child.interrupt_time >= child.interrupt_grace) {
        // SIGINT gives well-behaved commands time to clean up. SIGKILL
        // guarantees that interrupt() cannot wait forever otherwise.
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
    }
}

void reapChild(ChildProcess& child) {
    if (child.exited) return;
    const pid_t wait_result = waitpid(child.pid, &child.status, WNOHANG);
    if (wait_result == child.pid) {
        child.exited = true;
    } else if (wait_result == -1 && errno != EINTR) {
        const int error_number = errno;
        for (auto& stream : child.descriptors) closeDescriptor(stream.fd);
        throw std::runtime_error(systemError("waitpid failed", error_number));
    }
}

// Waits briefly for output. Returns false when there is nothing to read yet.
bool waitForOutput(ChildProcess& child) {
    if (child.open_streams == 0 && child.descriptors[2].fd < 0) {
        // poll() with no live descriptors provides a short cancellable
        // wait while the process finishes after closing its streams.
        poll(nullptr, 0, 50);
        return false;
    }

    const nfds_t stream_count = child.hook ? ChildProcess::stream_count : 2;
    const int poll_result = poll(child.descriptors.data(), stream_count, 100);
    if (poll_result == -1) {
        if (errno == EINTR) {
            return false;
        }
        const int error_number = errno;
        for (auto& stream : child.descriptors) closeDescriptor(stream.fd);
        if (!child.hook || !child.exited) killAndReap(child.pid);
        throw std::runtime_error(systemError("poll failed", error_number));
    }
    return true;
}

void readStream(pollfd& descriptor, std::string& destination, const std::span<char> buffer, int& open_streams) {
    if (descriptor.fd == -1) {
        return;
    }

    if ((descriptor.revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t count = ::read(descriptor.fd, buffer.data(), buffer.size());
        if (count > 0) {
            destination.append(buffer.data(), static_cast<std::size_t>(count));
        } else if (count == 0 || errno != EINTR) {
            closeDescriptor(descriptor.fd);
            --open_streams;
        }
    }

    if (descriptor.fd != -1 && (descriptor.revents & (POLLERR | POLLNVAL)) != 0) {
        closeDescriptor(descriptor.fd);
        --open_streams;
    }
}

// status stays non-const: macOS's W* macros cast its address to int*.
int exitCode(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

bool inputChannel(PipeDescriptors& channel) {
#ifdef __APPLE__
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, channel.data()) != 0) return false;
    const int enable = 1;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): POSIX fcntl is variadic.
    return fcntl(channel[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(channel[1], F_SETFD, FD_CLOEXEC) == 0 &&
           setsockopt(channel[1], SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof enable) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
#else
    return socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel.data()) == 0;
#endif
}

// Send stdin incrementally while draining both output streams. A hook may
// exit without reading anything or write more than a pipe buffer first.
void sendInput(pollfd& stream, std::string_view& input) {
    if (stream.fd < 0 || stream.revents == 0) return;
#ifdef __APPLE__
    constexpr int flags = MSG_DONTWAIT;
#else
    constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#endif
    const auto count = send(stream.fd, input.data(), input.size(), flags);
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (count > 0) input.remove_prefix(static_cast<std::size_t>(count));
    if (count <= 0 || input.empty()) {
        shutdown(stream.fd, SHUT_WR);
        closeDescriptor(stream.fd);
    }
}

// Forks and execs a command. Returns -1 and sets errno when fork() fails.
pid_t startProcess(const std::vector<std::string>& arguments, PipeDescriptors& stdout_pipe,
                   PipeDescriptors& stderr_pipe, char** program_environment, PipeDescriptors& input,
                   const bool background = false) {
    // execvp() takes mutable strings, so it gets its own copies.
    std::vector<std::string> writable_arguments = arguments;
    std::vector<char*> argv;
    argv.reserve(writable_arguments.size() + 1);
    for (std::string& argument : writable_arguments) {
        argv.push_back(argument.data());
    }
    // execvp() requires a null-terminated argument vector.
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid == 0) execChild(stdout_pipe, stderr_pipe, argv, program_environment, input, background);
    return pid;
}

microcodex::BashCommandResult runProcess(
    const std::vector<std::string>& arguments, const std::stop_token stop_token,
    const std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt,
    char** program_environment = nullptr, std::string_view input = {}) {
    if (stop_token.stop_requested()) {
        throw std::runtime_error("Command interrupted");
    }
    if (arguments.empty()) {
        throw std::invalid_argument("command must not be empty");
    }

    PipeDescriptors stdout_pipe{-1, -1};
    PipeDescriptors stderr_pipe{-1, -1};
    createPipes(stdout_pipe, stderr_pipe);

    PipeDescriptors channel{-1, -1};
    const bool ready = input.empty() || inputChannel(channel);
    const pid_t pid = ready ? startProcess(arguments, stdout_pipe, stderr_pipe, program_environment, channel) : -1;
    if (pid == -1) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        closeDescriptor(stderr_pipe[0]);
        closeDescriptor(stderr_pipe[1]);
        closeDescriptor(channel[0]);
        closeDescriptor(channel[1]);
        throw std::runtime_error(systemError(ready ? "fork failed" : "socketpair failed", error_number));
    }
    closeDescriptor(channel[0]);

    closeDescriptor(stdout_pipe[1]);
    closeDescriptor(stderr_pipe[1]);
    // The child also calls setpgid(); doing it in the parent closes the
    // short race before the child reaches that line. EACCES/ESRCH are safe
    // here because the child has either exec'd or already exited.
    setpgid(pid, pid);

    microcodex::BashCommandResult result{};
    std::array<char, 4096> buffer{};
    ChildProcess child{
        .pid = pid,
        .descriptors = {{{.fd = stdout_pipe[0], .events = POLLIN, .revents = 0},
                         {.fd = stderr_pipe[0], .events = POLLIN, .revents = 0},
                         {.fd = channel[1], .events = POLLOUT, .revents = 0}}},
        .hook = !input.empty(),
    };
    if (program_environment != nullptr && input.empty()) child.interrupt_grace = std::chrono::seconds(3);

    while (child.open_streams > 0 || !child.exited) {
        signalChild(child, stop_token, deadline);
        reapChild(child);
        if (!waitForOutput(child)) {
            continue;
        }
        sendInput(child.descriptors[2], input);
        readStream(child.descriptors[0], result.output, buffer, child.open_streams);
        readStream(child.descriptors[1], result.errors, buffer, child.open_streams);
    }

    closeDescriptor(child.descriptors[2].fd);
    if (child.timed_out) {
        throw std::runtime_error("Command timed out");
    }
    result.error_code = exitCode(child.status);
    return result;
}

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

std::string shellRcPrefix(const std::filesystem::path& shell) {
    const std::string name = shell.filename().string();
    if (name == "zsh") {
        return R"(if [[ -n "$ZDOTDIR" ]]; then __microcodex_rc="$ZDOTDIR/.zshrc"; else __microcodex_rc="$HOME/.zshrc"; fi; [[ -r "$__microcodex_rc" ]] && . "$__microcodex_rc"; unset __microcodex_rc; )";
    }
    if (name == "bash") {
        return R"(if [[ -z "$BASH_ENV" && -r "$HOME/.bashrc" ]]; then . "$HOME/.bashrc"; fi; )";
    }
    return R"(if [ -n "$ENV" ] && [ -r "$ENV" ]; then . "$ENV"; fi; )";
}

// Creates an empty private file for the user's temporary directory and sets
// `path` to it. Returns its descriptor, or -1.
int temporaryFile(const std::string_view name, std::string& path) {
    std::error_code error;
    path = concat({std::filesystem::temp_directory_path(error).native(), "/microcodex-", name, ".XXXXXX"});
    return error ? -1 : mkstemp(path.data());
}

class UserShellContext {
public:
    explicit UserShellContext(const std::stop_token stop_token) {
        const char* configured = std::getenv("SHELL");
        const std::string_view configured_shell = configured != nullptr ? configured : "";
        shell_ = configured_shell.empty() ? std::filesystem::path("/bin/sh") : std::filesystem::path(configured_shell);
        std::error_code error;
        if (!std::filesystem::is_regular_file(shell_, error)) {
            shell_ = "/bin/sh";
        }

        std::string path;
        const int descriptor = temporaryFile("shell-snapshot", path);
        if (descriptor == -1) return;
        close(descriptor);
        snapshot_ = path;

        const std::string snapshot_path = shellSingleQuote(snapshot_.string());
        const std::string script =
            concat({shellRcPrefix(shell_), "unset PWD OLDPWD; export -p > '", snapshot_path, "'"});
        if (captureSnapshot(script, stop_token)) {
            valid_snapshot_ = true;
            return;
        }
        std::filesystem::remove(snapshot_, error);
        snapshot_.clear();
    }

    UserShellContext(const UserShellContext&) = delete;
    UserShellContext& operator=(const UserShellContext&) = delete;
    UserShellContext(UserShellContext&&) = delete;
    UserShellContext& operator=(UserShellContext&&) = delete;

    ~UserShellContext() {
        if (!snapshot_.empty()) {
            std::error_code error;
            std::filesystem::remove(snapshot_, error);
        }
    }

    [[nodiscard]] std::vector<std::string> command(const std::string_view script) const {
        if (valid_snapshot_) {
            const std::string snapshot_path = shellSingleQuote(snapshot_.string());
            return {
                shell_.string(),
                "-c",
                concat({"if . '", snapshot_path, "' >/dev/null 2>&1; then :; fi\n\n", script}),
            };
        }
        return {
            shell_.string(),
            "-lc",
            shellRcPrefix(shell_) + std::string(script),
        };
    }

private:
    // Runs the login shell once to export its environment into snapshot_.
    // Shell startup is best-effort: on any failure the caller falls back to
    // the user's login shell, which still sources its interactive rc file.
    [[nodiscard]] bool captureSnapshot(const std::string& script, const std::stop_token stop_token) const {
        try {
            const auto captured = runProcess({shell_.string(), "-lc", script}, stop_token,
                                             std::chrono::steady_clock::now() + std::chrono::seconds(10));
            std::error_code error;
            return captured.error_code == 0 && std::filesystem::file_size(snapshot_, error) != 0 && !error;
        } catch (...) {
            return false;
        }
    }

    std::filesystem::path shell_;
    std::filesystem::path snapshot_;
    bool valid_snapshot_ = false;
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
std::vector<std::string> shellArguments(const std::string& command, const std::stop_token stop_token) {
    if (command.empty()) throw std::invalid_argument("command must not be empty");
    if (const auto reason = microcodex::deniedBashCommandReason(command)) {
        throw std::invalid_argument(concat({"command denied: ", *reason}));
    }
    return userShellContext(stop_token).command(command);
}

// The commands started with background set that the model has not been told
// have ended. Each leads its own process group and writes to its own file, so
// no thread has to watch it. When MicroCodex exits, they are stopped and the
// files are removed.
class BackgroundCommands {
    using Command = microcodex::BackgroundCommand;

public:
    BackgroundCommands() = default;
    BackgroundCommands(const BackgroundCommands&) = delete;
    BackgroundCommands& operator=(const BackgroundCommands&) = delete;
    BackgroundCommands(BackgroundCommands&&) = delete;
    BackgroundCommands& operator=(BackgroundCommands&&) = delete;

    ~BackgroundCommands() {
        for (const Command& command : commands_) signalProcess(command.pid, SIGTERM);
        // One second to clean up, as an interrupted command gets.
        for (int wait = 0; wait < 50 && !std::ranges::all_of(commands_, hasExited); ++wait) poll(nullptr, 0, 20);
        for (const Command& command : commands_) killAndReap(command.pid);
        for (const std::string& output : outputs_) unlink(output.c_str());
    }

    Command start(const std::string& text, const std::stop_token stop_token) {
        const std::vector<std::string> arguments = shellArguments(text, stop_token);
        std::string output;
        PipeDescriptors file{-1, temporaryFile("output", output)};
        if (file[1] == -1) throw std::runtime_error(systemError("Could not create the output file", errno));
        const std::scoped_lock lock(mutex_);
        outputs_.push_back(output);
        PipeDescriptors no_input{-1, -1};
        const pid_t pid = startProcess(arguments, file, file, environ, no_input, true);
        const int error_number = errno;
        closeDescriptor(file[1]);
        if (pid == -1) throw std::runtime_error(systemError("fork failed", error_number));
        return commands_.emplace_back(Command{.pid = pid, .text = text, .output = std::move(output)});
    }

    std::vector<Command> running() {
        const std::scoped_lock lock(mutex_);
        std::vector<Command> running = commands_;
        std::erase_if(running, hasExited);
        return running;
    }

    bool stop(const pid_t pid) {
        const std::scoped_lock lock(mutex_);
        const auto command = std::ranges::find(commands_, pid, &Command::pid);
        if (command == commands_.end() || hasExited(*command)) return false;
        signalProcess(pid, command->stopped ? SIGKILL : SIGTERM);
        command->stopped = true;
        return true;
    }

    std::string takeEnded() {
        const std::scoped_lock lock(mutex_);
        const auto command = std::ranges::find_if(commands_, hasExited);
        if (command == commands_.end()) return {};
        // The shell is still unreaped, so its group ID cannot name another
        // group yet. Whatever it left running stops with it.
        kill(-command->pid, SIGTERM);
        int status = 0;
        while (waitpid(command->pid, &status, 0) == -1 && errno == EINTR) {}
        const std::string_view text = command->text;
        std::string message = concat({"<background_command>\nProcess ", std::to_string(command->pid),
                                      command->stopped ? " was stopped by the user" : " ended", " with exit code ",
                                      std::to_string(exitCode(status)), ": ", text.substr(0, text.find('\n')),
                                      "\nOutput: ", command->output, "\n</background_command>"});
        commands_.erase(command);
        return message;
    }

private:
    // Leaves an ended shell unreaped, so its process ID stays its own. A
    // shell that cannot be waited for counts as ended.
    static bool hasExited(const Command& command) {
        siginfo_t info{};
        return waitid(P_PID, static_cast<id_t>(command.pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0 ||
               info.si_pid != 0;
    }

    std::mutex mutex_;
    std::vector<Command> commands_;
    std::vector<std::string> outputs_;
};

BackgroundCommands& background() {
    static BackgroundCommands commands;
    return commands;
}

}  // namespace

namespace microcodex {

std::expected<BashCommandResult, std::string> bash(const std::string& cmd) { return bash(cmd, {}); }

std::expected<BashCommandResult, std::string> bash(const std::string& cmd, const std::stop_token stop_token) {
    try {
        BashCommandResult result = runProcess(shellArguments(cmd, stop_token), stop_token);
        if (stop_token.stop_requested()) {
            return std::unexpected("Command interrupted");
        }
        return result;
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::vector<BackgroundCommand> backgroundCommands() { return background().running(); }
bool stopBackgroundCommand(const pid_t pid) { return background().stop(pid); }
std::string takeEndedCommand() { return background().takeEnded(); }

namespace {

// Match Codex's non-inheritable credentials for hook processes.
bool restrictedVariable(const std::string_view variable) {
    constexpr auto restricted = std::to_array<std::string_view>({
        "CODEX_EXEC_SERVER_NOISE_AUTH_TOKEN",
        "NODE_REPL_AUTH_TOKEN",
        "CODEX_GUARDIAN_DECISIONS_API_KEY",
        "OPENAI_FEDERATION_RULE_ID",
        "OPENAI_IDENTITY_TOKEN_FILE",
        "OPENAI_IDENTITY_TOKEN_SOURCE",
        "OPENAI_SPIFFE_AUDIENCE",
        "OPENAI_SPIFFE_ID",
        "OPENAI_WORKLOAD_IDENTITY_CONTEXT",
    });
    const auto key = variable.substr(0, variable.find('='));
    return std::ranges::any_of(restricted, [key](auto name) { return name == key; });
}

}  // namespace

std::expected<BashCommandResult, std::string> runHookCommand(const std::string& command, const std::string_view input,
                                                             const std::size_t timeout_seconds,
                                                             const std::stop_token stop_token) {
    try {
        const char* shell = std::getenv("SHELL");
        if (shell == nullptr || *shell == '\0') shell = "/bin/sh";
        std::vector<char*> environment;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): environ is a null-terminated C array.
        for (char** entry = environ; *entry != nullptr; ++entry) {
            if (!restrictedVariable(*entry)) environment.push_back(*entry);
        }
        environment.push_back(nullptr);
        return runProcess({shell, "-lc", command}, stop_token,
                          std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds), environment.data(),
                          input);
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::expected<BashCommandResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                         std::string variable, const std::stop_token stop_token) {
    try {
        // getenv() returns the first match, so the variable goes first.
        std::vector<char*> environment{variable.data()};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): environ is a null-terminated C array.
        for (char** entry = environ; *entry != nullptr; ++entry) environment.push_back(*entry);
        environment.push_back(nullptr);
        BashCommandResult result = runProcess(arguments, stop_token, std::nullopt, environment.data());
        if (stop_token.stop_requested()) {
            return std::unexpected("Command interrupted");
        }
        return result;
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

namespace builtin {
namespace {

Result executeBash(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto command = arguments.string("command");
    if (!command) {
        return std::unexpected(command.error());
    }
    auto in_background = arguments.boolean("background", false);
    if (!in_background) return std::unexpected(in_background.error());
    if (*in_background) {
        try {
            const BackgroundCommand started = background().start(*command, stop_token);
            std::string output = concat({"{\"pid\":", std::to_string(started.pid), ",\"output_file\":"});
            json::appendString(output, started.output);
            return ToolResult{.output = output + '}', .edit = {}};
        } catch (const std::exception& error) {
            return std::unexpected(error.what());
        }
    }
    auto result = bash(*command, stop_token);
    if (!result) {
        return std::unexpected(result.error());
    }

    std::string output = "{\"stdout\":";
    json::appendString(output, result->output);
    output += ",\"stderr\":";
    json::appendString(output, result->errors);
    output += ",\"exit_code\":" + std::to_string(result->error_code) + '}';
    return ToolResult{.output = std::move(output), .edit = {}};
}

}  // namespace

constexpr Definition bash_tool{
    .description =
        "Run a shell command in the user's login-shell environment and return JSON containing stdout, stderr, and "
        "exit_code. For a server, a watcher or anything that may take minutes, set background: the call returns at "
        "once with the pid and the output_file to read. A message tells you when the command ends, even after your "
        "turn, so never poll: do other work or end your turn. To wait for something, run a loop that exits when it "
        "happens, such as `until CHECK; do sleep 30; done`; to look again later, run `sleep SECONDS`. `kill PID` stops "
        "the command.",
    .parameters =
        R"({"type":"object","properties":{"command":{"type":"string"},"background":{"type":"boolean","default":false}},"required":["command"],"additionalProperties":false})",
    .execute = executeBash,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
