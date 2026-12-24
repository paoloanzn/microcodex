# Architecture

This page describes how the MicroCodex sources fit together: which module owns
what, which threads run at the same time, and the rules the code follows
everywhere. Later pages zoom into single parts:
[turn lifecycle](turn-lifecycle.md), [conversation state](conversation-state.md),
[context compaction](context-compaction.md), [tools](tools.md) and the
[terminal UI](terminal-ui.md).

## What MicroCodex is

MicroCodex is a single C++23 executable. It supports OpenAI's Codex Responses
API and Anthropic's Messages API. It sends the conversation to the model, streams the reply,
runs the tool calls the model asks for on the local machine, and repeats until
the model answers without calling a tool. Everything else (the terminal UI,
saved conversations, login) is built around that loop.

The repository is flat: every `.cpp`/`.h` pair at the root is one module, and
the `Makefile` compiles all `*.cpp` files it finds. The only third-party code
is in `vendor/` as git submodules: [termbox2](https://github.com/termbox/termbox2)
for terminal drawing, [md4c](https://github.com/mity/md4c) for Markdown
parsing and [BearSSL](https://www.bearssl.org/) for TLS and SHA-256. HTTP is
microcodex's own small HTTP/1.1 client in `http.cpp`.

## Provider boundary

The provider is fixed for the lifetime of an `Agent`. The CLI chooses it before
loading credentials. `model-catalog` supplies provider defaults and context
limits. `oauth` shares the PKCE callback, file protection and refresh locking,
with separate token files and grant formats. `api.cpp` selects one of two
request encoders over a borrowed view of the same context. `response-stream.cpp`
selects the event decoder after common SSE framing. Only the tool envelope is
specialized at compile time. The executable contains one turn loop, one tool
executor and one retry policy, with no virtual provider interface.

OpenAI replays raw Responses items. Anthropic preserves native `tool_use`,
signed `thinking` and `redacted_thinking` alongside the shared text and tool
result records. When encoding Messages, `response-item.cpp` joins consecutive
blocks by role. This keeps parallel tool results together and leaves the UI,
compaction boundaries and conversation reader independent of the protocol.

## Modules

The modules form layers, and calls go mostly downward. The exceptions are
small: `agent.h` and `oauth.cpp` include `api.h` to fill in a
`AgentConfig`.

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
        api["api.cpp — Agent<br/>turn loop"]
        stream["response-stream.cpp<br/>SSE and retries"]
        batch["tool-execution.cpp<br/>parallel calls"]
        events["event-emitter.cpp"]
        compaction["context-compaction.cpp"]
        conversation["conversation.cpp<br/>JSONL file"]
        snapshot["workspace-snapshot.cpp<br/>git trees of the files"]
        items["response-item.cpp"]
        catalog["model-catalog.cpp"]
    end
    subgraph setup["Agent setup"]
        agent["agent.cpp<br/>tool set, config"]
        sysprompt["system-prompt.cpp"]
        skills["skills.cpp"]
    end
    subgraph tools["Tools"]
        tool["tool.h — ToolBase, Tool template"]
        impls["read · write · edit · glob · bash"]
        safety["bash-safety.cpp"]
    end
    subgraph infra["Infrastructure"]
        http["http.cpp — HTTP/1.1 on BearSSL"]
        json["json.cpp — scanner"]
        oauth["oauth.cpp"]
        render["markdown · styled-text<br/>shell-highlight · termbox"]
    end

    main --> ui & prompt & serve & agent & catalog & oauth & conversation & slash
    ui & serve --> session
    ui --> render
    session --> api & slash
    slash & prompt --> api
    agent --> sysprompt & skills & tool & impls
    api --> stream & batch
    stream --> http & events
    batch --> tool & events
    api --> events & compaction & conversation & items & tool & snapshot
    snapshot --> impls
    impls --> safety
    catalog --> http
    oauth --> http
    conversation & items & compaction --> json
```

| Module | Owns |
|---|---|
| `main.cpp` | Argument parsing, the `login`, `logout`, `list` and `show` subcommands, and building an `AgentConfig` from flags, saved credentials, the model catalog and environment variables. |
| `session.cpp`, `session.h` | `Session`: an interactive session without its screen, and `SessionView`, what a front end implements to show it. See [below](#one-session-several-front-ends). |
| `serve.cpp` | [`microcodex serve`](../reference/cli.md#serve): a `SessionView` that prints JSON lines, and the commands it reads. |
| `ui.cpp` | The terminal UI: a `SessionView` with a transcript, key routing and drawing. See [terminal UI](terminal-ui.md#state-events-and-a-reducer). |
| `composer.cpp` | UTF-8 editing, cursor movement, and bracketed paste. Only `Composer` edits the buffer and hidden paste contents. |
| `slash-command.h`, `slash-command.cpp` | Public command and effect types, validation, parsing, dispatch and completions. |
| `builtin-commands.cpp` | Built-in [slash commands](terminal-ui.md#slash-commands), their menu order and their effects. |
| `api.cpp`, `api.h` | `Agent`: request construction, conversation state, tool rounds, compaction and persistence. See [turn lifecycle](turn-lifecycle.md). |
| `response-stream.cpp` | HTTP attempts, server-sent event parsing, retry decisions and partial responses. |
| `tool-execution.cpp` | Batch validation, parallel execution, cancellation, timeouts and ordered tool outputs. |
| `event-emitter.cpp` | `AgentEventEmitter`, the one-way channel from `Agent` to whoever displays the turn. |
| `context-compaction.cpp` | `ContextCompactor`: the pure policy that decides what to summarize and builds the compacted context. See [context compaction](context-compaction.md). |
| `conversation.cpp` | `ConversationFile`: append-only JSONL storage, resume, forks and history paging. Also the list of saved conversations. See [conversation files](../reference/conversation-files.md). |
| `workspace-snapshot.cpp` | Workspace snapshots: the git trees that record the files before each turn, and restoring them for `/rewind` and `/fork`. See [workspace snapshots](conversation-state.md#workspace-snapshots). |
| `response-item.cpp` | Builds and inspects conversation items and groups them into Anthropic messages. |
| `model-catalog.cpp` | Fetches the OpenAI or Claude Code catalog, selects the latest enabled Opus for new Anthropic sessions and converts context windows into compaction limits. |
| `agent.cpp` | `makeCodingTools()` and `makeCodingAgentConfig()`: the seven built-in definitions, including the `agent` tool that starts sub-agents, `ask_user_question` for interactive sessions, and the instructions sent with every request. |
| `system-prompt.cpp`, `skills.cpp` | The base instructions, the catalog of `SKILL.md` files appended to them, and the `AGENTS.md` or `CLAUDE.md` loader. |
| `tool.h`, `tool.cpp` | The public tool interface. `builtin-tool.h` makes a built-in tool's JSON Schema and adapter from its list of parameters at compile time. See [tools](tools.md). |
| `read.cpp`, `write.cpp`, `edit.cpp`, `glob.cpp`, `bash.cpp`, `bash-safety.cpp`, `ask-user-question.cpp` | The built-in tools. See [built-in tools](../reference/built-in-tools.md). |
| `http.cpp` | `performHttpRequest()`: one synchronous HTTP/1.1 request over BearSSL TLS, with proxy support, streaming callbacks, timeouts and cancellation. |
| `io.h` | File reads and writes, a line reader and a stdout/stderr printer on POSIX calls, in place of the C++ streams, whose locale code is the largest part of a static executable. |
| `json.cpp` | A small JSON scanner, a reader for one object, and templates that write JSON. There is no JSON library; see [design rules](#design-rules). |
| `oauth.cpp` | Browser login, OpenAI device-code login, renewal, and separate `auth.json` and `anthropic.json` credential files. |
| `markdown.cpp`, `styled-text.cpp`, `shell-highlight.cpp`, `termbox.cpp` | Turning text into styled terminal rows, and the termbox2 input hooks for bracketed paste. |

## Startup

`main()` calls `run()` in `main.cpp`, which first tries the subcommands that do
not start an agent. Otherwise it builds a session in this order:

1. Parse `--provider`, `--model`, `--effort`, `--continue`, `resume ID` and the prompt words.
2. Resolve `list`, `show`, `resume` and `--continue` only in the selected
   provider's home (OpenAI by default). Check the saved provider before
   loading any history. For resume, restore the working directory and take
   the newest saved model unless `--model` was given.
3. Load `auth.json` for OpenAI (the default) or `anthropic.json` for Anthropic.
   Without credentials, suggest the matching `login` command.
4. Build the config with `makeCodingAgentConfig()`, then apply, in order:
   `MICROCODEX_EFFORT`, `MICROCODEX_API_ENDPOINT`, the model catalog's
   context limits, and the compaction and timeout variables. If discovery
   fails, warn and use the built-in Anthropic catalog or, for OpenAI, the
   built-in context limits.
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
`Agent` directly.

## Threads

`Agent` is synchronous: `sendUserMessage()` runs a whole turn and returns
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
| Main | the process | the front end, `Session`, and `Agent` only through its public methods: `initializeConversation()` and the history readers before the first turn, then `steer()`, `interrupt()`, `contextPercent()`, `resetConversation()`, `resumeConversation()`, `status()`, `setReasoningEffort()` and `shutdown()`. |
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

**History stays JSON.** OpenAI requests use `"store": false` and replay raw
items unchanged, including encrypted reasoning. Anthropic streams are
assembled into compact JSON blocks. The encoder groups them by role and
preserves thinking signatures across tool rounds and resume. See
[conversation state](conversation-state.md).

**No JSON library.** `json.cpp` scans JSON text and returns `std::string_view`
slices of the original buffer (`findJsonMember()`, `jsonArrayElements()`).
`json::Reader` reads the members of one object and keeps the first error. Code
that writes JSON fills in a template with `json::object()` or `json::append()`,
and the compiler checks the template. This fits the raw-item rule: items are
looked into, not rebuilt.

**Saved history is append-only.** A conversation file only grows. Compaction
writes a checkpoint record and leaves the turns it summarized on disk. See
[conversation files](../reference/conversation-files.md).

**Events go out, commands come in.** `Agent` reports progress through
`AgentEventEmitter` and never calls back into a front end. `Session` controls
the agent only through `Agent`'s public methods. Events are plain data
(`AgentEvent`), so a front end can copy them into its own queue.

**Bounded memory where it is cheap.** The system prompt is quoted directly
into the request from static text and the agent's skill catalog. The HTTP
client passes successful streams directly to the decoder and keeps up to
64 KiB for inference errors. Other limits apply to model catalogs (2 MiB),
OAuth responses (1 MiB), tool output sent to the model (64 KiB),
a conversation record (16 MiB), the UI transcript (512 KiB),
credential files, and `SKILL.md` files. Two buffers are not bounded: the text and
items of one streamed model reply, and the output of a `bash` command until it
exits. The limits are listed in the reference pages.
