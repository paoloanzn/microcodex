# Turn lifecycle

A **turn** starts with one user message and ends when the model answers
without calling a tool, or when something stops it. This page follows
`Agent::sendUserMessage()` in `api.cpp` through a turn. The data the turn
reads and writes is described in [conversation state](conversation-state.md).
How tools run is in [tools](tools.md).

## Rounds inside a turn

One turn usually takes several requests to the model. Each request is a
**sampling round**. When the model's reply contains function calls,
MicroCodex runs them, adds their outputs to the conversation, and sends the
whole conversation again so the model can see the results. The turn ends with
the first reply that has no function calls.

```mermaid
flowchart TD
    start(["sendUserMessage(text)"]) --> guard["mark turn running,<br/>install stop source"]
    guard --> c1["compact if needed"]
    c1 --> append["append user message,<br/>emit TurnStarted"]
    append --> c2["compact if needed"]
    c2 --> req["request(): stream one model reply,<br/>append its output items"]
    req -->|context window error, first time| force["forced compaction"] --> req
    req -->|no function calls| save["save turn to file,<br/>emit TurnCompleted"]
    req -->|function calls| limit{"more than 128<br/>tool rounds?"}
    limit -->|no| run["run calls in parallel,<br/>append their outputs"]
    run --> c3["compact if needed"] --> req
    limit -->|yes| fail(["turn ends early:<br/>see Ending a turn"])
    req -->|interrupt or other error| fail
    save --> done(["return AgentResponse"])
```

The checks marked "compact if needed" call `Agent::compactContext()`. It
returns at once unless the context is close to the model's limit; see
[context compaction](context-compaction.md).

## Starting a turn

`sendUserMessage()` rejects an empty message, then calls
`initializeConversation()`, which opens or creates the conversation file the
first time. Under `turn_mutex_` it then:

- refuses to start if `shutdown()` was called or another turn is running;
- sets `turn_running_` and stores a fresh `std::stop_source` in
  `active_turn_stop_`, which `interrupt()` uses.

A `RunningTurnGuard` clears both on every return path. Before changing any
state, the turn also records `turn_start` (the size of `context_.items`). A
failed turn rolls back to it and gives its turn number back.

## One sampling round

`Agent::request()` builds the request body from `context_.items` and calls
`performRequest()`, which posts it with `performHttpRequest()` and parses the
response as it arrives.

### The request

`Agent::buildRequestBody()` passes a view of the same history and settings
to the active provider's encoder. Anthropic uses the Messages API: `system`
blocks for subscription metadata and instructions, `messages` for the grouped
history, `tools` with `input_schema`, `stream: true`, and a 16,384-token output
limit. See [effort](../reference/cli.md) for the thinking settings.

OpenAI uses the Responses API:

