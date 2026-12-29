# Conversation state

A conversation exists in two forms: the array `CodexApi` sends to the model,
and the file on disk it can be rebuilt from. This page explains both and how
they map to each other. The [turn lifecycle](turn-lifecycle.md) explains when
the state changes. The exact file format is in
[conversation files](../reference/conversation-files.md).

## Response items

The unit of conversation state is a **response item**: one JSON object in the
Responses API's `input` array. MicroCodex works with three item types:

| Type | Written by | Example |
|---|---|---|
| `message` | the user (`role: "user"`) or the model (`role: "assistant"`) | `{"type":"message","role":"user","content":[{"type":"input_text","text":"Run a slow shell command"}]}` |
| `function_call` | the model | `{"type":"function_call","call_id":"call_slow","name":"bash","arguments":"{\"command\":\"sleep 30\"}"}` |
| `function_call_output` | MicroCodex, after running a tool | `{"type":"function_call_output","call_id":"call_slow","output":"Error: Tool execution timed out after 2 seconds"}` |

The model can also return other item types, such as `reasoning`, which holds
encrypted content. MicroCodex does not interpret those items, but keeps and
replays them like the others.

Every item is stored as a `std::string` holding its JSON text, exactly as it
was received or built. Requests use `"store": false`, so the server keeps no
history between requests. The client must replay every earlier item
unchanged, including the ones it cannot read. Holding the original bytes and
never re-encoding them makes that automatic.

When code needs to look inside an item, `history_items.h` provides typed
views that parse on demand:

```cpp
struct CodexToolCall   { std::string call_id; std::string name; std::string arguments; };
struct CodexToolOutput { std::string call_id; std::string output; };
struct ResponseMessage { std::string role; std::string text; };

std::expected<std::optional<ResponseMessage>, std::string> responseMessage(std::string_view item);
std::expected<std::optional<CodexToolCall>, std::string>   responseToolCall(std::string_view item);
```

Each `response…()` function returns an empty optional when the item has a
different type, and an error only when the item is malformed.
`userMessageItem()`, `assistantMessageItem()` and `toolOutputItem()` build new
items.

## The in-memory model

`CodexApi` keeps the live conversation in one struct, `context_`. Its two
vectors hold the conversation itself:

```cpp
std::vector<std::string>  items;            // every item sent with the next request
std::vector<TurnBoundary> completed_turns;  // where each finished turn ends

struct TurnBoundary {
    std::uint64_t number;  // 1, 2, 3, … across the life of the conversation
    std::size_t end;       // index one past the turn's last item in items
};
```

