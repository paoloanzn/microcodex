# Context compaction

Every request carries the whole conversation (see
[conversation state](conversation-state.md)), so a long session eventually
gets close to the model's context window. **Compaction** then replaces the
conversation so far with a short form of it. This page explains when that
happens, what the model still sees, and how it is saved.

It works as in Codex: the server compacts the conversation, usually in the
background while the turn goes on, and the user's own messages stay word for
word. When the server cannot do it, the model writes a text summary instead.

All of it is in `context_compaction.cpp`: the thresholds, the choice of the
messages to keep, the summary prompt, and the functions of `CodexApi` that
compact.

## Limits

`CompactionConfig` holds three numbers:

| Field | Meaning | Built-in default |
|---|---|---|
| `context_limit_tokens` | The usable context window. | 258,400 |
| `compact_at_tokens` | Compact when the context reaches this size. | 244,800 |
| `retained_context_tokens` | Budget for the user's messages kept word for word. | 64,000 |

The built-in values are a fallback for a model with a 272,000-token window.
Before an online run, `main.cpp` replaces the first two with values from the
`/models` endpoint (`model_catalog.cpp`):

- `context_limit_tokens` = `context_window` × `effective_context_window_percent`
  (95% when the model does not say);
- `compact_at_tokens` = the model's `auto_compact_token_limit`, but never more
  than 90% of `context_window`.

`MICROCODEX_CONTEXT_WINDOW_TOKENS` and `/context` replace `context_window` in
both, for every model, but never go above the model's `max_context_window`
(`ModelContextLimits::window()`). `CodexApiConfig::context_window_tokens` holds
the number that was asked for, so it applies again after `/model`, and the
`agent` tool passes it on to sub-agents. It is not saved with the conversation.
A larger window means fewer compactions, but every request sends more context,
which uses a plan's allowance faster.

`MICROCODEX_COMPACT_AT_TOKENS` and `MICROCODEX_RETAINED_CONTEXT_TOKENS`
override the catalog values. Setting `MICROCODEX_COMPACT_AT_TOKENS=0` turns
automatic compaction off, also in the background.

`CodexApiConfig::models` keeps the whole catalog.
`CodexApi::setModel()`, called by `/model`, replaces the first two values with
the new model's and keeps the `MICROCODEX_COMPACT_AT_TOKENS` override. Both it
and `CodexApi::setContextWindow()`, called by `/context`, do so with
`selectModel()`. A context that is larger than the new threshold is compacted
by the usual check before the next request, so switching to a smaller model or
window needs no extra step.

## When compaction runs

`CompactionConfig::needed()` compares the context size with the threshold,
which is the smaller of `compact_at_tokens` and `context_limit_tokens`. The
size (`CodexApi::contextTokens()`) is the sum of two numbers:

- `usage.input_tokens` plus `usage.output_tokens` reported by the last
  completed request, which cover every item up to the end of its answer;
- an estimate of the items added since, such as tool outputs: their total bytes
  divided by 3, rounded up (`estimateContextTokens()`). Code and JSON use more
  tokens per byte than prose, so this is deliberately cautious, and it needs no
  tokenizer. An image counts as 3,000 tokens instead of its data, and encrypted
  content counts without its Base64 (`contextBytes()`).

