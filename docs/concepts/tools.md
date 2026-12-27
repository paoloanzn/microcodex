# Tools

A **tool** is a C++ function the model can ask MicroCodex to run. This page
follows one tool, `glob`, from the model's request to the function and back,
then explains how `CodexApi` runs calls. The seven built-in tools are described
in [built-in tools](../reference/built-in-tools.md). Writing a new one is
walked through in [adding a tool](../development/adding-a-tool.md).

## What the model sends

The model cannot run code. To use a tool, it puts a `function_call` item in
its reply: the tool's name, and the arguments as a JSON object encoded in a
string.

```json
{"type":"function_call","call_id":"call_1","name":"glob","arguments":"{\"pattern\":\"docs/development/*.md\"}"}
```

MicroCodex runs the tool and answers with a `function_call_output` item that
has the same `call_id` and the result as text:

```json
{"type":"function_call_output","call_id":"call_1","output":"docs/development/adding-a-tool.md\ndocs/development/ci-and-releases.md"}
```

The function that does the work knows nothing about either item. It is
ordinary C++, declared in `glob.h`:

```cpp
std::expected<std::string, std::string> glob(const std::string& pattern);
```

Everything in `declaration.h` exists to connect the two sides: to turn a name and a
JSON string into a call of this function, and its return value back into
text.

## A tool is three pieces

[`glob.cpp`](../../libmicrocodex/tools/glob.cpp) keeps the function, its parameters and its
definition together. [`registration.cpp`](../../libmicrocodex/tools/registration.cpp) registers this definition
under the wire name `glob`.

```cpp
constexpr std::array glob_parameters{text("pattern")};

constexpr Definition glob_tool{
    .description = "Expand a filesystem glob pattern and return matching paths separated by newlines.",
    .parameters = schema<glob_parameters>,
    .execute = execute<glob, glob_parameters>,
};
```

| Piece | Example | What it does |
|---|---|---|
| **Function** | `glob` | The work. It takes typed parameters and knows nothing about JSON. |
| **Parameters** | `glob_parameters` | The arguments, in the order the function takes them: the name and type of each, and whether the model may leave it out. |
| **Definition** | `glob_tool` | What the model is told about the tool, and how to run it. The name, description and schema are sent with every request, so the model knows the tool exists and how to call it. |

The list of parameters connects the function to the model. Two templates in
[`argument_schema.h`](../../libmicrocodex/tools/argument_schema.h) are made from it at compile time:

- `schema<glob_parameters>` is the JSON Schema text of the arguments, here
  `{"type":"object","properties":{"pattern":{"type":"string"}},"required":["pattern"],"additionalProperties":false}`.
- `execute<glob, glob_parameters>` is the **adapter**: a function that reads
  the arguments from JSON, calls `glob` with them, and turns what it returns
  into the output text.

The schema and the code that reads the arguments therefore cannot disagree,
and a function whose own parameters do not match the list does not compile.

Every adapter takes the same four steps: read the arguments, give up
if the call was stopped, call the function, and wrap its result. Any step can
fail with a message, and the model receives it as `Error: ` followed by the
message, such as `Error: No files matched pattern`.

## What `CodexApi` sees

`CodexApi` stores `std::shared_ptr<const ToolBase>`. `makeCodingTools()`
wraps each enabled definition in the same `BuiltinTool` class. This avoids
a separate virtual interface implementation and adapter wrapper for each
function signature. The public `Tool<T, S...>` template remains available
for custom tools.

`ToolBase` describes a tool from the outside: something with a name, a
definition, and a way to run a call given as JSON. `CodexApi` uses these four
members and nothing else:

| `CodexApi` needs to | `ToolBase` member | Built-in answer |
|---|---|---|
| find the tool a call names | `name()` | the name |
| tell the model about the tool | `toJsonString()` | the definition, as `{"type":"function","name":…,"description":…,"strict":false,"parameters":…}` |
| run a call | `executeJson(arguments, stop_token)` | the adapter, given a `ToolArguments` view |
| know how long a call may run | `timeout()` | an optional limit, the definition's `timeout` field (see [timeouts](#timeouts)) |

The function and its parameters stay in the tool module.
`CodexApi` never sees them, so adding a tool never changes `CodexApi`.

Put together, the `glob` call from the start of this page runs like this:

1. `CodexApi` finds the tool whose `name()` is `glob`.
2. It calls `executeJson()` with the string
   `{"pattern":"docs/development/*.md"}`, on a thread of its own.
3. `BuiltinTool` passes the arguments and stop token to the adapter,
   `execute<glob, glob_parameters>`.
4. The adapter reads `pattern` and calls
   `glob("docs/development/*.md")`.
5. The two paths come back as a `ToolResult`, and `CodexApi` sends its
   `output` to the model as the `function_call_output`.

## Details

### Reading arguments

The adapter reads the members of the arguments object with `ToolArguments`.
Each method returns the value, or a message the model can act on:

| Method | Returns | Member missing | Wrong type |
|---|---|---|---|
| `string(name)` | `std::string`, with JSON escapes decoded | `Missing JSON member 'NAME'` | `Expected a JSON string` |
| `optionalString(name)` | `std::string` | an empty string | `Expected a JSON string` |
| `size(name)` | `std::size_t` | `Missing JSON member 'NAME'` | `JSON member 'NAME' is not a non-negative integer` |
| `boolean(name)` | `bool` | `Missing JSON member 'NAME'` | `JSON member 'NAME' is not a boolean` |
| `boolean(name, default)` | `bool` | `default` | `JSON member 'NAME' is not a boolean` |

