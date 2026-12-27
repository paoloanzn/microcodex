// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef __APPLE__
#include <mach-o/dyld.h>

#include <cstdint>
#endif
#ifdef MICROCODEX_STATIC_RUNTIME
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <exception>
#include <new>
#endif

#include "app/serve.h"
#include "app/terminal/session_screen.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/microcodex.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {
namespace {

using Status = std::expected<void, std::string>;

// Frees an object of the library.
template <auto Free>
struct Delete {
    void operator()(auto* object) const { Free(object); }
};
using Config = std::unique_ptr<microcodex_config, Delete<microcodex_config_free>>;
using Login = std::unique_ptr<microcodex_login, Delete<microcodex_login_free>>;
using Agent = std::unique_ptr<microcodex_agent, Delete<microcodex_agent_free>>;
using Conversations = std::unique_ptr<microcodex_conversations, Delete<microcodex_conversations_free>>;

// Copies a string of the library and frees it.
std::string takeString(char* string) {
    std::string copy = string == nullptr ? "" : string;
    microcodex_string_free(string);
    return copy;
}

void printUsage(const std::string_view executable) {
    io::out() << "Usage:\n";
    for (const std::string_view arguments : {
             "login [--device-auth]",
             "logout",
             "--ui (macOS)",
             "list",
             "show ID",
             "[--model MODEL] [--effort EFFORT] [--fast] resume ID [PROMPT]",
             "[--model MODEL] [--effort EFFORT] [--fast] --continue [PROMPT]",
             "[--model MODEL] [--effort EFFORT] [--fast] serve [resume ID]",
             "[--model MODEL] [--effort EFFORT] [--fast]",
             "[--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT",
         }) {
        io::out() << "  " << executable << ' ' << arguments << '\n';
    }
    io::out() << "\nEffort values: " << microcodex_reasoning_efforts() << " (default: medium)\n"
              << "  MICROCODEX_EFFORT selects the effort when --effort is absent.\n"
              << "\nFast mode answers faster and can use more of your plan. Not every model has it.\n"
              << "  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.\n";
}

// The command line, read from the front.
class Arguments {
public:
    explicit Arguments(const std::span<char* const> words) : rest_(words) {}

