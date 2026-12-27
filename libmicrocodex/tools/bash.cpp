// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <poll.h>  // IWYU pragma: keep

#include <array>
#include <expected>
#include <stop_token>
#include <string>

#include "libmicrocodex/command_execution/user_shell.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"
#include "libmicrocodex/tools/registration.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::builtin {

namespace {

constexpr std::array bash_parameters{text("command"), optionalFlag("background")};

std::expected<std::string, std::string> runCommand(const std::string& command, const bool in_background,
                                                   const std::stop_token stop_token, ToolConnection& connection) {
    if (in_background) {
        TRY(started, connection.background.start(command, stop_token));
        return json::object(R"({"pid":$,"output_file":$})", started.pid, started.output);
    }
    TRY(result, runShellCommand(command, stop_token));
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

}  // namespace microcodex::builtin

MICROCODEX_SIZE_END
