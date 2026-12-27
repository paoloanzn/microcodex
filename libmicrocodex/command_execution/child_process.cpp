// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/command_execution/child_process.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): glibc also declares WIFEXITED here.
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
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef __linux__
#include <mutex>
#endif

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

// glibc declares it in <unistd.h>, macOS in no header. It is the C runtime's
// own variable, so it cannot be const.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace microcodex {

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

namespace {

using Clock = std::chrono::steady_clock;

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
    ProcessResult result{};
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

}  // namespace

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

std::expected<ProcessResult, std::string> runProcess(const std::vector<std::string>& arguments,
                                                     const std::stop_token stop_token, const ProcessOptions& options) {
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

std::expected<ProcessResult, std::string> runToEnd(const std::vector<std::string>& arguments,
                                                   const std::stop_token stop_token, const ProcessOptions& options) {
    auto result = runProcess(arguments, stop_token, options);
    if (result && stop_token.stop_requested()) return std::unexpected("Command interrupted");
    return result;
}

std::vector<char*> programEnvironment(const std::span<std::string> variables,
                                      const std::span<const std::string_view> left_out) {
    std::vector<char*> environment;
    for (std::string& variable : variables) environment.push_back(variable.data());
    // A program may use either of two entries with one name.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): environ is a null-terminated C array.
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string_view inherited = *entry;
        const std::string_view name = inherited.substr(0, inherited.find('=') + 1);
        if (std::ranges::any_of(variables, [name](const std::string& set) { return set.starts_with(name); })) continue;
        if (std::ranges::find(left_out, inherited.substr(0, inherited.find('='))) == left_out.end()) {
            environment.push_back(*entry);
        }
    }
    environment.push_back(nullptr);
    return environment;
}

std::expected<ProcessResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                     const std::stop_token stop_token,
                                                     const std::span<std::string> variables,
                                                     const std::size_t timeout_seconds) {
    std::vector<char*> environment = programEnvironment(variables);
    ProcessOptions options{.environment = environment.data()};
    if (timeout_seconds != 0) options.deadline = Clock::now() + std::chrono::seconds(timeout_seconds);
    return runToEnd(arguments, stop_token, options);
}

}  // namespace microcodex

MICROCODEX_SIZE_END