    [[nodiscard]] std::size_t size() const { return rest_.size(); }
    // The next word, or an empty view at the end.
    std::string_view next() {
        if (rest_.empty()) return {};
        const std::string_view word = rest_.front();
        rest_ = rest_.subspan(1);
        return word;
    }
    // Moves past the next word when it is `word`.
    bool take(const std::string_view word) {
        if (rest_.empty() || rest_.front() != word) return false;
        next();
        return true;
    }

private:
    std::span<char* const> rest_;
};

struct AgentRequest {
    // What the options set, and later the environment.
    Config config{microcodex_config_new()};
    bool has_model = false;
    bool has_effort = false;
    bool fast = false;
    bool serve = false;
    // Empty for --continue, until prepareResume() finds the conversation.
    std::optional<std::string> resume_id;
    std::optional<std::string> prompt;
};

// `source` names where the effort came from in an error.
Status setEffort(const Config& config, const std::string& effort, const std::string_view source) {
    if (microcodex_config_set_reasoning_effort(config.get(), effort.c_str(), nullptr)) return {};
    const bool missing = effort.empty();
    return std::unexpected(
        concat({source, missing ? " requires an effort value" : ": unsupported reasoning effort '", effort,
                missing ? "" : "'", " (expected one of: ", microcodex_reasoning_efforts(), ")"}));
}

// The text that attaches an image to a prompt.
std::expected<std::string, std::string> attachedImage(const std::string& path, const unsigned number) {
    char* error = nullptr;
    char* image = microcodex_image(path.c_str(), number, &error);
    if (image == nullptr) return std::unexpected(takeString(error));
    return takeString(image);
}

std::expected<AgentRequest, std::string> parseAgentRequest(Arguments arguments) {
    AgentRequest request;
    std::string prompt;
    unsigned images = 0;
    for (;;) {
        if (arguments.take("--model")) {
            const std::string model(arguments.next());
            // An option-looking token is not a model name; --model is
            // still missing its value.
            if (model.empty() || model.starts_with("--")) return std::unexpected("--model requires a model name");
            microcodex_config_set_model(request.config.get(), model.c_str());
            request.has_model = true;
        } else if (arguments.take("--effort")) {
            TRY_VOID(setEffort(request.config, std::string(arguments.next()), "--effort"));
            request.has_effort = true;
        } else if (arguments.take("--fast")) {
            request.fast = true;
        } else if (arguments.take("--image") || arguments.take("-i")) {
            TRY(image, attachedImage(std::string(arguments.next()), ++images));
            prompt += image + ' ';
        } else if (arguments.take("--continue")) {
            request.resume_id.emplace();
        } else {
            break;
        }
    }

    request.serve = arguments.take("serve");
    if (arguments.take("resume")) {
        request.resume_id = arguments.next();
        if (request.resume_id->empty()) return std::unexpected("resume requires a conversation ID");
    }

    if (images != 0 && arguments.size() == 0) return std::unexpected("--image requires a prompt");
    while (arguments.size() != 0) {
        prompt += arguments.next();
        if (arguments.size() != 0) prompt += ' ';
    }
    if (request.serve && !prompt.empty()) return std::unexpected("serve does not take a prompt");
    if (!prompt.empty()) request.prompt = std::move(prompt);
    return request;
}

// The conversation `id`, all of them, or with `here` those of this directory.
std::expected<Conversations, std::string> findConversations(const std::optional<std::string>& id, const bool here) {
    char* error = nullptr;
    Conversations found(id ? microcodex_conversations_find(id->c_str(), &error)
                           : microcodex_conversations_list(here, &error));
    if (!found) return std::unexpected(takeString(error));
    return found;
}

Status listSavedConversations() {
    TRY(conversations, findConversations({}, false));
    for (const microcodex_conversation& saved : std::span(conversations->items, conversations->count)) {
        io::out() << saved.id << '\t' << saved.created_at << '\t' << saved.model << '\t' << saved.working_directory
                  << '\n';
    }
    return {};
}

Status showSavedConversation(const std::string_view id) {
    char* error = nullptr;
    const std::unique_ptr<microcodex_saved_items, Delete<microcodex_saved_items_free>> saved(
        microcodex_saved_items_read(std::string(id).c_str(), &error));
    if (!saved) return std::unexpected(takeString(error));
    for (const microcodex_saved_item& item : std::span(saved->items, saved->count)) {
        switch (item.type) {
            case MICROCODEX_SAVED_MESSAGE: io::out() << item.role; break;
            case MICROCODEX_SAVED_TOOL_CALL: io::out() << "tool " << item.tool_name; break;
            case MICROCODEX_SAVED_TOOL_OUTPUT: io::out() << "tool output " << item.call_id; break;
        }
        io::out() << ": " << item.text << '\n';
    }
    return {};
}

Status login(const bool with_code) {
    char* error = nullptr;
    const Login started(with_code ? microcodex_login_start_device(&error) : microcodex_login_start(&error));
    if (!started) return std::unexpected("Login failed: " + takeString(error));
    if (with_code) {
        io::out() << "Open this URL in your browser:\n"
                  << microcodex_login_url(started.get()) << "\n\n"
                  << "Enter this one-time code (expires in 15 minutes):\n"
                  << microcodex_login_code(started.get()) << "\n\n"
                  << "Continue only if you started this login in MicroCodex.\n"
                  << "Waiting for authorization...\n";
    } else {
        io::out() << "Open this URL to log in:\n"
                  << microcodex_login_url(started.get()) << "\n\n"
                  << "Waiting for the browser callback on port " << microcodex_login_port(started.get()) << "...\n"
                  << "On a remote machine? Run 'microcodex login --device-auth' instead.\n";
    }
    if (!microcodex_login_finish(started.get(), &error)) return std::unexpected("Login failed: " + takeString(error));
    io::out() << "Logged in.\n";
    return {};
}

Status logout() {
    char* error = nullptr;
    bool was_logged_in = false;
    if (!microcodex_logout(&was_logged_in, &error)) return std::unexpected("Logout failed: " + takeString(error));
    io::out() << (was_logged_in ? "Logged out.\n" : "Already logged out.\n");
    return {};
}

// Set when SIGHUP or SIGTERM asks the session to end. The main loop then
// returns normally, which stops the background commands. The commands would
// outlive a session that the signal killed.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): a signal handler can reach nothing else.
volatile std::sig_atomic_t end_requested = 0;

void watchEndRequests() {
    for (const int signal_number : {SIGHUP, SIGTERM}) {
        // A signal ignored on entry, as SIGHUP is under nohup, stays ignored.
        if (std::signal(signal_number, [](int /*signal*/) { end_requested = 1; }) == SIG_IGN) {
            static_cast<void>(std::signal(signal_number, SIG_IGN));
        }
    }
}

// Starts sub-agents and the macOS app with this build, skipping the launcher.
std::expected<std::string, std::string> executablePath() {
#ifdef __APPLE__
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        return std::unexpected("Could not find the MicroCodex executable");
    }
    path.resize(path.find('\0'));
    return path;
#else
    return "/proc/self/exe";
#endif
}

