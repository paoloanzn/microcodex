# Adding a tool

This guide adds a tool named `file_size` that returns the size of a file in
bytes. Read [tools](../concepts/tools.md) first: a tool is
[three pieces](../concepts/tools.md#a-tool-is-three-pieces), a function, a
list of parameters and a definition. Steps 1 to 3 below write and register
them. Step 4 tests the tool against the mock server.

## Before you start

- A working build (`make`) and test run (`make test`). See
  [CONTRIBUTING.md](../../CONTRIBUTING.md#development-setup).
- Ruby, which the test suite's mock server needs.

A tool must follow these rules, because of how
[calls are run](../concepts/tools.md#running-calls):

- **It is thread-safe.** Calls run in parallel, so two calls of the same tool
  can run at once. Avoid mutable global state.
- **It stops when asked.** Long work should check the `std::stop_token` and
  return early. A tool that ignores it is detached after its timeout
  and grace period.
- **It reports failures as messages.** Return `std::unexpected("…")` with a
  sentence the model can act on. The model sees it as `Error: …`.
- **Its output is small.** Anything beyond 64 KiB is cut in the middle.

## 1. Write the function

A tool is an ordinary function that knows nothing about JSON. It returns the
text for the model, or an error. Put it in its own module in
`libmicrocodex/tools/`. The `Makefile` compiles every `*.cpp` file
there, so no build change is needed.

`file-size.h`:

```cpp
// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <string>

namespace microcodex {

// Returns the size of a regular file in bytes.
std::expected<std::string, std::string> fileSize(const std::string& path);

}  // namespace microcodex
```

`file-size.cpp`:

```cpp
// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/file-size.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

namespace microcodex {

std::expected<std::string, std::string> fileSize(const std::string& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::unexpected("Not a regular file");
    }
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return std::unexpected("Could not read file size: " + error.message());
    }
    return std::to_string(size);
}

}  // namespace microcodex
```

The `std::error_code` overloads keep `std::filesystem` from throwing. A
thrown exception would still be caught and reported, but as
`Tool threw an exception`, which tells the model less.

## 2. List the parameters and define the tool

Keep both beside `fileSize()` in `file-size.cpp`. Add `<array>` and
`"libmicrocodex/tools/builtin-tool.h"` to the includes. Declare
`extern const Definition file_size_tool;` beside the other definitions in
[`builtin-tool.h`](../../libmicrocodex/tools/builtin-tool.h) so the constant has external linkage.
Append this after the closing `microcodex` namespace in `file-size.cpp`:

```cpp
namespace microcodex::builtin {
namespace {

constexpr std::array file_size_parameters{text("path")};

}  // namespace

constexpr Definition file_size_tool{
    .description = "Return the size of a regular file in bytes.",
    .parameters = schema<file_size_parameters>,
    .execute = execute<fileSize, file_size_parameters>,
};

}  // namespace microcodex::builtin
```

The compiler does the rest: `schema<…>` is the JSON Schema of the list, and
`execute<…>` reads the arguments and calls `fileSize()` with them. If the
function's parameters do not match the list, the build fails.

## 3. Register the tool

Add one entry to `coding_tools` in [`coding-tools.cpp`](../../libmicrocodex/tools/coding-tools.cpp). The build
rejects an empty or duplicate name, even for an interactive-only tool.

```cpp
{.name = "file_size", .definition = builtin::file_size_tool},
```

These parts of the definition are what the model sees, so write them for the
model:

- the **name** it calls (unique, `snake_case` like the others);
- a **description** of what the tool does and how it fails;
- the **parameters**, in the order of the function's own: `text()` for a
  `std::string`, `count()` for a `std::size_t` and `optionalFlag()` for a
  `bool`. A text can have a description as its second argument.

The optional `.timeout` field gives the tool its own time limit, such as
`std::chrono::minutes(30)`, or `std::chrono::seconds(0)` for none. Leave it
out to use the session's limit, which is right for most tools. See
[timeouts](../concepts/tools.md#timeouts).

Every request now includes the new definition, and the model can call it.

## 4. Add a test

Tests run the real executable against `tests/mock-server.rb`, a scripted
Responses API server. See [tests/TESTS.md](../../tests/TESTS.md) for the
harness. A tool test needs a two-request **scenario**: the first reply calls
the tool, and the second checks that the tool's output came back.

In `tests/mock-server.rb`, add a reply that calls the tool, next to the other
`…_call_response` methods:

```ruby
def file_size_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_size", name: "file_size",
            arguments: JSON.generate(path: "five.txt")}},
    completed
  )
end
```

Then add the scenario in three places:

```ruby
# validate_scenario!: check the second request carries the real output
when "tool-file-size"
  validate_coding_tools!(payload)
  if request_number.positive?
    assert(payload.fetch("input").include?({"type" => "function_call_output",
                                            "call_id" => "call_size", "output" => "5"}),
           "second request did not contain the file size")
  end

# response_for: call the tool first, then answer
when "tool-file-size"
  [200, "OK", "text/event-stream",
   request_number.zero? ? file_size_call_response : message_response("The file has 5 bytes")]

# expected_requests: add "tool-file-size" to the list of two-request scenarios
```

Finally add a case to `tests/003-tool-loop.sh`. Expected stdout comes on
standard input and expected stderr on file descriptor 3:

```sh
printf 'hello' > "$TEST_PROJECT/five.txt"

expect_process "T3.11: file_size reports the size of a file" 0 \
    run_with_mock tool-file-size env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex How big is five.txt <<'STDOUT' 3<<'STDERR'
The file has 5 bytes
STDOUT

[tool file_size] {"path":"five.txt"}
[tool file_size completed] 5
STDERR
```

Run the file on its own:

```text
$ sh tests/run.sh tests/003-tool-loop.sh
…
ok 011 - T3.11: file_size reports the size of a file
11 tests, 0 failures
```

The case passes only if the whole loop works: the tool is advertised, the
model's call reaches the function, and the output is sent back in the next
request.

## 5. Check and document

Run the same checks as CI:

```shell
make WERROR=1
make test
make lint
make format-check
```

Then add the tool to [built-in tools](../reference/built-in-tools.md) with its
arguments, output and errors.

## Going further

`file_size` is the simplest kind of tool: one required argument, quick work,
one value back. Each built-in tool below shows how to handle one way a tool
can differ from it.

### Optional arguments

Use `optionalText()` or `optionalFlag()` in the list. `edit` does this for
`replace_all`:

```cpp
constexpr std::array edit_parameters{text("path"), text("old_content"), text("new_content"),
                                     optionalFlag("replace_all")};
```

The function receives an empty string or `false` when the model leaves the
argument out, as `agent` uses for `agent_id`.

### Long-running work

A stopped call never reaches `fileSize()`: `execute<…>` checks the stop token
before it calls the function, which is enough for quick work. A function that
can run for a long time takes a `std::stop_token` as its last parameter, and
watches it while it works. It is not in the list, and `execute<…>` passes it
on. `bash` does this:

```cpp
std::expected<std::string, std::string> runCommand(const std::string& command, bool in_background,
                                                   std::stop_token stop_token);
```

When the token is stopped, `bash` interrupts the command and returns. A tool that
needs more time than the session's limit (120 seconds by default) also passes
its own limit in `.timeout`, as `agent` does; see
[timeouts](../concepts/tools.md#timeouts).

### Structured output

A result with several parts goes back as one JSON object, with its members
described in the tool's description. `bash` returns `stdout`, `stderr` and
`exit_code` this way, built with `json::object()` from `json.h`. Each `$` in
its template stands for one value, quoted and escaped when it is a string, and
the compiler checks the template:

```cpp
return json::object(R"({"stdout":$,"stderr":$,"exit_code":$})", result.output, result.errors, result.error_code);
```

### Tools that need session state

A timed-out worker can outlive the session. Do not retain references to
`CodexApi`, the UI or the event emitter in a new tool. Prefer explicit input
or immutable owned data. A function that takes a `ToolConnection&` after the
`std::stop_token` gets what the built-in tools of one agent share with it
(`coding-tools.h`). `bash` keeps its background commands there. `agent` reads
the parent's model and effort through it. Its own timeout is disabled, so the
session waits for it even after an interruption. Never keep session state in a
global: a process can have several agents.

### Tools for interactive sessions only

`makeCodingTools()` adds some tools only when `interactive` is
true, which `main.cpp` sets for the terminal UI and `serve` and not for
one-shot prompts. `ask_user_question` is one: it needs a user to answer. Set
`.interactive_only = true` in its definition. Set
`.starts_sub_agents = true` for a tool that needs
`ToolConnection::sub_agent_program`, as `agent` does. Sub-agents have none, so
they do not receive it.

### Custom output in the UI

The UI shows a tool's output as plain text. The `edit` tool is the one
exception: it also sets `ToolResult::edit`, which the UI draws as a diff. That
field is specific to edits. A tool that needs its own display should replace
it with a small generic type rather than add another tool-specific field, as
the note in `tool.h` says.
