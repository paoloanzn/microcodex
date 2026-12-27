# Conversation files

Each conversation is saved as one JSONL file. This page defines its records,
the rules a valid file follows, and what happens when a file is damaged. How
the file maps to the in-memory state is explained in
[conversation state](../concepts/conversation-state.md). The code is in
`conversation.cpp`.

## Location

```text
$CODEX_HOME/conversations/<id>.jsonl
```

`CODEX_HOME` defaults to `~/.codex`. `<id>` is the conversation ID, a random
UUID. The directory is created with mode `0700`, and each file is created
with mode `0600`. Creating a file never replaces an existing one.

## Format

A file is a sequence of records. Each record is one JSON object on one line,
followed by `\n`. A record, without its newline, is at most 64 MiB. The first
record is always `conversation`. After it come `turn`, `checkpoint`,
`model` and `rewind` records in the order they were written.

This file has two turns and one compaction between them. It was produced by
test T4.7, and the long path is shortened:

```json
{"type":"conversation","version":1,"id":"f96644a6-fb86-416f-8799-c8effe96549e","created_at":"2026-11-19T13:35:23Z","working_directory":"/…/project","model":"test-model"}
{"type":"turn","number":1,"id":"71e514b5-832d-4aea-b8f3-27438d3bdb09","items":[{"type":"message","role":"user","content":[{"type":"input_text","text":"Seed compactable context"}]},{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Seed response"}]}]}
{"type":"checkpoint","generation":1,"through_turn":1,"keep_from_turn":2,"skip_items":0,"items":[{"type":"message","role":"user","content":[{"type":"input_text","text":"See\n[Message shortened]"}]},{"type":"message","role":"user","content":[{"type":"input_text","text":"<conversation_summary>\nThe seed established compactable state.\n</conversation_summary>"}]}]}
{"type":"turn","number":2,"id":"26fb5212-165f-4c6f-8d97-0b715ca9cba8","items":[{"type":"message","role":"user","content":[{"type":"input_text","text":"Continue after compaction"}]},{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Continued from compacted state"}]}]}
```

Readers find members by name, so the order of members inside a record does
not matter. Members not listed below are ignored.

### `conversation`

The metadata record, written when the file is created. `list` reads only
this line. `--continue` and `/resume` also read the first message.