// Turns SIGINT, SIGTERM and SIGHUP during a headless turn into
// microcodex_agent_interrupt(), so the turn stops its tools and their commands before
// MicroCodex exits, instead of leaving them running. This is also how a parent
// agent stops a sub-agent. A second signal exits at once. A signal ignored on entry, as
// SIGINT is in a background job, stays ignored.
class HeadlessInterrupts {
public:
    // Must run before any other thread starts, so every thread blocks the
    // signals and only the watcher receives them.
    explicit HeadlessInterrupts(microcodex_agent* agent) {
        sigemptyset(&signals_);
        for (const int signal_number : {SIGINT, SIGTERM, SIGHUP}) {
            struct sigaction action {};
            if (sigaction(signal_number, nullptr, &action) == 0 && action.sa_handler != SIG_IGN) {
                sigaddset(&signals_, signal_number);
                wake_signal_ = signal_number;
            }
        }
        if (wake_signal_ == 0) return;
        pthread_sigmask(SIG_BLOCK, &signals_, nullptr);
        watcher_ = std::thread([this, agent] {
            for (bool interrupted = false;; interrupted = true) {
                int signal_number = 0;
                if (sigwait(&signals_, &signal_number) != 0 || done_) return;
                if (interrupted) std::_Exit(128 + signal_number);
                microcodex_agent_interrupt(agent);
            }
        });
    }

    ~HeadlessInterrupts() {
        if (!watcher_.joinable()) return;
        done_ = true;
        // Wakes sigwait(), which then sees done_. It must be a signal the
        // watcher waits for: macOS discards an ignored one even when blocked.
        pthread_kill(watcher_.native_handle(), wake_signal_);
        watcher_.join();
        pthread_sigmask(SIG_UNBLOCK, &signals_, nullptr);
    }