Right after a compaction or a resume, the server has not counted the new
context yet. Until the next answer, all items and the
[AGENTS.md](turn-lifecycle.md#agentsmd-files) message are estimated.

`compactContext()` checks at three points in a turn:

1. After the user message is appended. Only what came before the message is
   compacted.
2. After every batch of tool outputs. The running turn is compacted too.
3. When a request fails with a context window error. This happens at most once
   per turn, whatever the size. The newest tool outputs are left out of the
   compaction request until it is a quarter smaller, and then the turn's
   request is sent again.

Between turns, the [`/compact` command](../reference/cli.md#slash-commands)
compacts the whole context, even below the threshold or with automatic
compaction off. It writes a checkpoint without adding a turn. If nothing was
added since the last compaction, it reports that there are no completed turns
to compact and makes no request.

## In the background

`compactInBackground()` sends the compaction request early, on a thread of its
own, so that the turn does not have to wait for it. It starts when the context
reaches 5/6 of `compact_at_tokens`, which is 75% of the window when
`compact_at_tokens` is 90% of it. Codex starts at 65%, but a later start keeps
exact details in the context for longer. It is called after a batch of tool outputs
and after a completed turn, except at the end of a one-shot run, which has no
next turn.

The request covers every item that exists at that moment. The next
`compactContext()` after the answer has arrived installs it, and the items
added meanwhile stay behind it, word for word. If the context reaches the
threshold first, `compactContext()` waits for the answer instead of sending a
second request.

A background request is not retried, and its failure is not reported. The
context is then compacted at the threshold as usual. There is one background
request per compaction, and it is dropped when the conversation or the model
changes.

## What the model sees afterwards

A compacted context starts with a **head**, which stands for everything that
was compacted:

1. The user's messages, from the newest back, as long as they fit in
   `retained_context_tokens` and in a third of `compact_at_tokens`. The oldest
   one that is kept may be shortened. Messages that MicroCodex wrote in the
   user's name, such as `<turn_aborted>`, are not kept.
2. The server's compaction item, or the text summary.

```mermaid
flowchart LR
    subgraph before["context_.items before"]
        direction LR
        b0["head<br/>(generation 1)"] --- b1["turn 4"] --- b2["running turn,<br/>when the request<br/>was sent"] --- b3["running turn,<br/>added since"]
    end
    subgraph after["context_.items after"]
        direction LR
        a0["user's messages"] --- a1["compaction item<br/>(generation 2)"] --- a2["running turn,<br/>added since"]
    end
    before -->|"compact: head, turn 4, start of the running turn"| after
```

A cut never separates a function call from its output, because it is always
made after a whole batch of outputs, or before a turn.

## The request

`requestCompaction()` sends a normal request with one more item at the end:

```json
{"type":"compaction_trigger"}
```

The server answers with one item, `{"type":"compaction","encrypted_content":"…"}`.
Only the server can read it. MicroCodex saves it and sends it back unchanged,
like a reasoning item.

The rest of the request, with its headers, is the same as that of the request
before it, so the server can reuse the prompt it has cached. The conversation
is at its longest at this point, and other instructions or tools would make the
server read all of it again.

### The text summary

If the request fails, or the answer has no compaction item, `requestCompaction()`
sends `summaryRequestItem()` in place of the trigger, with `tool_choice` set to
`"none"`, and emits a `Notice`. The answer's text becomes the summary, in
`<conversation_summary>` tags. After an HTTP 4xx answer, or one without a
compaction item, only summaries are requested until the model changes.

No summary is requested when it would fail the same way: after an interrupt, a
lost connection, a rate limit or a context window error.

## Installing the result

`installCompaction()`:

1. Appends the checkpoint to the conversation file. If this fails, the
   in-memory state is left untouched and the error is returned.
2. Replaces `context_.items`, moves the turn boundaries by the same amount,
   increases `context_.compaction_generation` and resets the reported token
   count.
3. When the running turn itself was compacted, moves its items to
   `compacted_turn_items_`, so that the turn is still saved whole, and keeps
   the context from before the turn in `context_before_turn_`, in case the turn
   fails.

Writing the checkpoint first means that a crash at any point leaves a file
that resumes either to the old state or to the new one.

## What stays on disk

Compaction never deletes or rewrites turns. The file keeps every turn record,
and the checkpoint only says where the model's view starts:

```json
{"type":"turn","number":1,"id":"71e514b5-…","items":[…]}
{"type":"checkpoint","generation":1,"through_turn":1,"keep_from_turn":2,"skip_items":0,"items":[…]}
{"type":"turn","number":2,"id":"26fb5212-…","items":[…]}
```

On resume, the last checkpoint supplies the head, and only turns from
`keep_from_turn` on are loaded into `context_.items`, without the first
`skip_items` items of that turn. A checkpoint made during a turn is saved after
that turn. `microcodex show` and the interactive history still read every turn,
so the user can see the whole conversation even though the model does not. The
record format is in
[conversation files](../reference/conversation-files.md#checkpoint).
