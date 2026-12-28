# Architecture

This page describes how the MicroCodex sources fit together: which module owns
what, which threads run at the same time, and the rules the code follows
everywhere. Later pages zoom into single parts:
[turn lifecycle](turn-lifecycle.md), [conversation state](conversation-state.md),
[context compaction](context-compaction.md), [tools](tools.md) and the
[terminal UI](terminal-ui.md).

## What MicroCodex is

MicroCodex is a single C++23 executable on top of a library, libmicrocodex. It is a client for the Codex
Responses API: it sends the conversation to the model, streams the reply,
runs the tool calls the model asks for on the local machine, and repeats until
the model answers without calling a tool. Everything else (the terminal UI,
saved conversations, login) is built around that loop.

The sources are in two folders. `libmicrocodex/` is everything that other
applications can use too, with one folder for each feature. `app/` is the
`microcodex` program: its command line and front ends. The app uses the
library through `microcodex.h`, the same API that every other application has,
and the library never includes a file of the app. The `Makefile`
compiles all `*.cpp` files it finds in both. The only third-party code
is in `vendor/` as git submodules: [termbox2](https://github.com/termbox/termbox2)
for terminal drawing, [md4c](https://github.com/mity/md4c) for Markdown
parsing and [BearSSL](https://www.bearssl.org/) for TLS and SHA-256. HTTP is
microcodex's own small HTTP/1.1 client in `libmicrocodex/http.cpp`.

## Modules

Each folder of the library is one thing the program does, and each file in it
has one job. A folder only includes files of the folders before it in this
order, and the files next to the folders are for all of them:

```mermaid
flowchart TB
    subgraph app["app/"]
        main["main.cpp<br/>CLI parsing, subcommands, one-shot prompt"]
        terminal["terminal/<br/>terminal UI"]
        serve["serve.cpp<br/>JSON lines over stdio"]
    end
    subgraph library["libmicrocodex/"]
        capi["microcodex.h, c_api.cpp<br/>the API"]
        dictation["dictation/<br/>speech from the microphone"]
        sessions["sessions/<br/>sessions and slash commands"]
        turns["turns/<br/>CodexApi: the model and tool loop"]
        tools["tools/<br/>the built-in tools"]
        hooks["hooks/<br/>the user's own commands"]
        instructions["instructions/<br/>system prompt, skills, AGENTS.md"]
        requests["model_requests/<br/>requests and response streams"]
        conversations["conversations/<br/>saved history and file snapshots"]
        login["login/<br/>signing in, saved credentials"]
        commands["command_execution/<br/>child processes and the shell"]
        plain["http · json · files_and_output · text_encoding"]
    end

    main --> terminal & serve
    main & terminal & serve --> capi
    capi --> sessions & turns & dictation & login
    dictation --> login
    sessions --> turns
    turns --> tools & hooks & instructions & requests & conversations
    tools & hooks & conversations --> commands
    requests --> login
    login & requests & commands --> plain
```

| Folder | File | Owns |
|---|---|---|
| `command_execution/` | `child_process.cpp` | Starting a program, feeding it input, reading its output and ending it: `runProcess()`. |
| | `user_shell.cpp` | Commands in the user's shell with the user's environment: `runShellCommand()`, and `BackgroundCommands`. |
| | `denied_commands.cpp` | The commands that are refused before a shell starts. |
| `login/` | `oauth_sign_in.cpp` | Browser and device-code login. |
| | `saved_credentials.cpp` | The `auth.json` file, and renewing the access token in it. |
| `conversations/` | `history_items.cpp` | Builds and inspects Responses API items (messages, function calls, function call outputs). |
| | `jsonl_log.cpp` | `ConversationFile`: append-only JSONL storage, resume, forks and history paging. Also the list of saved conversations. See [conversation files](../reference/conversation-files.md). |
| | `workspace_snapshot.cpp` | The git trees that record the files before each turn, and restoring them for `/rewind` and `/fork`. See [workspace snapshots](conversation-state.md#workspace-snapshots). |
| `model_requests/` | `request_body.cpp` | The headers and the JSON body of a request. |
| | `response_stream.cpp` | HTTP attempts, server-sent event parsing, retry decisions and partial responses. |
| | `model_catalog.cpp` | Fetches `/models`, which has each model's context window and fast mode, and checks reasoning efforts. |
| `instructions/` | `system_prompt.cpp`, `skill_discovery.cpp`, `agents_md.cpp` | The base instructions, the catalog of `SKILL.md` files appended to them and the [skills a message calls](turn-lifecycle.md#called-skills), and the `AGENTS.md` loader. |
| `hooks/` | `discovery.cpp` | Reads the `hooks.json` files, remembers which hooks are trusted and finds the ones for an event. |
| | `execution.cpp` | `Hooks`: runs them and reads their decisions. |
| `tools/` | `declaration.cpp` | The public tool interface. See [tools](tools.md). |
| | `argument_schema.h` | Makes a built-in tool's JSON Schema and adapter from its list of parameters at compile time. |
| | `registration.cpp` | `makeCodingTools()`: the list of the seven built-in tools. `ToolConnection`: what the tools of one agent share with it. |
| | `read.cpp`, `write.cpp`, `edit.cpp`, `glob.cpp`, `bash.cpp`, `sub_agent.cpp`, `ask_user_question.cpp` | The built-in tools. See [built-in tools](../reference/built-in-tools.md). |
| `turns/` | `codex_api.cpp` | `CodexApi`: conversation state, turns and persistence. See [turn lifecycle](turn-lifecycle.md). |
| | `model_tool_loop.cpp` | `CodexApi`: the requests and tool calls inside a turn. |
| | `context_compaction.cpp` | `CodexApi`: when and how the context is compacted. See [context compaction](context-compaction.md). |
| | `tool_batches.cpp` | Batch validation, parallel execution, cancellation, timeouts and ordered tool outputs. |
| | `progress_events.cpp` | `CodexEventEmitter`, the one-way channel from `CodexApi` to whoever displays the turn. |
| | `coding_agent_setup.cpp` | `setUpCodingAgent()`: the instructions and tools of a coding agent. |
| `sessions/` | `interactive.cpp` | `Session`: an interactive session without its screen, and `SessionView`, which the API turns into events for a front end. See [below](#one-session-several-front-ends). |
| | `slash_commands.cpp` | The type of a command, validation, parsing and dispatch. |
| | `builtin_commands.cpp` | Built-in [slash commands](terminal-ui.md#slash-commands) and their menu order. |
| `dictation/` | `recording.cpp` | `Dictation`: records from the microphone with the system's own programs and has the ChatGPT backend transcribe it. See [dictation](terminal-ui.md#dictation). |
| `libmicrocodex/` | `microcodex.h`, `c_api.cpp` | The API of the library, on top of `CodexApi`, `Session` and the login. See [below](#libmicrocodex-in-other-applications). |
| | `http.cpp` | `performHttpRequest()`: one synchronous HTTP/1.1 request over BearSSL TLS, with proxy support, streaming callbacks, timeouts and cancellation. |
| | `json.cpp` | A small JSON scanner, a reader for one object, and templates that write JSON. There is no JSON library; see [design rules](#design-rules). |
| | `files_and_output.h` | Files, directories, a line reader and a stdout/stderr printer on POSIX calls. See [design rules](#design-rules). |
| | `join_and_trim.h`, `text_encoding.h`, `codex_home.h`, `error_return.h` | Joining and trimming text; Base64, hexadecimal, UTF-8 and UTC times; the path of `CODEX_HOME`; the `TRY` macros. |
| `app/` | `main.cpp` | Argument parsing, the `login`, `logout`, `list` and `show` subcommands, and building a `microcodex_config` from flags and environment variables. |
| | `serve.cpp` | [`microcodex serve`](../reference/cli.md#serve): prints a session's events as JSON lines, and reads its commands. |
| `app/terminal/` | `session_screen.cpp` | The terminal UI: a session's events, key routing and drawing. See [terminal UI](terminal-ui.md#state-events-and-a-reducer). |
| | `transcript.cpp`, `choice_lists.cpp` | The entries of the transcript, and the pickers, questions and command menu, as terminal rows. |
| | `composer.cpp` | UTF-8 editing, cursor movement, and bracketed paste. Only `Composer` edits the buffer and hidden paste contents. |
| | `path_mentions.cpp` | `PathMentions`: finds the files and folders for an `@` mention. See [path mentions](terminal-ui.md#path-mentions). |
| | `markdown.cpp`, `styled_text.cpp`, `shell_highlight.cpp`, `termbox.cpp` | Turning text into styled terminal rows, and the termbox2 input hooks for bracketed paste. |

Something new goes in the folder of the feature it belongs to. A
[tool](../development/adding-a-tool.md) or a
[slash command](../development/adding-a-slash-command.md) is one function and
one row in a table.

## Startup

`main()` calls `run()` in `app/main.cpp`, which first tries the subcommands that do
not start an agent. Otherwise it builds a session in this order:

1. Parse `--model`, `--effort`, `--fast`, `--continue`, `resume ID` and the prompt words.
2. For `resume` and `--continue`, read the conversation's metadata, take its model unless
   `--model` was given, and change to its saved working directory.
3. Load `auth.json`. Without credentials the command stops with
   `Not logged in. Run 'EXECUTABLE login' first.`, where `EXECUTABLE` is the
   path the binary was started with.
4. Turn on the coding tools and saved conversations, then apply, in order:
   `MICROCODEX_EFFORT`, `MICROCODEX_FAST`, `MICROCODEX_API_ENDPOINT`, the model catalog's
   context limits, and the compaction and timeout variables. A failed catalog
   request only prints a warning and keeps the built-in limits.
5. With a prompt, run one turn and print the answer (`runPrompt()`).
   Otherwise, start `serve` (`runServe()`) or the terminal UI
   (`runInteractive()`).

## One session, several front ends

The terminal UI and `serve` have the same features because neither implements
them. `Session` owns the agent, the thread its turns run on, and what
messages, slash commands, pickers and answers do. A front end has it as a
`microcodex_session`, and does two things:

- It calls the session: `microcodex_session_send()`, `_run_command()`,
  `_answer()` and `_interrupt()` for the user, and `_update()` over and over
  from its main loop.
- It passes two callbacks, which get whatever the user should see as events:
  text, a picker, questions, or that `microcodex_session_busy()` changed. One is
  for the events of a turn, which come from the thread that runs it.

What is left in `app/terminal/` is keys, scrolling and drawing, and in `serve.cpp`
reading and writing JSON. A feature belongs in `Session` when a graphical
interface needs it too.

A one-shot prompt has no user to interact with, so `runPrompt()` uses the
simpler `microcodex_agent`, which is `CodexApi` without a session.

## libmicrocodex in other applications

`make lib` builds the library without the app: `build/libmicrocodex.a` and
`build/libmicrocodex.so` (`.dylib` on macOS). Its API is
[`microcodex.h`](../../libmicrocodex/microcodex.h), for any language that can call
C, and the comments there are its reference.

It is the only way in, also for `app/`. So whatever `microcodex` can do, another
application can do too, and a feature is not finished before it is in that
header. `make lint` fails when a file of the app includes another part of the
library. The only exceptions are the small headers for text, JSON, files and
errors, such as `json.h`, which have nothing to do with the agent.

- A `microcodex_agent` answers one message at a time. It starts with no tools
  and saves nothing; the application adds its own tools, or turns on the coding
  tools.
- A `microcodex_session` is for a user who works with the agent, and has all of
  the terminal UI but its screen. See
  [above](#one-session-several-front-ends).

```c
#include <stdio.h>
#include "microcodex.h"

static void weather(void* context, microcodex_tool_call* call) {
    (void)context;
    microcodex_tool_call_succeed(call, "Sunny, 24 degrees");
}

int main(void) {
    char* error = NULL;
    microcodex_config* config = microcodex_config_new();
    microcodex_config_set_instructions(config, "You are a travel guide.");
    microcodex_config_add_tool(config, "weather", "The weather in a city.",
                               "{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}}}",
                               weather, NULL, &error);
    microcodex_agent* agent = microcodex_agent_new(config, NULL, NULL, &error);
    char* answer = agent ? microcodex_agent_send(agent, "What should I wear in Rome?", &error) : NULL;
    puts(answer ? answer : error);
    microcodex_string_free(answer);
    microcodex_string_free(error);
    microcodex_agent_free(agent);
    microcodex_config_free(config);
}
```

```shell
cc guide.c -Ilibmicrocodex build/libmicrocodex.a -lstdc++ -lm -pthread -o guide  # -lc++ on macOS
```

An application can have several agents at a time. Agents in one process share
its working directory, which the file tools, `bash` and saved conversations
use, its environment, and the saved login. The library reads settings from
its `microcodex_config`; the `MICROCODEX_*` variables in the
[command line reference](../reference/cli.md) are read by the app, except
`MICROCODEX_OAUTH_ISSUER`. The library installs no signal handlers: the app
does, so that a signal ends a session normally.

## Threads

`CodexApi` is synchronous: `sendUserMessage()` runs a whole turn and returns
when it ends. It owns no threads. The callers and the tool runner add the
concurrency:

```mermaid
sequenceDiagram
    participant Main as Main thread (front end)
    participant Turn as Session worker
    participant Tools as Tool tasks

    Main->>Turn: Session.send(message)
    Turn->>Turn: stream model response
    Turn-->>Main: on_turn_event callback
    Turn->>Tools: one jthread per tool call
    Tools-->>Turn: notify on each completion
    opt Call exceeds timeout and grace period
        Turn->>Turn: detach worker, report timeout
    end
    Turn->>Turn: append outputs in call order
    Turn-->>Main: ready to join and collect
```

| Thread | Started by | Touches |
|---|---|---|
| Main | the process | the front end, `Session`, and `CodexApi` only through its public methods: `initializeConversation()` and the history readers before the first turn, then `steer()`, `interrupt()`, `contextUsage()`, `resetConversation()`, `resumeConversation()`, `status()`, `setReasoningEffort()` and `shutdown()`. |
| Session worker | `Session::start()` in `interactive.cpp` | Owns the turn, starts another with a [steering message](turn-lifecycle.md#steering) left unread, reports completion and is joined before reuse. In one-shot mode the main thread runs the turn itself. |
| Tool tasks | `ToolBatch::run()` in `tool_batches.cpp` | Each worker owns a call and a shared handle to its tool. It publishes only to its completion slot. After the timeout grace period the collector detaches a stuck worker and ignores its result. |

Two rules keep this safe:

- **One thread owns the conversation.** `turn_mutex_` only guards the
  "is a turn running" flag, the active stop source and the queued steering
  message. The conversation arrays are never locked, because only the thread
  running the turn touches them. Methods that read or reset history refuse to run while a turn is
  active.
- **Cancellation is a `std::stop_token`.** `interrupt()` requests a stop on
  the turn's `std::stop_source`. The token reaches the HTTP client, which checks
  it at least every 100 ms and aborts the transfer, each tool task's own stop source, and the
  `bash` child process (which gets `SIGINT`, then `SIGKILL`).

## Design rules

These rules hold across the code base. Knowing them makes most functions
predictable.

**Errors are values.** Fallible functions return `std::expected<T, std::string>`,
and the string is a message a user can read. Exceptions are caught at every
boundary they must not cross: HTTP and md4c callbacks, tool tasks,
and the event emitter.

**Response items stay raw JSON.** Requests are sent with `"store": false`, so
the server keeps no history and every request must replay the whole
conversation. MicroCodex therefore stores each item exactly as the server
sent it, as a `std::string` of JSON, and never re-serializes it. Reasoning
items, which carry encrypted content, survive unchanged this way. See
[conversation state](conversation-state.md).

**No JSON library.** `json.cpp` scans JSON text and returns `std::string_view`
slices of the original buffer (`findJsonMember()`, `jsonArrayElements()`).
`json::Reader` reads the members of one object and keeps the first error. Code
that writes JSON fills in a template with `json::object()` or `json::append()`,
and the compiler checks the template. This fits the raw-item rule: items are
looked into, not rebuilt.

**Small code over large libraries.** The release executable must stay under
1 MiB, and some parts of the standard library cost more than what they are
used for here. The C++ streams bring the locale code and `std::filesystem`
takes over 20 KiB, so neither is linked: `files_and_output.h` has what the
sources need, on POSIX calls and with paths as plain strings.

**Saved history is append-only.** A conversation file only grows. Compaction
writes a checkpoint record and leaves the compacted turns on disk. See
[conversation files](../reference/conversation-files.md).

**Events go out, commands come in.** `CodexApi` reports progress through
`CodexEventEmitter` and never calls back into a front end. `Session` controls
the agent only through `CodexApi`'s public methods. Events are plain data
(`CodexEvent`, and `microcodex_event` in the API), so a front end can copy them
into its own queue.

**Bounded memory where it is cheap.** Most buffers that external input can
grow have a limit: tool output sent to the model (64 KiB), stored HTTP bodies
(64 KiB), a conversation record (64 MiB), the UI transcript (512 KiB),
`auth.json`, and `SKILL.md` files. Two buffers are not bounded: the text and
items of one streamed model reply, and the output of a `bash` command until it
exits. The limits are listed in the reference pages.
