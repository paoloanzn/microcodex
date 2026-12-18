# Architecture

This page describes how the MicroCodex sources fit together: which module owns
what, which threads run at the same time, and the rules the code follows
everywhere. Later pages zoom into single parts:
[turn lifecycle](turn-lifecycle.md), [conversation state](conversation-state.md),
[context compaction](context-compaction.md), [tools](tools.md) and the
[terminal UI](terminal-ui.md).

## What MicroCodex is

MicroCodex is a single C++23 executable. It is a client for the Codex
Responses API: it sends the conversation to the model, streams the reply,
runs the tool calls the model asks for on the local machine, and repeats until
the model answers without calling a tool. Everything else (the terminal UI,
saved conversations, login) is built around that loop.

The sources live in `src/`, one folder per layer. Every `.cpp`/`.h` pair in a
folder is one module, and the `Makefile` compiles all `src/*/*.cpp` files it
finds. Includes name a header by its path under `src/`, for example
`#include "agent/api.h"`. The only third-party code
is in `vendor/` as git submodules: [termbox2](https://github.com/termbox/termbox2)
for terminal drawing, [md4c](https://github.com/mity/md4c) for Markdown
parsing and [BearSSL](https://www.bearssl.org/) for TLS and SHA-256. HTTP is
microcodex's own small HTTP/1.1 client in `src/net/http.cpp`.

## Modules

The folders form layers, and includes only go downward:

| Folder | Holds | Includes from |
|---|---|---|
| `src/app/` | The entry point. | every other folder |
| `src/frontends/` | The interactive UI and slash commands. | `agent`, `tools`, `render`, `support` |
| `src/agent/` | The agent core and its setup. | `tools`, `net`, `support` |
| `src/tools/` | The tool interface and the built-in tools. | `support` |
| `src/net/` | HTTP and login. | `support` |
| `src/render/` | Styled terminal text. | nothing |
| `src/support/` | JSON and POSIX file I/O. | nothing |

Each module's header is its interface. A class that keeps state hides it in a
private `Impl` type defined in the `.cpp` (the Pimpl idiom), so a change to a
module's implementation edits only that module's `.cpp`. See
[design rules](#design-rules).

```mermaid
flowchart TB
    subgraph entry["src/app"]
        main["main.cpp<br/>CLI parsing, subcommands, config"]
    end
    subgraph frontends["src/frontends"]
        ui["ui.cpp<br/>interactive session"]
        slash["slash-command.cpp<br/>commands and effects"]
        prompt["runPrompt() in main.cpp<br/>one-shot prompt"]
        serve["runServe() in main.cpp<br/>JSON lines over stdio"]
    end
    subgraph core["src/agent: core"]
        api["api.cpp — CodexApi<br/>turn loop, SSE, tool execution"]
        events["event-emitter.cpp"]
        compaction["context-compaction.cpp"]
        conversation["conversation.cpp<br/>JSONL file"]
        items["response-item.cpp"]
        catalog["model-catalog.cpp"]
    end
    subgraph setup["src/agent: setup"]
        agent["agent.cpp<br/>tool set, config"]
        sysprompt["system-prompt.cpp"]
        skills["skills.cpp"]
    end
    subgraph tools["src/tools"]
        tool["tool.h — ToolBase, Tool template"]
        impls["read · write · edit · glob · bash"]
        safety["bash-safety.cpp"]
    end
    subgraph infra["src/net · src/render · src/support"]
        http["http.cpp — HTTP/1.1 on BearSSL"]
        json["json.cpp — scanner"]
        oauth["oauth.cpp"]
        render["markdown · styled-text<br/>shell-highlight · termbox"]
    end

    main --> ui & prompt & serve & agent & catalog & oauth & conversation & slash
    ui --> api & render & slash
    slash --> api
    prompt & serve --> api
    agent --> sysprompt & skills & tool & impls
    api --> events & compaction & conversation & items & tool & http
    impls --> safety
    catalog --> http
    oauth --> http
    conversation & items & compaction --> json
```

| Module | Owns |
|---|---|
| `src/app/main.cpp` | Argument parsing, the `login`, `logout`, `list` and `show` subcommands, and building a `CodexApiConfig` from flags, saved credentials, the model catalog and environment variables. |
| `src/frontends/ui.cpp` | The interactive session: the composer, the transcript, key handling and drawing, built as a state reducer. See [terminal UI](terminal-ui.md#state-events-and-a-reducer). |
| `src/frontends/slash-command.cpp` | The `SlashCommand` interface, the registry that parses and runs `/name arguments`, the effects commands return, and the built-in commands. See [slash commands](terminal-ui.md#slash-commands). |
| `src/agent/api.cpp`, `src/agent/api.h` | `CodexApi`, the stateful conversation. It builds requests, parses the event stream, runs tools, decides when to compact, and saves turns. See [turn lifecycle](turn-lifecycle.md). |
| `src/agent/event-emitter.cpp` | `CodexEventEmitter`, the one-way channel from `CodexApi` to whoever displays the turn. |
| `src/agent/context-compaction.cpp` | `ContextCompactor`: the pure policy that decides what to summarize and builds the compacted context. See [context compaction](context-compaction.md). |
| `src/agent/conversation.cpp` | `ConversationFile`: append-only JSONL storage, resume and history paging. See [conversation files](../reference/conversation-files.md). |
| `src/agent/response-item.cpp` | Builds and inspects Responses API items (messages, function calls, function call outputs). |
| `src/agent/model-catalog.cpp` | Fetches `/models` and turns a model's context window into compaction limits. |
| `src/agent/agent.cpp` | `makeCodingTools()` and `makeCodingAgentConfig()`: the six built-in tools, including the `agent` tool that starts sub-agents, `ask_user_question` for the interactive UI, and the instructions sent with every request. |
| `src/agent/system-prompt.cpp`, `src/agent/skills.cpp` | The base instructions, the catalog of `SKILL.md` files appended to them, and the global `AGENTS.md` loader. |
| `src/tools/tool.h`, `src/tools/tool.cpp` | The tool interface. See [tools](tools.md). |
| `src/tools/read.cpp`, `src/tools/write.cpp`, `src/tools/edit.cpp`, `src/tools/glob.cpp`, `src/tools/bash.cpp`, `src/tools/bash-safety.cpp`, `src/tools/ask-user-question.cpp` | The built-in tools. See [built-in tools](../reference/built-in-tools.md). |
| `src/net/http.cpp` | `performHttpRequest()`: one synchronous HTTP/1.1 request over BearSSL TLS, with proxy support, streaming callbacks, timeouts and cancellation. |
| `src/support/io.h` | File reads and writes, a line reader and a stdout/stderr printer on POSIX calls, in place of the C++ streams, whose locale code is the largest part of a static executable. |
| `src/support/json.cpp` | A small JSON scanner. There is no JSON library; see [design rules](#design-rules). |
| `src/net/oauth.cpp` | Browser and device-code login, and the `auth.json` credential file. |
| `src/render/markdown.cpp`, `src/render/styled-text.cpp`, `src/render/shell-highlight.cpp`, `src/render/termbox.cpp` | Turning text into styled terminal rows, and the termbox2 input hooks for bracketed paste. |

## Startup

`main()` first tries the subcommands that do not start an agent (`runCommand()`
in `src/app/main.cpp`). Otherwise `runAgent()` builds a session in this order:

1. Parse `--model`, `--effort`, `resume ID` and the prompt words.
2. For `resume`, read the conversation's metadata, take its model unless
   `--model` was given, and change to its saved working directory.
3. Load `auth.json`. Without credentials the command stops with
   `Not logged in. Run 'EXECUTABLE login' first.`, where `EXECUTABLE` is the
   path the binary was started with.
4. Build the config with `makeCodingAgentConfig()`, then apply, in order:
   `MICROCODEX_EFFORT`, `MICROCODEX_API_ENDPOINT`, the model catalog's
   context limits, and the compaction and timeout variables. A failed catalog
   request only prints a warning and keeps the built-in limits.
5. With a prompt, run one turn and print the answer (`runPrompt()`). With
   `serve`, serve the conversation as JSON lines (`runServe()`). Otherwise,
   build the slash command registry
   (`makeBuiltinSlashCommands()`) and start the interactive UI
   (`runInteractive()`).

The one-shot, serve and interactive paths use the same `CodexApi`. They only
differ in how they display events and take commands.

## Threads

`CodexApi` is synchronous: `sendUserMessage()` runs a whole turn and returns
when it ends. It owns no threads. The callers and the tool runner add the
concurrency:

```mermaid
sequenceDiagram
    participant Main as Main thread (UI loop)
    participant Turn as Turn worker
    participant Tools as Tool tasks
    participant Reaper as Reaper thread

    Main->>Turn: std::async(sendUserMessage)
    Turn->>Turn: stream model response
    Turn-->>Main: events via PendingEvents queue
    Turn->>Tools: one std::async per tool call
    Tools-->>Turn: results, in call order
    Note over Tools,Reaper: a call past its timeout that<br/>ignores its stop request
    Turn->>Reaper: hand off that call's future, drop its result
    Main->>Turn: interrupt() on Ctrl-C
    Turn-->>Main: future becomes ready
```

| Thread | Started by | Touches |
|---|---|---|
| Main | the process | `UiState`, the terminal, and `CodexApi` only through its public methods: `initializeConversation()` and the history readers before the first turn, then `interrupt()`, `resetConversation()`, `status()`, `setReasoningEffort()` and `shutdown()`. |
| Turn worker | `startTurn()` in `src/frontends/ui.cpp` | All `CodexApi` conversation state, for the whole turn. In one-shot mode the main thread does this itself. |
| Tool tasks | `CodexApi::executeToolCalls()` | A copy of the tool list and one call. Never `CodexApi` itself. |
| Reaper | `releaseTimedOutToolTask()` in `src/agent/api.cpp` | Only the abandoned future, which it waits on and drops. |

Two rules keep this safe:

- **One thread owns the conversation.** `turn_mutex_` only guards the
  "is a turn running" flag and the active stop source. The conversation
  arrays are never locked, because only the thread running the turn touches
  them. Methods that read or reset history refuse to run while a turn is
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

**Headers are interfaces.** A header declares only what other modules use. A
class with state holds a `std::unique_ptr<Impl>` and defines `Impl`, with its
fields and helper functions, in its `.cpp`. Types shared across modules live
with the interface that carries them: `EditResult` is in `src/tools/tool.h`
because every `ToolResult` and `CodexEvent` can hold one. So a change that
keeps a module's header the same edits no file outside that module. Value
types (`CodexApiConfig`, `CodexEvent`) and the `Tool` template keep their
fields in the header, since those fields are the interface.

**Response items stay raw JSON.** Requests are sent with `"store": false`, so
the server keeps no history and every request must replay the whole
conversation. MicroCodex therefore stores each item exactly as the server
sent it, as a `std::string` of JSON, and never re-serializes it. Reasoning
items, which carry encrypted content, survive unchanged this way. See
[conversation state](conversation-state.md).

**No JSON library.** `src/support/json.cpp` scans JSON text and returns `std::string_view`
slices of the original buffer (`findJsonMember()`, `jsonArrayElements()`).
Code that writes JSON appends to a string with `appendJsonString()`. This
fits the raw-item rule: items are looked into, not rebuilt.

**Saved history is append-only.** A conversation file only grows. Compaction
writes a checkpoint record and leaves the turns it summarized on disk. See
[conversation files](../reference/conversation-files.md).

**Events go out, commands come in.** `CodexApi` reports progress through
`CodexEventEmitter` and never calls back into the UI. The UI controls the
agent only through `CodexApi`'s public methods. Events are plain data
(`CodexEvent`), so a front end can copy them into its own queue.

**Bounded memory where it is cheap.** Most buffers that external input can
grow have a limit: tool output sent to the model (64 KiB), stored HTTP bodies
(64 KiB), a conversation record (16 MiB), the UI transcript (512 KiB),
`auth.json`, and `SKILL.md` files. Two buffers are not bounded: the text and
items of one streamed model reply, and the output of a `bash` command until it
exits. The limits are listed in the reference pages.