| Field | Type | Notes |
|---|---|---|
| `type` | string | `"conversation"`. |
| `version` | integer | `1`. Any other value is rejected. |
| `id` | string | The conversation ID. It matches the file name. |
| `created_at` | string | UTC time in the form `2026-11-19T13:35:23Z`. `list` sorts by this field. |
| `working_directory` | string | Absolute path of the directory MicroCodex was started in. `resume` changes to it. |
| `model` | string | Model the conversation started with. `resume` uses it unless a [`model`](#model) record or `--model` says otherwise. |
| `sub_agent` | boolean | `true` in the conversation of a sub-agent, and absent otherwise. `--continue` and `/resume` leave these out. |

### `turn`

One terminal turn: completed or interrupted. A failed turn is never written.

| Field | Type | Notes |
|---|---|---|
| `type` | string | `"turn"`. |
| `number` | integer | 1 for the first turn, then one more than the last turn still in effect. That is the previous turn, or the `to_turn` of a `rewind` record written after it. |
| `id` | string | A random UUID for this turn. |
| `snapshot` | string | Optional. The git tree ID of the [workspace snapshot](cli.md#workspace-snapshots) taken before the turn started. Missing when no snapshot was taken. |
| `items` | array | The turn's response items, in order, exactly as they were sent or received. Never empty. |

The items are the turn's user message, every item the model returned
(messages, reasoning, function calls), the `function_call_output` for every
call, and, for an interrupted turn, a final `<turn_aborted>` user message.
Every `function_call` in a saved turn has a matching output. Earlier versions
could save an interrupted turn whose last calls have none. `resume` adds the
missing outputs in memory, without running the calls or changing the file.

### `checkpoint`

Written by each [context compaction](../concepts/context-compaction.md).

| Field | Type | Notes |
|---|---|---|
| `type` | string | `"checkpoint"`. |
| `generation` | integer | 1 for the first checkpoint, then always larger than the one before, also across `rewind` records. It skips numbers when a turn was compacted more than once or failed. |
| `through_turn` | integer | Number of the last turn in effect when this checkpoint was written. |
| `keep_from_turn` | integer | First turn that is not compacted as a whole. At least 1 and at most `through_turn + 1`, which means that every turn is. |
| `skip_items` | integer | How many items of turn `keep_from_turn` are compacted too. `0` when missing. |
| `items` | array | What the model sees in place of everything compacted: the user's messages, then the server's `compaction` item or a summary. |
| `summary` | string | Only in files from older versions, in place of `items`: the text of the summary. |

Only the last checkpoint in effect is used. Earlier ones stay as a record of
previous compactions. A `rewind` record to a turn before `through_turn`
takes the checkpoint out of effect, and the one before it applies again.

### `model`

Written when `/model` switches to another model, and when `resume --model`
names a model other than the saved one. Nothing is written when the model
stays the same.

```json
{"type":"model","model":"gpt-6.2-astra"}
```

| Field | Type | Notes |
|---|---|---|
| `type` | string | `"model"`. |
| `model` | string | Model of the turns that follow. Not empty. |

`resume` uses the model of the last `model` record, or the metadata's `model`
when there is none. `list` still shows the metadata's `model`.

### `rewind`

Written by [`/rewind`](cli.md#slash-commands). Every turn after `to_turn`
stays in the file, but no longer counts: `resume` does not send it to the
model, `show` does not print it, and the next turn is numbered
`to_turn + 1`. Checkpoints with a `through_turn` after `to_turn` stop
counting too. `model` records are not undone.

```json
{"type":"rewind","to_turn":1}
```

| Field | Type | Notes |
|---|---|---|
| `type` | string | `"rewind"`. |
| `to_turn` | integer | Last turn still in effect. `0` drops every turn. At most the number of the last turn in effect. |

## Rules

`ConversationFile::resume()` checks every record and refuses a file that
breaks a rule. `resume` and `show` then print an error and exit with status 1.
`resume` checks the file before it starts the agent, so the error has no
`Agent failed: ` prefix, even in a one-shot `resume ID PROMPT` run.

| Rule | Error |
|---|---|
| The file has at least one complete line. | `Conversation file is empty` |
| The first record is a `conversation` record. | Usually `Missing JSON member 'version'`, because the metadata fields are read before the type is checked. A record with every metadata field but another `type` gives `Conversation file does not begin with metadata`. |
| The version is 1. | `Unsupported conversation file version N` |
| There is only one `conversation` record. | `Conversation contains more than one metadata record` |
| Turn numbers go 1, 2, 3, … with no gaps, counting from a rewind's `to_turn` after a `rewind` record. | `Conversation turn numbers are not consecutive` |
| Each checkpoint's generation is larger than the previous one, and its `through_turn` is the last turn in effect before it. | `Compaction checkpoints are inconsistent` |
| `keep_from_turn` is between 1 and `through_turn + 1`. | `Compaction checkpoint has an invalid retained turn` |
| Turn `keep_from_turn` has at least `skip_items` items. | `Compaction checkpoint covers more than its turn` |
| A `model` record names a model. | `Model record has an empty model` |
| A `rewind` record's `to_turn` is at most the last turn in effect. | `Rewind record names a turn that was never saved` |
| Every turn has at least one item. | `Saved turn contains no response items` |
| No record is larger than 64 MiB. | `Conversation record exceeds the size limit` |
| Every `type` is known. | `Unknown conversation record type 'NAME'` |

## Writing

`ConversationFile` writes with `O_APPEND` and calls `fsync()` after every
record, so a record is on disk before the turn is reported as finished. A turn
is written once, when it ends. A checkpoint is written before the compacted
context is used, but one made while a turn runs is written after that turn.

If a write or `fsync()` fails, the file is truncated back to its size before
that record, the file is closed, and the turn fails. Every later write in the
same process then fails with `Conversation is not open for writing`. Resume
the conversation from a new process to continue.

Nothing ever rewrites or deletes earlier records. Compaction only adds a
checkpoint, `/model` only adds a `model` record, and `/rewind` only adds a
`rewind` record. `/fork` leaves the file as it is: it creates a new file with
its own `conversation` record, copies every later record into it, and adds a
`rewind` record there.

### The running turn

While a turn runs, its items so far are also kept in `<id>.jsonl.turn`, next
to the conversation file. Before each model request MicroCodex appends one
line with the items added since the last one, in the format of a `turn`
record, and calls `fsync()`. When the running turn is compacted, its
`checkpoint` record is added too. The file is deleted when the turn ends,
however it ends.

If the process is killed, the file stays. The next `resume`, `--continue` or
`/resume` of the conversation joins its lines into one `turn` record, adds the
`<turn_aborted>` marker with the text `MicroCodex stopped before the turn
ended`, saves it in the conversation file with the last checkpoint after it,
and deletes the copy. Only what
happened after the last model request started is lost. `show` and `list` do
not read the copy.

The process that runs the turn holds a lock (`flock`) on the file, so another
process that opens the same conversation leaves it alone. An error while
writing the copy never fails the turn.

## Damaged files

A crash during a write can leave a last line without its newline. Such a line
never counts as a record:

- `resume` removes it from the file before saving the next turn;
- `show` ignores it and leaves the file unchanged.

Test T4.3 checks this by appending `{"type":"turn","number":2` to a saved file
and resuming it.

Any other invalid record makes the file unusable, with the errors listed
under [rules](#rules). MicroCodex does not repair such files.
