// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "bash.h"

#include <fcntl.h>
#include <poll.h>    // IWYU pragma: keep
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
constexpr nfds_t stream_count = 2;

void createPipes(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe) {
    if (pipe(stdout_pipe.data()) == -1) {
        throw std::runtime_error(systemError("pipe failed", errno));
    }
    if (pipe(stderr_pipe.data()) == -1) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        throw std::runtime_error(systemError("pipe failed", error_number));
    }
}

// Runs in the forked child: redirects output into the pipes and execs the
// command. Only async-signal-safe calls are allowed here. A program, run by
// runProgram(), comes with its complete environment.
[[noreturn]] void execChild(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe, std::vector<char*>& argv,
                            char** program_environment) {
    closeDescriptor(stdout_pipe[0]);
    closeDescriptor(stderr_pipe[0]);

    // A separate group lets interruption terminate the whole command
    // tree instead of leaving grandchildren running in the background.
    setpgid(0, 0);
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
    if (program_environment != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
        int null_input = open("/dev/null", O_RDONLY);
        if (null_input == -1 || dup2(null_input, STDIN_FILENO) == -1) _exit(126);
        closeDescriptor(null_input);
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
    pid_t pid = -1;
    std::array<pollfd, stream_count> descriptors{};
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
    if (child.exited) return;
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
        closeDescriptor(child.descriptors[0].fd);
        closeDescriptor(child.descriptors[1].fd);
        throw std::runtime_error(systemError("waitpid failed", error_number));
    }
}

// Waits briefly for output. Returns false when there is nothing to read yet.
bool waitForOutput(ChildProcess& child) {
    if (child.open_streams == 0) {
        // poll() with no live descriptors provides a short cancellable
        // wait while the process finishes after closing its streams.
        poll(nullptr, 0, 50);
        return false;
    }

    const int poll_result = poll(child.descriptors.data(), stream_count, 100);
    if (poll_result == -1) {
        if (errno == EINTR) {
            return false;
        }
        const int error_number = errno;
        closeDescriptor(child.descriptors[0].fd);
        closeDescriptor(child.descriptors[1].fd);
        killAndReap(child.pid);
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

microcodex::BashCommandResult runProcess(
    const std::vector<std::string>& arguments, const std::stop_token stop_token,
    const std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt,
    char** program_environment = nullptr) {
    if (stop_token.stop_requested()) {
        throw std::runtime_error("Command interrupted");
    }
    if (arguments.empty()) {
        throw std::invalid_argument("command must not be empty");
    }

    // execvp() takes mutable strings, so it gets its own copies.
    std::vector<std::string> writable_arguments = arguments;
    std::vector<char*> argv;
    argv.reserve(writable_arguments.size() + 1);
    for (std::string& argument : writable_arguments) {
        argv.push_back(argument.data());
    }
    // execvp() requires a null-terminated argument vector.
    argv.push_back(nullptr);

    PipeDescriptors stdout_pipe{-1, -1};
    PipeDescriptors stderr_pipe{-1, -1};
    createPipes(stdout_pipe, stderr_pipe);

    const pid_t pid = fork();
    if (pid == -1) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        closeDescriptor(stderr_pipe[0]);
        closeDescriptor(stderr_pipe[1]);
        throw std::runtime_error(systemError("fork failed", error_number));
    }
    if (pid == 0) {
        execChild(stdout_pipe, stderr_pipe, argv, program_environment);
    }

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
                         {.fd = stderr_pipe[0], .events = POLLIN, .revents = 0}}},
    };
    if (program_environment != nullptr) child.interrupt_grace = std::chrono::seconds(3);

    while (child.open_streams > 0 || !child.exited) {
        signalChild(child, stop_token, deadline);
        reapChild(child);
        if (!waitForOutput(child)) {
            continue;
        }
        readStream(child.descriptors[0], result.output, buffer, child.open_streams);
        readStream(child.descriptors[1], result.errors, buffer, child.open_streams);
    }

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

        std::string pattern =
            (std::filesystem::temp_directory_path(error) / "microcodex-shell-snapshot.XXXXXX").string();
        if (error) return;
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        const int descriptor = mkstemp(writable.data());
        if (descriptor == -1) return;
        close(descriptor);
        snapshot_ = writable.data();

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

// A hand-written matcher for the denied command patterns. It replaces five
// std::regex patterns (POSIX extended, case-insensitive) and keeps their
// semantics: a command word must start the input or follow whitespace or one
// of ;|&(), and a flag must follow whitespace within the same command segment
// and end the input or be followed by whitespace or ;|&.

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

std::optional<std::string_view> denialReason(const Denial denial) {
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
    return denialReason(denial);
}

}  // namespace

namespace microcodex {

std::expected<BashCommandResult, std::string> bash(const std::string& cmd) { return bash(cmd, {}); }

std::expected<BashCommandResult, std::string> bash(const std::string& cmd, const std::stop_token stop_token) {
    try {
        if (cmd.empty()) {
            return std::unexpected("command must not be empty");
        }
        // Block lexically recognized destructive commands before starting the user's shell,
        // for example: `rm -rf path`, `git reset --hard`, `git clean -fd`, or `mkfs.ext4 device`.
        if (const auto reason = deniedBashCommandReason(cmd)) {
            return std::unexpected("command denied: " + std::string(*reason));
        }
        BashCommandResult result = runProcess(userShellContext(stop_token).command(cmd), stop_token);
        if (stop_token.stop_requested()) {
            return std::unexpected("Command interrupted");
        }
        return result;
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
        "exit_code.",
    .parameters =
        R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"],"additionalProperties":false})",
    .execute = executeBash,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