These checks matter because the definition sets `"strict":false`: the model
is not forced to follow the JSON Schema, so the adapter is what catches a
missing or mistyped argument. Only strings, integers and booleans can be
read, so a tool's arguments should be a flat object of those.

### What the model sees and what the UI shows

`executeJson()` returns a `ToolResult`:

```cpp
struct ToolResult {
    std::string output;                      // sent to the model
    std::shared_ptr<const EditResult> edit;  // shown in the UI only, may be null
};
```

The `edit` tool returns `"Edited <path>"` to the model and puts the diff in
`edit`. The diff is never added to the conversation history, so it costs no
context tokens. `edit` is the only tool that sets this field.

### Registration and cancellation

`builtin::Definition` requires a reference to the adapter, so a definition
without one fails to compile. The
registry checks nonempty, unique names at compile time. `makeCodingTools()`
filters definitions by `starts_sub_agents` and `interactive_only` before creating
the session's tool list.

`BuiltinTool::executeJson()` checks the stop token before and after the
adapter, and the adapter checks it once more before it calls the function. It
passes the token on to a function that takes one, for long-running work. The public `Tool<>` template retains its
optional adapter and reports `Tool 'NAME' has no JSON execution adapter`
when called without one.

## Running calls

When a reply contains function calls, `ToolBatch::run()` in `tool_batches.cpp` runs all
of them at the same time. It emits `ToolFinished` for each call as soon as
that call ends, not in the order of the batch. If the first call is slow and
the second is quick, the second is reported as soon as it is done, without
waiting for the first. The results it returns, and the outputs the model
receives, still keep the order the model made the calls.

```mermaid
sequenceDiagram
    participant Turn as Turn worker
    participant A as task: call 1
    participant B as task: call 2

    Turn->>A: std::jthread (own stop source, start time, timeout)
    Turn->>B: std::jthread (own stop source, start time, timeout)
    Note over Turn: sleep until a call finishes<br/>or the next deadline passes
    A-->>Turn: marks itself finished
    Turn-->>Turn: emit ToolFinished for call 1
    Note over B: still running at its deadline
    Turn->>B: request_stop()
    Note over Turn: sleep until B finishes<br/>or its 2 s grace period ends
    Turn-->>Turn: emit ToolFinished for call 2:<br/>"Error: Tool execution timed out after 120 seconds"
    Note over B: if still running, detach the worker<br/>and ignore its result
```

Before anything runs, the batch is checked: at most
`maximum_parallel_tool_calls` (32) calls, each with a non-empty, unique
`call_id` and a non-empty name. A batch that fails this check fails the turn.

Each `ToolTask` has a `std::jthread`, a handle to its stop source and an
optional deadline. `ToolStarted` is emitted as each task starts. A
`std::stop_callback` on the turn's stop token forwards an interruption to
every task.

Each worker writes its own slot in `ToolBatchProgress` and signals the
condition variable. The collector wakes on completion or at the earliest
deadline. It takes a snapshot of the finished flags under the lock, then
releases the lock before joining workers, requesting stops or emitting
events. Only the collector writes the output list, indexed by call position.

### What a call returns

Each call ends with one output string, and a call never fails the turn. Every
problem becomes an output that starts with `Error: `, so the model can see it
and try something else:

| Situation | Output |
|---|---|
| Success | The tool's output, cut to 64 KiB if longer. |
| Unknown tool name | `Error: Unknown tool 'NAME'` |
| The tool returned an error | `Error: ` followed by the message, such as `Error: Content not found`. |
| The tool threw an exception | `Error: Tool threw an exception: …` |
| The turn was interrupted | `Error: Tool execution interrupted` |
| The call ran too long | `Error: Tool execution timed out after N seconds` |

A tool can also return an image, in `ToolResult::image`. The output is then a
list with the text and the image, and the limit below is only for the text.

Output longer than `maximum_tool_output_bytes` (64 KiB) keeps its beginning
and end, with a marker in between:

```text
… first half …
... [tool output truncated from 250000 bytes] ...
… last half …
```

`ToolFinished` carries the output and the `succeeded` flag, which is `false`
for every row of the table except the first.

### Timeouts

Each call has a time limit. A tool whose `timeout()` returns a value uses that
value, and `0` means no limit, so only an interruption stops the call. Every
other tool, and an unknown tool name, uses `tool_execution_timeout_seconds`
(120 by default, `0` disables it). A tool's own value always wins over the
session's, so a long-running tool keeps its limit whatever
`MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS` is set to. Of the built-in tools,
only `agent` sets its own limit: `0`, because a sub-agent runs a whole turn
with its own tool limits.

The deadline counts from the call's own start, not from the moment the
collector notices it. If it counted from the collector, five stuck calls would
take five timeouts in total instead of one.

When a call is past its deadline, every other overdue call in the batch is
stopped at the same moment. They then share one 2-second grace period to
notice the stop and exit. `bash` notices it: it sends `SIGINT` to its process
group, then `SIGKILL` after one second.

If the grace period expires, the collector detaches that worker and reports
a timeout without reading its result. The worker may outlive the session,
so `runWorker()` takes an owned copy of the call, a shared pointer to the
selected tool, the output limit and shared completion storage. It never
receives a reference to the conversation, event emitter or UI.

## Safety

Tools run with the same permissions as the MicroCodex process, and nothing
is sandboxed. `bash` refuses a short denylist of destructive commands before
starting a shell (`denied_commands.cpp`). The denylist matches the command's text
and is not a security boundary. Beyond that, the only limits are the tools'
own rules, such as `write` refusing to replace an existing file. The patterns
are listed in [built-in tools](../reference/built-in-tools.md#bash).
