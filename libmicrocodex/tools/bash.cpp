// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/bash.h"

#include <fcntl.h>
#include <poll.h>    // IWYU pragma: keep
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkostemp here.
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
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "libmicrocodex/concat.h"
#include "libmicrocodex/io.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size-policy.h"
#include "libmicrocodex/tools/bash-safety.h"
#include "libmicrocodex/tools/builtin-tool.h"

MICROCODEX_SIZE_BEGIN

// glibc declares it in <unistd.h>, macOS in no header. It is the C runtime's
// own variable, so it cannot be const.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace microcodex {

namespace {

using Clock = std::chrono::steady_clock;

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

int reap(const pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
    return status;
}

void killAndReap(const pid_t pid) {
    signalProcess(pid, SIGKILL);
    reap(pid);
}

// The two ends of a connection to a child process. Commands start in parallel,
// and one that inherits another's pipe keeps it open for as long as it runs,
// so every end closes on exec.
struct Channel {
    io::File ours;
    io::File child;
};

#ifndef __linux__
// macOS cannot create a pipe that closes on exec, only change it afterwards. A
// process forked in between by another thread would keep the pipe open, and
// whoever reads it would wait for that process too. So this is held from the
// creation of a pipe to the change, and during fork().
std::mutex descriptor_mutex;
#endif

bool closesOnExec([[maybe_unused]] const int descriptor) {
#ifdef __linux__
    return true;  // both ends are created that way
#else
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl is variadic.
    return fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0;
#endif
}

// A pipe for one of the child's output streams. Returns false and sets errno
// when it cannot be created.
bool openOutput(Channel& channel) {
    std::array<int, 2> ends{-1, -1};
#ifdef __linux__
    if (pipe2(ends.data(), O_CLOEXEC) != 0) return false;
#else
    const std::scoped_lock lock(descriptor_mutex);
    if (pipe(ends.data()) != 0) return false;
#endif
    channel = {.ours = io::File::adopt(ends[0]), .child = io::File::adopt(ends[1])};
    return closesOnExec(ends[0]) && closesOnExec(ends[1]);
}

// A socket for the child's stdin, so that writing to a child that has closed
// it is an error instead of a SIGPIPE.
bool openInput(Channel& channel) {
    std::array<int, 2> ends{-1, -1};
#ifdef __linux__
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()) != 0) return false;
#else
    const std::scoped_lock lock(descriptor_mutex);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()) != 0) return false;
#endif
    channel = {.ours = io::File::adopt(ends[1]), .child = io::File::adopt(ends[0])};
#ifdef __APPLE__
    const int enable = 1;
    if (setsockopt(ends[1], SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof enable) != 0) return false;
#endif
    return closesOnExec(ends[0]) && closesOnExec(ends[1]);
}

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