    HeadlessInterrupts(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts& operator=(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts(HeadlessInterrupts&&) = delete;
    HeadlessInterrupts& operator=(HeadlessInterrupts&&) = delete;

private:
    sigset_t signals_{};
    int wake_signal_ = 0;
    std::atomic<bool> done_{false};
    std::thread watcher_;
};

// Whether the agent tool of another MicroCodex started this process.
bool isSubAgent() {
    const std::string_view value = io::environmentValue("MICROCODEX_SUB_AGENT");
    return !value.empty() && value != "0";
}

// Prints what the turn says and does. `context` is a bool: whether it said anything.
void printEvent(void* context, const microcodex_event* event) {
    switch (event->type) {
        case MICROCODEX_EVENT_TEXT_DELTA:
            io::out() << std::string_view(event->text, event->text_length) << io::flush;
            *static_cast<bool*>(context) = true;
            break;
        case MICROCODEX_EVENT_HOOK: io::err() << "[hook] " << event->text << '\n'; break;
        case MICROCODEX_EVENT_TOOL_STARTED:
            io::err() << "\n[tool " << event->tool_name << "] " << event->text << '\n';
            break;
        case MICROCODEX_EVENT_TOOL_FINISHED:
            io::err() << "[tool " << event->tool_name << (event->succeeded ? " completed]" : " failed]") << ' '
                      << event->text << '\n';
            break;
        default: break;
    }
}

int runPrompt(const Config& config, const std::string& prompt) {
    microcodex_config_set_one_shot(config.get());
    bool received_text = false;
    char* error = nullptr;
    const Agent agent(microcodex_agent_new(config.get(), printEvent, &received_text, &error));
    char* answer = nullptr;
    if (agent) {
        const HeadlessInterrupts interrupts(agent.get());
        answer = microcodex_agent_send(agent.get(), prompt.c_str(), &error);
    }
    const bool answered = answer != nullptr;
    const std::string text = takeString(answer);
    if (answered) {
        if (!received_text) io::out() << text;
        if (received_text || !text.empty()) io::out() << '\n';
    } else {
        io::err() << "Agent failed: " << takeString(error) << '\n';
    }
    // A sub-agent's parent reads the ID from this last line of stderr.
    if (agent && isSubAgent()) {
        const std::string id = takeString(microcodex_agent_conversation_id(agent.get()));
        if (!id.empty()) io::err() << "[conversation " << id << "]\n";
    }
    return answered ? 0 : 1;
}

// A number from the environment, or nothing when the variable is unset or empty.
std::expected<std::optional<std::size_t>, std::string> sizeSetting(const char* name) {
    const std::string_view text = io::environmentValue(name);
    if (text.empty()) return std::nullopt;
    const std::optional<std::size_t> value = json::unsignedInteger<std::size_t>(text);
    if (!value) return std::unexpected(concat({name, " must be an unsigned integer"}));
    return value;
}

Status applyEnvironment(microcodex_config* config) {
    TRY(compact_at, sizeSetting("MICROCODEX_COMPACT_AT_TOKENS"));
    if (compact_at) microcodex_config_set_compact_at(config, *compact_at);
    TRY(window, sizeSetting("MICROCODEX_CONTEXT_WINDOW_TOKENS"));
    microcodex_config_set_context_window(config, window.value_or(0));
    TRY(retained, sizeSetting("MICROCODEX_RETAINED_CONTEXT_TOKENS"));
    if (retained) microcodex_config_set_retained_context(config, *retained);
    if (isSubAgent()) {
        // It works on its parent's files, which the parent's snapshot already holds.
        microcodex_config_set_sub_agent(config);
    } else if (io::environmentValue("MICROCODEX_WORKSPACE_SNAPSHOTS") != "0") {
        microcodex_config_save_snapshots(config);
    }
    TRY(tool_timeout, sizeSetting("MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS"));
    if (tool_timeout && !microcodex_config_set_tool_timeout(config, *tool_timeout, nullptr)) {
        return std::unexpected(
            "MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS must not exceed 31536000 (one year); use 0 to disable the "
            "timeout");
    }
    return {};
}

// For a resumed conversation, restore its newest model (unless --model was
// given) and its working directory.
Status prepareResume(AgentRequest& request) {
    if (!request.resume_id) return {};
    if (request.resume_id->empty()) {
        TRY(recent, findConversations({}, true));
        if (recent->count == 0) return std::unexpected("There is no conversation to continue in this directory");
        request.resume_id = recent->items->id;
    }
    TRY(resumed, findConversations(request.resume_id, false));
    if (!request.has_model) microcodex_config_set_model(request.config.get(), resumed->items->model);
    microcodex_config_resume(request.config.get(), request.resume_id->c_str());
    if (::chdir(resumed->items->working_directory) != 0) {
        return std::unexpected(io::systemError("Could not restore conversation working directory"));
    }
    return {};
}

// Completes the configuration from the environment and the server's models. When
// those are missing it only prints a warning.
Status configureAgent(const AgentRequest& request) {
    microcodex_config* const config = request.config.get();
    // A sub-agent never starts sub-agents of its own.
    const std::string sub_agent_program = isSubAgent() ? "" : executablePath().value_or("");
    microcodex_config_use_coding_tools(config, sub_agent_program.c_str());
    microcodex_config_save_conversations(config);
    // Validate the effort before any network attempt so a bad value fails
    // with its own clear error instead of following a models-API warning.
    // An explicit --effort flag wins over the environment.
    if (const char* effort = std::getenv("MICROCODEX_EFFORT"); effort != nullptr && !request.has_effort) {
        TRY_VOID(setEffort(request.config, effort, "MICROCODEX_EFFORT"));
    }
    const std::string_view fast = io::environmentValue("MICROCODEX_FAST");
    if (request.fast) {
        microcodex_config_set_fast_mode(config, true);
    } else if (!fast.empty()) {
        if (fast != "0" && fast != "1") return std::unexpected("MICROCODEX_FAST must be 1 or 0");
        microcodex_config_set_fast_mode(config, fast == "1");
    }
    // Keep transport selection at the executable boundary so black-box tests
    // can exercise the real CLI against a deterministic loopback server. The
    // default remains the production Codex endpoint.
    if (const char* endpoint = std::getenv("MICROCODEX_API_ENDPOINT"); endpoint != nullptr) {
        microcodex_config_set_endpoint(config, endpoint);
    }
    if (char* error = nullptr; !microcodex_config_load_models(config, &error)) {
        io::err() << "Warning: " << takeString(error) << ". Using built-in context limits.\n";
    }
    TRY_VOID(applyEnvironment(config));
    if (request.fast && !microcodex_config_uses_fast_mode(config)) {
        io::err() << "Warning: The models catalog has no fast mode for " << microcodex_config_model(config)
                  << ". Using standard speed.\n";
    }
    return {};
}

#ifdef __APPLE__
Status openMacApp() {
    const auto directory = io::environmentValue("MICROCODEX_APP_DIR");
    const auto user_directory = io::environmentValue("HOME");
    std::string applications(directory);
    if (directory.empty()) {
        applications = io::join(user_directory, "Applications");
        if (user_directory.empty() || !io::isDirectory(io::join(applications, "MicroCodex.app")))
            applications = "/Applications";
    }
    const std::string app = io::join(applications, "MicroCodex.app");
    if (!io::isDirectory(app)) {
        return std::unexpected("MicroCodex.app not found. Run the MicroCodex installer on macOS 15 or later.");
    }
    TRY(binary, executablePath());
    const std::string environment = "MICROCODEX_BIN=" + binary;
    ::execl("/usr/bin/open", "open", "--env", environment.c_str(), app.c_str(), nullptr);
    return std::unexpected("Could not start /usr/bin/open");
}
#endif

// Runs the command line and returns the exit status. An error is one line for
// the user.
std::expected<int, std::string> run(Arguments arguments, const std::string_view executable) {
    const auto done = [](const Status& status) -> std::expected<int, std::string> {
        TRY_VOID(status);
        return 0;
    };
    Arguments command = arguments;
    if (command.take("--help") || command.take("-h")) {
        printUsage(executable);
        return 0;
    }
    if (command.take("--ui")) {
        if (command.size() != 0) return std::unexpected("--ui takes no arguments");
#ifdef __APPLE__
        return done(openMacApp());
#else
        return std::unexpected("--ui requires macOS 15 or later");
#endif
    }
    if (command.take("login")) {
        if (command.size() == 0) return done(login(false));
        if (command.size() == 1 && command.take("--device-auth")) return done(login(true));
        printUsage(executable);
        return 1;
    }
    if (command.take("logout")) return done(logout());
    if (command.take("list")) return done(listSavedConversations());
    if (command.take("show")) {
        if (command.size() != 1) return std::unexpected("show requires one conversation ID");
        return done(showSavedConversation(command.next()));
    }

    auto request = parseAgentRequest(arguments);
    if (!request) {
        io::err() << request.error() << '\n';
        printUsage(executable);
        return 1;
    }
    TRY_VOID(prepareResume(*request));
    if (char* error = nullptr; !microcodex_logged_in(&error)) {
        if (error != nullptr) return std::unexpected("Could not load saved credentials: " + takeString(error));
        return std::unexpected(concat({"Not logged in. Run '", executable, " login' first."}));
    }

    TRY_VOID(configureAgent(*request));
    if (const std::optional<std::string>& prompt = request->prompt) return runPrompt(request->config, *prompt);
    watchEndRequests();
    if (request->serve) return runServe(request->config.get(), end_requested);
    return done(runInteractive(request->config.get(), end_requested));
}

}  // namespace
}  // namespace microcodex

