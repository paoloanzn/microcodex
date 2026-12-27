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
library, and the library never includes a file of the app. The `Makefile`
compiles all `*.cpp` files it finds in both. The only third-party code
is in `vendor/` as git submodules: [termbox2](https://github.com/termbox/termbox2)
for terminal drawing, [md4c](https://github.com/mity/md4c) for Markdown
parsing and [BearSSL](https://www.bearssl.org/) for TLS and SHA-256. HTTP is
microcodex's own small HTTP/1.1 client in `libmicrocodex/http.cpp`.

## Modules

The modules form layers, and calls go mostly downward. The exceptions are
small: `agent.h` and `oauth.cpp` include `api.h` to fill in a
`CodexApiConfig`, and `CodexApi` closes the background commands of its tools.

```mermaid
flowchart TB
    subgraph entry["Entry point"]
        main["main.cpp<br/>CLI parsing, subcommands, config"]
    end
    subgraph frontends["Front ends"]
        ui["ui.cpp<br/>terminal UI"]
        serve["serve.cpp<br/>JSON lines over stdio"]
        session["session.cpp<br/>what both have in common"]
        slash["slash-command.cpp · builtin-commands.cpp<br/>registry and commands"]
        prompt["runPrompt() in main.cpp<br/>one-shot prompt"]
    end
    subgraph core["Agent core"]
        api["api.cpp — CodexApi<br/>turn loop"]
        stream["response-stream.cpp<br/>SSE and retries"]
        batch["tool-execution.cpp<br/>parallel calls"]
        events["event-emitter.cpp"]
        compaction["context-compaction.cpp"]
        conversation["jsonl-file.cpp<br/>JSONL file"]
        snapshot["workspace-snapshot.cpp<br/>git trees of the files"]
        items["response-item.cpp"]
        catalog["model-catalog.cpp"]
    end
    subgraph setup["Agent setup"]
        agent["coding-tools.cpp<br/>tool set, config"]
        sysprompt["system-prompt.cpp"]
        skills["skills.cpp"]
    end
    subgraph tools["Tools"]
        tool["tool.h — ToolBase, Tool template"]
        impls["read · write · edit · glob · bash · sub-agent"]
        safety["bash-safety.cpp"]
    end
    subgraph infra["Infrastructure"]
        http["http.cpp — HTTP/1.1 on BearSSL"]
        json["json.cpp — scanner"]
        oauth["oauth.cpp"]
        render["markdown · styled-text<br/>shell-highlight · termbox"]
    end

    main --> ui & prompt & serve & agent & oauth & conversation & slash
    ui & serve --> session
    ui --> render
    session --> api & slash
    slash & prompt --> api
    agent --> sysprompt & skills & tool & impls
    api --> stream & batch
    stream --> http & events
    batch --> tool & events
    api --> events & compaction & conversation & items & tool & snapshot & catalog
    snapshot --> impls
    impls --> safety
    catalog --> http
    oauth --> http
    conversation & items & compaction --> json
```

| Module | Owns |
|---|---|
| `libmicrocodex/microcodex.h`, `c-api.cpp` | The C API of the library, on top of `CodexApi`. See [below](#libmicrocodex-in-other-applications). |
| `app/main.cpp` | Argument parsing, the `login`, `logout`, `list` and `show` subcommands, and building a `CodexApiConfig` from flags, saved credentials, the model catalog and environment variables. |
| `libmicrocodex/sessions/session.cpp`, `session.h` | `Session`: an interactive session without its screen, and `SessionView`, what a front end implements to show it. See [below](#one-session-several-front-ends). |
| `app/serve.cpp` | [`microcodex serve`](../reference/cli.md#serve): a `SessionView` that prints JSON lines, and the commands it reads. |
| `app/terminal/ui.cpp` | The terminal UI: a `SessionView` with a transcript, key routing and drawing. See [terminal UI](terminal-ui.md#state-events-and-a-reducer). |
| `app/terminal/composer.cpp` | UTF-8 editing, cursor movement, and bracketed paste. Only `Composer` edits the buffer and hidden paste contents. |
| `app/terminal/dictation.cpp` | `Dictation`: records from the microphone with the system's own programs and has the ChatGPT backend transcribe it. See [dictation](terminal-ui.md#dictation). |
| `libmicrocodex/sessions/slash-command.h`, `slash-command.cpp` | Public command and effect types, validation, parsing, dispatch and completions. |
| `libmicrocodex/sessions/builtin-commands.cpp` | Built-in [slash commands](terminal-ui.md#slash-commands), their menu order and their effects. |
| `libmicrocodex/turns/api.cpp`, `api.h` | `CodexApi`: request construction, conversation state, tool rounds, compaction and persistence. See [turn lifecycle](turn-lifecycle.md). |
| `libmicrocodex/turns/response-stream.cpp` | HTTP attempts, server-sent event parsing, retry decisions and partial responses. |
| `libmicrocodex/turns/tool-execution.cpp` | Batch validation, parallel execution, cancellation, timeouts and ordered tool outputs. |
| `libmicrocodex/turns/event-emitter.cpp` | `CodexEventEmitter`, the one-way channel from `CodexApi` to whoever displays the turn. |
| `libmicrocodex/turns/context-compaction.cpp` | The compaction thresholds, the messages that stay in a compacted context and the summary prompt, without I/O. See [context compaction](context-compaction.md). |
| `libmicrocodex/conversations/jsonl-file.cpp` | `ConversationFile`: append-only JSONL storage, resume, forks and history paging. Also the list of saved conversations. See [conversation files](../reference/conversation-files.md). |
| `libmicrocodex/conversations/workspace-snapshot.cpp` | Workspace snapshots: the git trees that record the files before each turn, and restoring them for `/rewind` and `/fork`. See [workspace snapshots](conversation-state.md#workspace-snapshots). |
| `libmicrocodex/turns/response-item.cpp` | Builds and inspects Responses API items (messages, function calls, function call outputs). |
| `libmicrocodex/turns/model-catalog.cpp` | Fetches `/models` (`loadModelCatalog()` in `api.cpp` renews the login for it) and turns a model's context window into compaction limits. |
| `libmicrocodex/tools/coding-tools.cpp`, `coding-tools.h` | `makeCodingTools()` and `makeCodingAgentConfig()`: the list of the seven built-in tools, and the instructions sent with every request. `ToolConnection`: what the tools of one agent share with it. |
| `libmicrocodex/instructions/system-prompt.cpp`, `skills.cpp` | The base instructions, the catalog of `SKILL.md` files appended to them, and the `AGENTS.md` loader. |
| `libmicrocodex/tools/tool.h`, `tool.cpp` | The public tool interface. `builtin-tool.h` makes a built-in tool's JSON Schema and adapter from its list of parameters at compile time. See [tools](tools.md). |
| `libmicrocodex/tools/read.cpp`, `write.cpp`, `edit.cpp`, `glob.cpp`, `bash.cpp`, `bash-safety.cpp`, `sub-agent.cpp`, `ask-user-question.cpp` | The built-in tools. See [built-in tools](../reference/built-in-tools.md). |
| `libmicrocodex/http.cpp` | `performHttpRequest()`: one synchronous HTTP/1.1 request over BearSSL TLS, with proxy support, streaming callbacks, timeouts and cancellation. |
| `libmicrocodex/io.h` | File reads and writes, a line reader and a stdout/stderr printer on POSIX calls, in place of the C++ streams, whose locale code is the largest part of a static executable. |
| `libmicrocodex/json.cpp` | A small JSON scanner, a reader for one object, and templates that write JSON. There is no JSON library; see [design rules](#design-rules). |
| `libmicrocodex/login/oauth.cpp` | Browser and device-code login, renewal of the access token, and the `auth.json` credential file. |
| `app/terminal/markdown.cpp`, `styled-text.cpp`, `shell-highlight.cpp`, `termbox.cpp` | Turning text into styled terminal rows, and the termbox2 input hooks for bracketed paste. |

## Startup

`main()` calls `run()` in `app/main.cpp`, which first tries the subcommands that do
not start an agent. Otherwise it builds a session in this order:

1. Parse `--model`, `--effort`, `--continue`, `resume ID` and the prompt words.
2. For `resume` and `--continue`, read the conversation's metadata, take its model unless
   `--model` was given, and change to its saved working directory.
3. Load `auth.json`. Without credentials the command stops with
   `Not logged in. Run 'EXECUTABLE login' first.`, where `EXECUTABLE` is the
   path the binary was started with.
4. Build the config with `makeCodingAgentConfig()`, then apply, in order:
   `MICROCODEX_EFFORT`, `MICROCODEX_API_ENDPOINT`, the model catalog's
   context limits, and the compaction and timeout variables. A failed catalog
   request only prints a warning and keeps the built-in limits.
5. With a prompt, run one turn and print the answer (`runPrompt()`).
   Otherwise, build the slash command registry
   (`makeBuiltinSlashCommands()`) and start `serve` (`runServe()`) or the
   terminal UI (`runInteractive()`).

## One session, several front ends

The terminal UI and `serve` have the same features because neither implements
them. `Session` owns the agent, the thread its turns run on, and what
messages, slash commands, pickers and answers do. A front end does two things:

- It calls `Session`: `send()`, `runCommand()`, `answer()` and `interrupt()`
  for the user, and `update()` over and over from its main loop.
- It implements `SessionView`, which `Session` calls with whatever the user
  should see: events, a picker, questions, or that `busy()` changed.

What is left in `ui.cpp` is keys, scrolling and drawing, and in `serve.cpp`
reading and writing JSON. A feature belongs in `Session` when a graphical
interface needs it too.

A one-shot prompt has no user to interact with, so `runPrompt()` uses
`CodexApi` directly.

## libmicrocodex in other applications

`make lib` builds the library without the app: `build/libmicrocodex.a` and
`build/libmicrocodex.so` (`.dylib` on macOS). There are two ways to use it:

- **C API** (`libmicrocodex/microcodex.h`), for any language that can call C.
  Its comments are its reference. An agent starts with no tools and saves
  nothing; the application adds its own tools, or turns on the coding tools.
  It wraps `CodexApi`, not `Session`.
- **C++ headers**, for C++23 with the static library: put the repository's root
  on the include path and include, for example,
  `libmicrocodex/tools/coding-tools.h`. The app is built this way, and `Session`
  gives a front end its slash commands and pickers. These headers change
  without notice.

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
`CodexApiConfig`; the `MICROCODEX_*` variables in the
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
    Turn-->>Main: SessionView.turnEvent()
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
| Session worker | `Session::start()` in `session.cpp` | Owns the turn, starts another with a [steering message](turn-lifecycle.md#steering) left unread, reports completion and is joined before reuse. In one-shot mode the main thread runs the turn itself. |
| Tool tasks | `ToolBatch::run()` in `tool-execution.cpp` | Each worker owns a call and a shared handle to its tool. It publishes only to its completion slot. After the timeout grace period the collector detaches a stuck worker and ignores its result. |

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

**Saved history is append-only.** A conversation file only grows. Compaction
writes a checkpoint record and leaves the compacted turns on disk. See
[conversation files](../reference/conversation-files.md).

**Events go out, commands come in.** `CodexApi` reports progress through
`CodexEventEmitter` and never calls back into a front end. `Session` controls
the agent only through `CodexApi`'s public methods. Events are plain data
(`CodexEvent`), so a front end can copy them into its own queue.

**Bounded memory where it is cheap.** Most buffers that external input can
grow have a limit: tool output sent to the model (64 KiB), stored HTTP bodies
(64 KiB), a conversation record (64 MiB), the UI transcript (512 KiB),
`auth.json`, and `SKILL.md` files. Two buffers are not bounded: the text and
items of one streamed model reply, and the output of a `bash` command until it
exits. The limits are listed in the reference pages.