// Runs in the forked child: redirects its streams and execs the command. Only
// async-signal-safe calls are allowed here. The descriptors it was given close
// on exec.
[[noreturn]] void execChild(std::vector<char*>& argv, const ProcessSetup& setup) {
    // A separate group lets interruption terminate the whole command
    // tree instead of leaving grandchildren running in the background.
    if (setup.background) {
        setsid();
    } else {
        setpgid(0, 0);
    }
    if (dup2(setup.output, STDOUT_FILENO) == -1 || dup2(setup.errors, STDERR_FILENO) == -1) _exit(126);
    // The forking thread may block signals (a headless run waits for them
    // with sigwait()), and the mask survives exec.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child runs a single thread.
    sigprocmask(SIG_SETMASK, &no_signals, nullptr);
    int input = setup.input;
    if (input == -1 && setup.environment != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
        input = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (input == -1) _exit(126);
    }
    if (input != -1 && dup2(input, STDIN_FILENO) == -1) _exit(126);
    if (setup.environment != nullptr) {
        // An ignored SIGINT survives exec, as in a background job; a stop
        // must still reach the program. Nothing can report a failure here.
        static_cast<void>(std::signal(SIGINT, SIG_DFL));
        static_cast<void>(std::signal(SIGTERM, SIG_DFL));
        // Replacing the pointer is a plain store, so unlike setenv() it is
        // safe here, and execvp() passes it on.
        environ = setup.environment;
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

// Everything the parent tracks while it waits for the child, feeds its stdin
// and drains its output.
struct ChildProcess {
    pid_t pid = -1;
    std::string_view unsent_input;
    BashCommandResult result{};
    io::File input;
    io::File output;
    io::File errors;
    bool hook = false;
    int status = 0;
    bool exited = false;
    bool sent_interrupt = false;
    bool sent_kill = false;
    bool timed_out = false;
    std::chrono::seconds interrupt_grace{1};  // three for a program, which stops its own commands first
    Clock::time_point interrupt_time;
};

// Kills the child at the deadline, interrupts it on stop, and escalates an
// interrupt that has been ignored for its grace period.
void signalChild(ChildProcess& child, const std::stop_token& stop_token,
                 const std::optional<Clock::time_point>& deadline) {
    const auto now = Clock::now();
    const bool overdue = deadline && now >= *deadline;
    if (child.exited) {
        // A background descendant may still hold the output pipes open.
        if (child.hook && deadline && (stop_token.stop_requested() || overdue)) {
            kill(-child.pid, SIGKILL);
            for (io::File* stream : {&child.input, &child.output, &child.errors}) *stream = io::File();
            child.timed_out = true;
        }
        return;
    }
    if (overdue && !child.sent_kill) {
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
        child.timed_out = true;
    }
    if (stop_token.stop_requested() && !child.sent_interrupt) {
        signalProcess(child.pid, SIGINT);
        child.sent_interrupt = true;
        child.interrupt_time = now;
    }
    if (child.sent_interrupt && !child.sent_kill && now - child.interrupt_time >= child.interrupt_grace) {
        // SIGINT gives well-behaved commands time to clean up. SIGKILL
        // guarantees that interrupt() cannot wait forever otherwise.
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
    }
}

void readStream(const pollfd& ready, io::File& stream, std::string& destination, const std::span<char> buffer) {
    if ((ready.revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t count = ::read(stream.get(), buffer.data(), buffer.size());
        if (count > 0) {
            destination.append(buffer.data(), static_cast<std::size_t>(count));
        } else if (count == 0 || errno != EINTR) {
            stream = io::File();
        }
    }
    if ((ready.revents & (POLLERR | POLLNVAL)) != 0) stream = io::File();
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

// Send stdin incrementally while draining both output streams. A hook may
// exit without reading anything or write more than a pipe buffer first.
void sendInput(const pollfd& ready, ChildProcess& child) {
    if (ready.revents == 0) return;
#ifdef __APPLE__
    constexpr int flags = MSG_DONTWAIT;
#else
    constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#endif
    std::string_view& input = child.unsent_input;
    const auto count = send(child.input.get(), input.data(), input.size(), flags);
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (count > 0) input.remove_prefix(static_cast<std::size_t>(count));
    if (count <= 0 || input.empty()) {
        shutdown(child.input.get(), SHUT_WR);
        child.input = io::File();
    }
}

std::expected<void, std::string> reapChild(ChildProcess& child) {
    if (child.exited) return {};
    const pid_t ended = waitpid(child.pid, &child.status, WNOHANG);
    if (ended == -1 && errno != EINTR) return std::unexpected(io::systemError("waitpid failed"));
    child.exited = ended == child.pid;
    return {};
}

// Waits briefly for the child's streams and moves what is ready.
std::expected<void, std::string> exchangeData(ChildProcess& child) {
    // poll() skips closed streams. Without an open one this is a short
    // cancellable wait for a process that has closed its output.
    std::array<pollfd, 3> streams{{{.fd = child.input.get(), .events = POLLOUT, .revents = 0},
                                   {.fd = child.output.get(), .events = POLLIN, .revents = 0},
                                   {.fd = child.errors.get(), .events = POLLIN, .revents = 0}}};
    const bool any_open = child.input || child.output || child.errors;
    if (poll(streams.data(), streams.size(), any_open ? 100 : 50) == -1) {
        if (errno == EINTR) return {};
        std::string error = io::systemError("poll failed");
        if (!child.hook || !child.exited) killAndReap(child.pid);
        return std::unexpected(std::move(error));
    }
    std::array<char, 4096> buffer{};
    sendInput(streams[0], child);
    readStream(streams[1], child.output, child.result.output, buffer);
    readStream(streams[2], child.errors, child.result.errors, buffer);
    return {};
}

// Forks and execs a command. Returns -1 and sets errno when fork() fails.
// execvp() takes mutable strings, so this has its own copies.
pid_t startProcess(std::vector<std::string> arguments, const ProcessSetup& setup) {
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (std::string& argument : arguments) argv.push_back(argument.data());
    // execvp() requires a null-terminated argument vector.
    argv.push_back(nullptr);

#ifndef __linux__
    const std::scoped_lock lock(descriptor_mutex);
#endif
    const pid_t pid = fork();
    if (pid == 0) execChild(argv, setup);
    return pid;
}

struct ProcessOptions {
    std::optional<Clock::time_point> deadline;
    char** environment = nullptr;
    // Only a hook has any.
    std::string_view input;
};

std::expected<BashCommandResult, std::string> runProcess(const std::vector<std::string>& arguments,
                                                         const std::stop_token stop_token,
                                                         const ProcessOptions& options = {}) {
    if (stop_token.stop_requested()) return std::unexpected("Command interrupted");

    const bool hook = !options.input.empty();
    Channel stdin_channel;
    Channel stdout_channel;
    Channel stderr_channel;
    if (!openOutput(stdout_channel) || !openOutput(stderr_channel)) {
        return std::unexpected(io::systemError("pipe failed"));
    }
    if (hook && !openInput(stdin_channel)) return std::unexpected(io::systemError("socketpair failed"));
    const pid_t pid = startProcess(arguments, {.input = stdin_channel.child.get(),
                                               .output = stdout_channel.child.get(),
                                               .errors = stderr_channel.child.get(),
                                               .environment = options.environment});
    if (pid == -1) return std::unexpected(io::systemError("fork failed"));
    for (Channel* channel : {&stdin_channel, &stdout_channel, &stderr_channel}) channel->child = io::File();
    // The child also calls setpgid(); doing it in the parent closes the
    // short race before the child reaches that line. EACCES/ESRCH are safe
    // here because the child has either exec'd or already exited.
    setpgid(pid, pid);

    ChildProcess child{
        .pid = pid,
        .unsent_input = options.input,
        .input = std::move(stdin_channel.ours),
        .output = std::move(stdout_channel.ours),
        .errors = std::move(stderr_channel.ours),
        .hook = hook,
    };
    if (options.environment != nullptr && !hook) child.interrupt_grace = std::chrono::seconds(3);

    while (child.output || child.errors || !child.exited) {
        signalChild(child, stop_token, options.deadline);
        TRY_VOID(reapChild(child));
        TRY_VOID(exchangeData(child));
    }
    if (child.timed_out) return std::unexpected("Command timed out");
    child.result.error_code = exitCode(child.status);
    return std::move(child.result);
}

// The same for a caller that reports an interrupted command as an error.
std::expected<BashCommandResult, std::string> runToEnd(const std::vector<std::string>& arguments,
                                                       const std::stop_token stop_token,
                                                       const ProcessOptions& options = {}) {
    auto result = runProcess(arguments, stop_token, options);
    if (result && stop_token.stop_requested()) return std::unexpected("Command interrupted");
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

// Creates an empty private file in the user's temporary directory and sets
// `path` to it.
io::File temporaryFile(const std::string_view name, std::string& path) {
    std::error_code error;
    path = concat({std::filesystem::temp_directory_path(error).native(), "/microcodex-", name, ".XXXXXX"});
    return error ? io::File() : io::File::adopt(mkostemp(path.data(), O_CLOEXEC));
}

class UserShellContext {
public:
    explicit UserShellContext(const std::stop_token stop_token) {
        const std::string_view configured = io::environmentValue("SHELL");
        std::error_code error;
        shell_ = configured.empty() ? "/bin/sh" : configured;
        if (!std::filesystem::is_regular_file(shell_, error)) shell_ = "/bin/sh";

        std::string path;
        if (!temporaryFile("shell-snapshot", path)) return;
        // Run the login shell once to export its environment. Shell startup is
        // best-effort: on any failure commands run in the login shell, which
        // still sources its interactive rc file.
        const std::string script =
            concat({shellRcPrefix(shell_), "unset PWD OLDPWD; export -p > '", shellSingleQuote(path), "'"});
        const auto captured = runProcess({shell_.string(), "-lc", script}, stop_token,
                                         {.deadline = Clock::now() + std::chrono::seconds(10)});
        if (captured && captured->error_code == 0 && std::filesystem::file_size(path, error) != 0 && !error) {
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
        if (snapshot_.empty()) return {shell_.string(), "-lc", concat({shellRcPrefix(shell_), script})};
        return {shell_.string(), "-c",
                concat({"if . '", shellSingleQuote(snapshot_), "' >/dev/null 2>&1; then :; fi\n\n", script})};
    }

private:
    std::filesystem::path shell_;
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

// The commands started with background set that the model has not been told
// have ended. Each leads its own process group and writes to its own file, so
// no thread has to watch it. When MicroCodex exits, they are stopped and the
// files are removed.
class BackgroundCommands {
    using Command = BackgroundCommand;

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

    std::expected<Command, std::string> start(const std::string& text, const std::stop_token stop_token) {
        TRY(arguments, shellArguments(text, stop_token));
        std::string output;
        const io::File file = temporaryFile("output", output);
        if (!file) return std::unexpected(io::systemError("Could not create the output file"));
        const std::scoped_lock lock(mutex_);
        outputs_.push_back(output);
        const pid_t pid =
            startProcess(std::move(arguments), {.output = file.get(), .errors = file.get(), .background = true});
        if (pid == -1) return std::unexpected(io::systemError("fork failed"));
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
        const int status = reap(command->pid);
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

std::expected<BashCommandResult, std::string> bash(const std::string& cmd) { return bash(cmd, {}); }

std::expected<BashCommandResult, std::string> bash(const std::string& cmd, const std::stop_token stop_token) {
    TRY(arguments, shellArguments(cmd, stop_token));
    return runToEnd(arguments, stop_token);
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
    return std::ranges::find(restricted, key) != restricted.end();
}

// The environment of a program: ours, with `variables` replacing those of the
// same name. A program may use either of two entries with one name.
std::vector<char*> programEnvironment(const std::span<std::string> variables, const bool restricted) {
    std::vector<char*> environment;
    for (std::string& variable : variables) environment.push_back(variable.data());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): environ is a null-terminated C array.
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string_view inherited = *entry;
        const std::string_view name = inherited.substr(0, inherited.find('=') + 1);
        if (std::ranges::any_of(variables, [name](const std::string& set) { return set.starts_with(name); })) continue;
        if (!restricted || !restrictedVariable(inherited)) environment.push_back(*entry);
    }
    environment.push_back(nullptr);
    return environment;
}

}  // namespace

std::expected<BashCommandResult, std::string> runHookCommand(const std::string& command, const std::string_view input,
                                                             const std::size_t timeout_seconds,
                                                             const std::stop_token stop_token) {
    const std::string_view shell = io::environmentValue("SHELL");
    std::vector<char*> environment = programEnvironment({}, true);
    return runProcess({std::string(shell.empty() ? "/bin/sh" : shell), "-lc", command}, stop_token,
                      {.deadline = Clock::now() + std::chrono::seconds(timeout_seconds),
                       .environment = environment.data(),
                       .input = input});
}

std::expected<BashCommandResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                         const std::stop_token stop_token,
                                                         const std::span<std::string> variables,
                                                         const std::size_t timeout_seconds) {
    std::vector<char*> environment = programEnvironment(variables, false);
    ProcessOptions options{.environment = environment.data()};
    if (timeout_seconds != 0) options.deadline = Clock::now() + std::chrono::seconds(timeout_seconds);
    return runToEnd(arguments, stop_token, options);
}

namespace builtin {
namespace {

constexpr std::array bash_parameters{text("command"), optionalFlag("background")};

std::expected<std::string, std::string> runCommand(const std::string& command, const bool in_background,
                                                   const std::stop_token stop_token) {
    if (in_background) {
        TRY(started, background().start(command, stop_token));
        return json::object(R"({"pid":$,"output_file":$})", started.pid, started.output);
    }
    TRY(result, bash(command, stop_token));
    return json::object(R"({"stdout":$,"stderr":$,"exit_code":$})", result.output, result.errors, result.error_code);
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
    .parameters = schema<bash_parameters>,
    .execute = execute<runCommand, bash_parameters>,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