int main(const int argc, char* argv[]) {
    const std::span<char* const> arguments(argv, static_cast<std::size_t>(argc));
    const std::string_view executable = arguments.empty() ? std::string_view("microcodex") : arguments.front();
    const auto status =
        microcodex::run(microcodex::Arguments(arguments.subspan(arguments.empty() ? 0 : 1)), executable);
    if (status) return *status;
    microcodex::io::err() << status.error() << '\n';
    return 1;
}

MICROCODEX_SIZE_END

#ifdef MICROCODEX_STATIC_RUNTIME
// Size, static build only: libc++abi's default terminate handler names the
// uncaught exception's type, which links its whole C++ demangler (about
// 90 KiB). Defining the handler variables and their setters here, as
// libc++abi's cxa_handlers.cpp does, keeps that object out of the link. An
// uncaught exception still prints its message and aborts.
namespace {

[[noreturn]] void terminateWithoutDemangling() noexcept {
    std::string message = "microcodex: terminating due to an uncaught exception";
    if (const std::exception_ptr exception = std::current_exception()) {
        try {
            std::rethrow_exception(exception);
        } catch (const std::exception& error) {
            message += std::string(": ") + error.what();
        } catch (...) {
            message += " of an unknown type";
        }
    }
    message += '\n';
    static_cast<void>(::write(STDERR_FILENO, message.data(), message.size()));
    std::abort();
}

}  // namespace