The only item a request sends that is not in `context_.items` is the
[AGENTS.md](turn-lifecycle.md#agentsmd-files) message, which comes
first and is never saved.

`context_.items` is a flat list. The turn boundaries are kept next to it rather
than inside it: a turn is a slice of `context_.items`, and its boundary records
where the slice ends. A turn starts where the previous one ends, or at the
first item.

Here is the state after two turns. The first turn asked for a file and ran
one `write` call; the second was a plain question.

| Index | Item | Turn |
|---|---|---|
| 0 | `message` user "Create the requested file" | 1 |
| 1 | `function_call` `write` | 1 |
| 2 | `function_call_output` "Created result.txt" | 1 |
| 3 | `message` assistant "Created result.txt" | 1 |
| 4 | `message` user "What did you create?" | 2 |
| 5 | `message` assistant "A file named result.txt." | 2 |

`context_.completed_turns` is `[{number 1, end 4}, {number 2, end 6}]`.

While a turn is running, its items are appended after the last boundary and
have no boundary yet. The turn's start index is kept in a local variable
(`turn_start` in `sendUserMessage()`), which is how a failed turn is rolled
back: `context_.items.resize(turn_start)`.

Compaction cuts the conversation at a boundary or, in a running turn, after a
whole batch of tool outputs. Any other cut could separate a `function_call`
from its `function_call_output`, and the API rejects such a request.

### After compaction

Compaction replaces the oldest items with a **head**: the user's messages
among them and one item for everything else. If turn 1 above were compacted and
turn 2 kept, the state would be:

| Index | Item | Turn |
|---|---|---|
| 0 | `message` user, the one of turn 1 | head |
| 1 | `compaction` | head |
| 2 | `message` user "What did you create?" | 2 |
| 3 | `message` assistant "A file named result.txt." | 2 |

`context_.completed_turns` becomes `[{number 2, end 4}]`. Turn numbers do not change;
only the `end` indexes shift. `context_.head` is now 2, so the first turn
starts at index 2 instead of 0. See [context compaction](context-compaction.md)
for what is kept.

### Other per-conversation fields

| Field | Meaning |
|---|---|
| `session_id_` | The conversation ID. It names the file and is sent as `prompt_cache_key`, so a resumed conversation keeps using the same prompt cache. |
| `context_.turn_number` | The number of the last turn started. |
| `context_.head`, `context_.compaction_generation` | How many items at the start stand for compacted ones, and how many compactions have happened. |
| `context_.skipped_items` | How many items of the first turn after the head are compacted. |
| `context_.reported_tokens`, `context_.reported_items` | The input and output tokens that the last completed request reported, and how many items they cover, used to decide when to compact. |
| `context_.turn_state` | The `x-codex-turn-state` header value, sent back within one turn. |
| `conversation_file_` | The open `ConversationFile`, or empty when persistence is off. |

## The file on disk

`ConversationFile` (`jsonl_log.h`) is the only durable copy of a
conversation. It is a JSONL file at `$CODEX_HOME/conversations/<id>.jsonl`:
one JSON record per line, appended and never rewritten.

```mermaid
flowchart LR
    subgraph file["conversation file (append-only)"]
        direction TB
        m["conversation<br/>id, model, working directory"]
        t1["turn 1<br/>items: [ … ]"]
        t2["turn 2<br/>items: [ … ]"]
        cp["checkpoint<br/>items: [ … ], keep_from_turn = 2"]
        t3["turn 3<br/>items: [ … ]"]
        m --- t1 --- t2 --- cp --- t3
    end
    subgraph memory["context_.items after resume"]
        direction TB
        s["head"]
        i2["items of turn 2"]
        i3["items of turn 3"]
        s --- i2 --- i3
    end
    cp -. items .-> s
    t2 -. replayed .-> i2
    t3 -. replayed .-> i3
```

There are five record types:

- **`conversation`**: the first line, holding the metadata (ID, creation
  time, working directory, model).
- **`turn`**: one per terminal turn, completed or interrupted, holding that
  turn's items verbatim, and the ID of the git tree that holds the files as
  they were before the turn, when there is one. A failed turn is never
  written.
- **`checkpoint`**: written by each compaction, holding the head and where the
  items after it start (`keep_from_turn` and `skip_items`). One made while a
  turn runs is written after that turn, and only the turn's last one is.
- **`model`**: written by each model change, holding the model of the turns
  that follow. Resume uses the newest one.
- **`rewind`**: written by `/rewind`, holding the last turn that is still in
  effect (`to_turn`). Later turns stay in the file but no longer count.

A turn record is written once, when its turn ends. The record holds exactly
the slice `context_.items[turn_start, end)` of that turn, after the items that
were compacted while it ran. Each append is followed
by `fsync()`. Until then a copy of the turn's items is kept in
[a file of its own](../reference/conversation-files.md#the-running-turn), in
case the process is killed.

### Rebuilding the state on resume

`ConversationFile::resume()` reads the file once from the start, checks every
record, and returns a `ResumedConversation`:

1. Remember where each turn record starts (`RecordSpan`: offset and
   length), in turn order, and keep the last checkpoint. A `rewind` record forgets every
   turn after its `to_turn`, and every checkpoint that covers one of
   them, so the next turn is numbered `to_turn + 1` again. Then save the turn
   that was running when the last process was killed, if there is one.
2. If there is a checkpoint, start `context_.items` with its items.
3. Append the items of every turn whose number is at least the checkpoint's
   `keep_from_turn` (all turns when there is no checkpoint), without the first
   `skip_items` items of the first one, and add a `TurnBoundary` after each one.

The result is the same `context_.items` and `context_.completed_turns` the previous
process had after its last saved turn. `/rewind` uses the same path: it
appends a `rewind` record and runs `resume()` again, which brings back, word
for word, turns that were compacted. `/fork` does the
same in a copy: `ConversationFile::fork()` writes a new file with every record
of the original, and `CodexApi` appends the `rewind` record there instead.

### Workspace snapshots

Before a turn's first request, `CodexApi` calls `captureWorkspaceSnapshot()`
(`workspace_snapshot.cpp`). When the working directory or a parent holds a
`.git` entry, it asks git for the git directory, copies the index to a
temporary file there, stages every file into that copy with `git add --all`, writes
it with `git write-tree` and keeps the tree alive with a reference under
`refs/microcodex/`. The tree ID goes into the turn record when the turn is
saved. A failed snapshot never fails the turn: the turn is saved without one.

`workspaceChanges()` stages the files the same way when the turn has ended, and
compares them with the snapshot through `git diff-index --shortstat` for the
turn's [receipt](../reference/cli.md#receipts).

`restoreWorkspaceSnapshot()` writes the current files as a tree the same way,
then runs `git read-tree -m -u CURRENT SNAPSHOT` on the temporary index. Like
a branch switch, this rewrites, creates and deletes only the files that
differ. `/rewind` and `/fork` restore the files before they change the
conversation, so a failed restore leaves both as they were. Turns before `keep_from_turn` stay in
the file, but are not loaded into memory.

### Reading history without loading it

The turn locations make history reading cheap. `readTurnsBefore(cursor,
maximum_bytes)` seeks straight to the newest turns before index `cursor` and
reads backwards until the byte budget is used up. It returns at least one
turn, even when that turn alone is larger than the budget. The interactive UI uses it to show the most recent 512 KiB of a
resumed conversation, including turns that compaction removed from the model
context. `microcodex show ID` uses it with no limit to print the whole
conversation.