| Field | Value |
|---|---|
| `model` | `AgentConfig::model`, for example `gpt-6.3-astra`. |
| `instructions` | The system prompt plus the skills catalog. |
| `input` | The [AGENTS.md](#instruction-files) message when there is one, then every item in `context_.items`, in order. |
| `tools`, `tool_choice`, `parallel_tool_calls` | The tool definitions, `"auto"` and `true`. |
| `reasoning` | `{"effort": …}`. The value `persistent` is sent as `disabled`, and `ultra` as `max`. |
| `store` | `false`: the server keeps nothing, so every request carries the full conversation. |
| `stream` | `true`. |
| `include` | `["reasoning.encrypted_content"]`, so reasoning items can be replayed. |
| `prompt_cache_key` | The session ID, which is the conversation ID. |
| `client_metadata` | Installation, session, thread and window IDs. The window ID is `<session>:<compaction generation>`. |

### Instruction files

At startup `makeCodingAgentConfig()` calls `loadInstructions()`
(`skills.cpp`), which looks for instructions in these directories, in order:

1. The provider home (`$CODEX_HOME` or `$CLAUDE_CONFIG_DIR`), for every project.
2. Each directory from the root of the git repository, the nearest one that
   holds a `.git` entry, down to the working directory. Outside a repository,
   only the working directory.

OpenAI reads `AGENTS.override.md`, or `AGENTS.md` when the override is
missing, unreadable or blank. Anthropic reads only `CLAUDE.md`. This rule
applies to the home and to every project directory. If no applicable file
can be read, that directory contributes nothing.

The trimmed texts are joined in `AgentConfig::user_instructions`. Every
request starts with them as a user message (the first text block in
Anthropic `messages`, headed `# CLAUDE.md instructions`). For OpenAI,
the first `input` item looks like this:

```text
# AGENTS.md instructions

<INSTRUCTIONS>
Answer tersely.

Instructions for /home/user/project:

Run make test before you finish.
</INSTRUCTIONS>
```

The message is built once, when `Agent` is created, and is never added to
`context_.items`. As a result:

- it is not saved in the conversation file, so `resume` and `show` never see
  an old copy, and a resumed conversation uses the files as they are now;
- compaction never drops it, and the summary is told to leave it out.

The context size that compaction compares against its threshold includes the
message.

Only the first 32 KiB of each file is used, cut at a character boundary.
Nothing is printed when a file is cut. Instead, a note is appended inside the
block, so the model knows that the rest exists and where to read it:

```text
…the last kept line
<truncated>Only the first 32768 of 40000 bytes of /home/user/.codex/AGENTS.md were loaded.</truncated>
</INSTRUCTIONS>
```

### The response

The response is a server-sent event stream. The idle timeout
(`idle_timeout_seconds`, 300) ends a stream whose average speed stays below
one byte per second for that many seconds. There is no total time limit.

If a connection fails before the request produces text or a complete output
item, MicroCodex retries transient errors (such as DNS failures, timeouts,
connection drops, and HTTP 500, 502, 503, 504 or Anthropic 529). It waits 1, 2 and 4 seconds
before retrying, then reports the last error if all four attempts fail.

A rate limit, which is HTTP 429 or a `response.failed` event with the code
`rate_limit_exceeded`, is retried up to six times. Each wait is at least as
long as the `Retry-After` header asks, but never over 60 seconds. A 429
because the plan or the balance is used up is not retried, since waiting does
not help.

When the server refuses the access token with HTTP 401, MicroCodex
[renews the login](../reference/cli.md#login) and repeats the request once.

An interrupt cancels the wait. Only the current request is repeated: earlier
tools do not run again, and a successful retry adds no error or extra user
message to the conversation. Once output has started, a transport failure
keeps the partial reply for manual continuation. Other HTTP 4xx responses and
terminal stream errors do not trigger this backoff.

### Streaming the reply

`receiveResponseBody()` splits the body into lines and collects `data:` fields
until a blank line ends the event. `handleEvent()` sends the event to the
provider's decoder.

Anthropic's `message_start` and `message_delta` carry cumulative usage.
`content_block_start`, `content_block_delta` and `content_block_stop` assemble
text, signed thinking, redacted blocks and tool calls. `message_stop` completes
the round. No tools run before then. A `pause_turn` requests another round;
`max_tokens` preserves partial text for continuation without unpaired calls.

OpenAI events are handled as follows:

| Event | Effect |
|---|---|
| `response.output_text.delta` | Appends the delta to the answer text and emits `TextDelta`. |
| `response.output_item.done` | Stores the item's JSON exactly as received. A `function_call` item is also parsed into a `ToolCall`. |
| `response.completed` | Reads the token counts in `usage` and `end_turn`, and marks the stream complete. If no deltas arrived, the text of the final message items is emitted as one `TextDelta`. |
| `response.failed`, `response.incomplete`, `error` | Ends the round with the error message from the event. |
| anything else | Ignored. |

The response header `x-codex-turn-state` is stored and sent back on the
following requests of the same turn. A stream that closes before
`response.completed` is an error.

When the round succeeds, every stored output item is appended to
`context_.items`. If the round has function calls, they run next, and their
`function_call_output` items are appended as one batch, in the order the model
made the calls. Each call is always followed by an output, even an error
output, so the conversation stays valid input for the next request.

A response with `"end_turn": false` and no function calls is not the end of
the turn: the model has more to say, so MicroCodex sends another request. It
counts toward the limit of 128 rounds.

## Ending a turn

A turn ends in one of three ways. Which one depends on whether the work done
so far is still useful to the model.

| Outcome | Caused by | `context_.items` | File | Event |
|---|---|---|---|---|
| **Completed** | A reply with no function calls, unless it says `"end_turn": false`. | Keeps the turn. | Turn appended. | `TurnCompleted` |
| **Interrupted** | `interrupt()`; `response.incomplete` with reason `max_output_tokens`; more than 128 tool rounds; a transport failure; an HTTP 5xx or 429 response. | Keeps every complete item and any partial text, plus a `<turn_aborted>` marker. | Turn appended. | `TurnInterrupted` |
| **Failed** | Anything else: another HTTP 4xx response, `response.failed`, an `error` event, more than 32 calls in one reply, a compaction or save failure. | Truncated back to `turn_start`. | No turn record. A compaction checkpoint written earlier in the turn stays. | `Error` |

After any of these events, `Session::showReceipt()` adds a `Notice` with the
turn's [receipt](../reference/cli.md#receipts) if there is something to report.

In the interrupted and failed cases `sendUserMessage()` still returns the
error, so a one-shot run exits with status 1.

An interruption only counts as **interrupted** once the turn's requests have
started. If it arrives while one of the two compaction checks at the start of
the turn is requesting a summary, the summary request fails and the turn ends
as **failed**, with the user message rolled back.

An interrupted turn is saved because its partial work matters. The user can
send `continue`, and the model sees exactly what it produced before the stop.
The marker is an ordinary user message. This turn, copied from the test suite,
was cut off by the output token limit:

```json
{"type":"turn","number":1,"id":"d2295760-…","items":[
  {"type":"message","role":"user","content":[{"type":"input_text","text":"Start incomplete response test"}]},
  {"type":"message","role":"assistant","content":[{"type":"output_text","text":"Partial limited answer"}]},
  {"type":"message","role":"user","content":[{"type":"input_text","text":"<turn_aborted>\nThe response was incomplete: max_output_tokens\n</turn_aborted>"}]}]}
```

If the stream stopped after text deltas but before the final message item,
`request()` adds an assistant message built from the streamed text, so the
partial answer is not lost. When the tool round limit is hit, the calls of the
last reply are paired with outputs that say they were not executed.

A turn whose process is killed is saved as an interrupted one too, by the
next `resume`. See
[the running turn](../reference/conversation-files.md#the-running-turn).

A failed turn is rolled back because there is nothing safe to keep. The
conversation goes back to how it was after the previous turn, even when
earlier tool rounds of the failed turn succeeded. The tools' changes to files
on disk are not undone.

## Events

A front end sees a turn as a sequence of `AgentEvent` values (`event-emitter.h`).
A successful turn with one tool call emits:

```text
TurnStarted
TextDelta …            (zero or more)
ToolStarted            (one per call; text = the arguments JSON)
ToolFinished           (one per call, as each call ends; text = the output)
TextDelta …
TurnCompleted          (text = the full answer)
```

`UserMessage` reports a [steering message](#steering) when it is read.

With [command hooks](../reference/cli.md#command-hooks), a `HookMessage`
event reports hook status or feedback. Session and prompt hooks can reject
the input before `TurnStarted`. Pre-tool hooks run before the batch starts,
so `ToolStarted` shows any rewritten arguments. `ToolFinished` reports the
actual outcome, even if a post-tool hook replaces the model-facing result.
A blocking stop hook continues sampling within the same turn.

Once a turn has started, its last event is always one of `TurnCompleted`,
`TurnInterrupted` or `Error`, and it is emitted before `sendUserMessage()`
returns. An `Error` can also come before `TurnStarted` when the first
compaction check fails. Calls rejected before the turn starts (an empty
message, a failed `initializeConversation()`, a turn already running, or a
call after `shutdown()`) return an error and emit no event.

In one-shot mode, `runPrompt()` in `main.cpp` writes `TextDelta` to stdout and
the tool events to stderr. Test T3.1 runs a turn with one `write` call, and a
terminal shows it like this:

```text
$ microcodex Create the requested file

[tool write] {"path":"result.txt","content":"made by tool\n"}
[tool write completed] Created result.txt
Created result.txt
```

The two `[tool …]` lines, and the blank line before them, are stderr. The
last line is the model's answer on stdout, so `microcodex … > answer.txt`
captures only the answer.

## Steering

A message sent while a turn runs steers it: `steer()` queues the message, and
the turn adds it to the history after the outputs of its current batch of tool
calls. Messages queued before then are joined
into one, separated by a blank line. The `UserPromptSubmit` hooks check the
message, and one that they block is dropped while the turn goes on.

A turn can end before it reads the message, with a final answer, an interrupt
or an error. `Session` then sends the message as the next turn. This is how
Esc delivers a waiting message right away.

`UserMessage` carries the message once it is read. Its `turn_id` is empty when the
message starts the next turn, and `TurnStarted` follows. Quitting drops a
message that was not read. One-shot mode and manual compaction take none.

## Background commands

The end of a [background command](../reference/built-in-tools.md#background-commands)
reaches the model the same way. No thread watches the commands: `bash.cpp`
keeps a table of them, and `takeSteer()` asks it for one that has ended when no
steering message is waiting. The turn calls it after each batch of tool calls.
While no turn runs, `Session::update()` calls it about four times a second, and starts a turn with the message it gets.

The message is a user message in `<background_command>` tags, so it is saved,
checked by the `UserPromptSubmit` hooks and reported like any other, though as
a `Notice` event, because the user did not write it. After an interrupt, the news waits until the user's next turn, so that
Esc does not lead to more work.

## Controlling a running turn

These `Agent` methods are safe to call from another thread while a turn
runs:

| Method | Effect |
|---|---|
| `steer()` | Queues a [steering message](#steering). Returns `false` when no turn is left to read it. |
| `interrupt()` | Requests a stop. The turn ends as **interrupted** once the HTTP transfer or the running tools notice it. |
| `shutdown()` | Like `interrupt()`, and rejects every later turn. The caller still joins its own worker thread. |
| `turnInProgress()` | Reports whether a turn is running. |

`resetConversation()` and `readHistoryBefore()` return an error while a turn
runs. A reset clears the in-memory conversation and picks a new session ID.
The next turn then creates a new conversation file, and the old file stays on
disk.