// NOLINTBEGIN: these names, types and definitions are libc++abi's ABI.
extern "C" {
void (*__cxa_terminate_handler)() = terminateWithoutDemangling;
void (*__cxa_unexpected_handler)() = terminateWithoutDemangling;
void (*__cxa_new_handler)() = nullptr;

// Size, static build only: musl's printf functions all end in vfprintf(), which
// takes 9 KiB, mostly for floating point. microcodex does not use them, but
// termbox2, for the path of a terminfo file, and the C++ runtime's error
// messages do. This one knows the conversions in those: %s, %c, %d, %u, %x and %%,
// without flags, width or precision, and the lengths l and z. It writes any other as it is.
int vfprintf(FILE* file, const char* format, va_list arguments) {
    std::size_t written = 0;
    const auto write = [&](const std::string_view text) { written += std::fwrite(text.data(), 1, text.size(), file); };
    std::string_view rest(format);
    while (!rest.empty()) {
        const std::size_t text_end = std::min(rest.find('%'), rest.size());
        write(rest.substr(0, text_end));
        rest.remove_prefix(text_end);
        const std::size_t type_at = rest.find_first_not_of("lz", 1);
        if (type_at == std::string_view::npos) break;
        const bool wide = type_at > 1;
        const char type = rest[type_at];
        std::array<char, 24> buffer{};
        const auto writeNumber = [&](const auto number, const int base) {
            write({buffer.data(), std::to_chars(buffer.begin(), buffer.end(), number, base).ptr});
        };
        if (type == 's') {
            write(va_arg(arguments, const char*));
        } else if (type == 'c') {
            buffer[0] = static_cast<char>(va_arg(arguments, int));
            write({buffer.data(), 1});
        } else if (type == 'd') {
            writeNumber(wide ? va_arg(arguments, long) : va_arg(arguments, int), 10);
        } else if (type == 'u' || type == 'x') {
            writeNumber(wide ? va_arg(arguments, unsigned long) : va_arg(arguments, unsigned), type == 'x' ? 16 : 10);
        } else {
            write(type == '%' ? "%" : rest.substr(0, type_at + 1));
        }
        rest.remove_prefix(type_at + 1);
    }
    return static_cast<int>(written);
}

// Size, static build only: musl's tables of all Unicode letters take 12 KiB, for
// classes such as [:alpha:] in glob patterns and hook matchers. microcodex keeps
// the C locale, where only ASCII characters are in a class.
struct CharacterClass {
    const char* name;
    int (*contains)(int);
};
constexpr std::array character_classes = std::to_array<CharacterClass>({{"alnum", isalnum},
                                                                        {"alpha", isalpha},
                                                                        {"blank", isblank},
                                                                        {"cntrl", iscntrl},
                                                                        {"digit", isdigit},
                                                                        {"graph", isgraph},
                                                                        {"lower", islower},
                                                                        {"print", isprint},
                                                                        {"punct", ispunct},
                                                                        {"space", isspace},
                                                                        {"upper", isupper},
                                                                        {"xdigit", isxdigit}});
// The number of a class, from 1, or 0 for an unknown name.
wctype_t wctype(const char* name) {
    for (std::size_t i = 0; i < character_classes.size(); ++i) {
        if (std::string_view(name) == character_classes[i].name) return i + 1;
    }
    return 0;
}
int iswctype(const wint_t character, const wctype_t type) {
    if (character > 0x7f || type == 0 || type > character_classes.size()) return 0;
    return character_classes[type - 1].contains(static_cast<int>(character));
}
}

namespace std {
terminate_handler set_terminate(const terminate_handler handler) noexcept {
    return __atomic_exchange_n(&__cxa_terminate_handler, handler != nullptr ? handler : terminateWithoutDemangling,
                               __ATOMIC_ACQ_REL);
}
new_handler set_new_handler(const new_handler handler) noexcept {
    return __atomic_exchange_n(&__cxa_new_handler, handler, __ATOMIC_ACQ_REL);
}
}  // namespace std
// NOLINTEND
#endif
