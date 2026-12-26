# Terminal UI

`microcodex` with no prompt starts an interactive session, implemented in
`ui.cpp` by `runInteractive()`. What the session does, as opposed to how it
looks, is in `session.cpp`, which
[`serve` uses too](architecture.md#one-session-several-front-ends). This page explains the state-and-events model
the UI is built on, how the UI talks to the agent, how its main loop works,
how a transcript becomes terminal rows, and how slash commands run. The keys
and commands are listed in the
[command line reference](../reference/cli.md#interactive-keys).

## State, events and a reducer

The UI follows one simple model: **the screen is a function of a single state
value, and that state only changes in response to events.** This is the
pattern known as a state reducer (or event/reducer architecture).

- **State**: one class, `TerminalUi` in `ui.cpp`, holds everything the screen
  shows: the transcript, the composer text and cursor, the status line, the
  scroll offset, and a `dirty_` flag that says the screen is out of date.
- **Events**: there are two sources. The agent produces `CodexEvent`s (text
  arrived, a tool started, the turn ended). The terminal produces `tb_event`s
  (a key, a mouse wheel step or drag, a resize).
- **Reducers**: each kind of event has one member function that takes a single
  event and updates the state. `show(const CodexEvent&)` handles agent
  events. `handleEvent(const tb_event&)` handles terminal events.
- **View**: `render()` draws the whole screen from the state. It
  never looks at events.

```mermaid
flowchart LR
    agent["agent events<br/>CodexEvent"] --> apply["show()"]
    terminal["terminal events<br/>tb_event"] --> handle["handleEvent()"]
    apply --> state[("TerminalUi")]
    handle --> state
    state --> render["render()"] --> screen["terminal screen"]
    handle -. "commands: start a turn,<br/>interrupt, reset" .-> api["Session"]
```

Streaming text shows how little each piece has to know. When a `TextDelta`
arrives, `show()` appends its text to the last assistant entry (or
creates one). That is all it does. On the next pass of the
main loop, `render()` redraws the transcript, now with the
new text. Neither function knows about the other.

This gives a short checklist for changing the UI:

1. Add a member to `TerminalUi` for whatever the screen needs to remember.
2. Change it in the reducer for the event that should affect it. Agent events
   and keys already cause a redraw; for anything else, set `dirty_`.
3. Read it in `render()` or one of the functions it calls.

Never draw from an event handler, and never touch `TerminalUi` from another
thread. Agent events reach the main thread through a queue, described below,
so the reducers always run on the main thread.

The implementation is pragmatic rather than strict, in three ways:

- **The state is changed in place.** A reducer modifies the members of
  `TerminalUi`. It does not return a new copy, which would mean copying up to
  512 KiB of transcript per keystroke.
- **Terminal reducers can issue commands.** Enter calls
  `Session::send()`, which starts a turn or steers the running one, Esc and
  Ctrl-C call `Session::interrupt()`, Ctrl-R runs `/new`, and Ctrl-L asks
  termbox to repaint everything. `show()` has no such side effects: agent
  events only ever change the display state.
- **`render()` writes back derived values.** It clamps `scroll` to the
  transcript length, fills each assistant entry's Markdown cache, records
  which row holds the "Working" animation, and clears `dirty_`. These are
  caches and layout results, not new information, so the state still decides
  what is shown.

## Two threads and a queue

The UI runs on the main thread and owns the terminal and all display state
(`TerminalUi`). `Session` starts a `std::jthread` for each message, manual
compaction or list of conversations, because all of them block until
completion. The main thread
polls for completion and joins before reading the result. A turn's events travel
through a mutex-protected queue:

```mermaid
flowchart LR
    subgraph worker["Turn worker thread"]
        api["CodexApi::sendUserMessage()"]
        emitter["CodexEventEmitter::emit()"]
        api --> emitter
    end
    queue[("PendingEvents<br/>mutex + vector")]
    subgraph main["Main thread"]
        loop["main loop"]
        apply["show()"]
        state["TerminalUi"]
        draw["render()"]
        loop --> apply --> state --> draw
    end
    emitter -- "push()" --> queue
    queue -- "take()" --> loop
    loop -- "steer(), interrupt(), resetConversation()" --> api
```

`PendingEvents::push()` runs on the worker thread, inside the network
callback that produced the event. It copies the event and does two things to
keep the main thread's work small:

- It merges consecutive `TextDelta` events of the same turn into one, because
  a model stream sends many tiny deltas.
- It cuts the text of tool events to 16 KiB, and drops the text of
  `TurnCompleted`, which repeats the streamed answer.

`push()` must not throw into the agent. If copying fails (out of memory), it
sets a flag instead, and the UI shows "A display update was dropped".

Commands travel the other way: the UI calls `Session`, which calls `CodexApi`
directly. `steer()`, `interrupt()` and `contextPercent()` are designed to be
called from another thread. `resetConversation()` and `readHistoryBefore()`
are only called when no turn is running.

## The main loop

Each pass of `TerminalUi::loop()`:

1. Takes all queued events and applies them to the state (`applyPendingEvents()`).
2. Calls `Session::update()`, which finishes work that has ended.
   `busyChanged()` then drains the queue once more, before the session shows
   an error, a picker or the model's questions.
3. In the same call, starts a turn if none runs and a
   [background command](turn-lifecycle.md#background-commands) has ended,
   unless a picker or question is open.
4. Redraws the whole screen if `dirty_` is set.
5. Waits for terminal input: up to 32 ms while a turn runs, 250 ms otherwise.
   If input arrives, it handles the key, mouse or resize event. If the wait
   times out during a turn, it only redraws the animated "Working" row
   (`renderWorkingFrame()`).

The short wait during a turn keeps the animation moving and lets streamed text
appear quickly. Redrawing only the status row between events avoids
re-wrapping the transcript about 31 times a second.

On exit (Ctrl-Q, Ctrl-D on an empty composer, `SIGHUP` or `SIGTERM`) the loop ends, and
`Session` interrupts any active work and waits for the worker. `TerminalGuard` restores
the terminal on every return path.

## Display state

`TerminalUi` holds the entries in a `Transcript`, which also counts their bytes.
An entry (`UiEntry`) is one block on screen:

| `EntryKind` | Created by | Shows |
|---|---|---|
| `User` | `UserMessage` | The message on a shaded background. |
| `Assistant` | `TextDelta` | Streamed text, rendered as Markdown. |
| `Tool` | `ToolStarted`, completed by `ToolFinished` (matched by `call_id`) | The call, then its output or diff. |
| `Error`, `Notice` | `Error`, `TurnInterrupted`, `HookMessage`, `Notice` | One message. |

The transcript is limited to 512 KiB of text. When it grows past that, the
oldest entries are dropped from the display. This affects only the screen:
the conversation and its file are unchanged.

Resuming a conversation fills the transcript from the file before the first
frame: `Session::open()` reads the newest 512 KiB of saved turns with
`CodexApi::readHistoryBefore()` and shows their items as the events the turns
had. A `Conversation` event before them clears the transcript.

## From entries to rows

Rendering works in **styled lines**. A `StyledLine` (`styled-text.h`) is one
terminal row: a list of `StyledSpan` (text plus a termbox color and
attribute), an optional background, and whether that background fills the
row. Every renderer produces styled lines, already wrapped to the terminal
width:

| Content | Renderer |
|---|---|
| Assistant text | `renderMarkdown()` (`markdown.cpp`), which walks md4c's parser callbacks. |
| `bash` commands | `highlightShell()` (`shell-highlight.cpp`), a lexer that colors command names, keywords, options, strings, variables, operators and comments. |
| `edit` results | `appendEditLines()` in `ui.cpp`, which draws the hunks of the `EditResult` with line numbers and colored backgrounds. |
| Everything else, and the composer | `wrapStyledText()`, which also says where the cursor lands. |

`transcriptLines()` concatenates the lines of every entry. `render()` then
draws the bottom of that list, minus the scroll offset, above the composer
and the footer.

Two things keep this affordable on every frame:

- Each assistant entry caches its rendered Markdown (`MarkdownRenderCache`).
  The text only ever grows, so the cache is valid while the text length and
  the width are unchanged.
- Tool output is shown collapsed to 5 rows: the first and last two, with a
  "… +N lines (ctrl + t to view full output)" row in between. Ctrl-T shows
  every row.

Colors are 256-color palette indexes (for example 236 for the shaded
surfaces), not true color. termbox2 then stores each cell's attributes in 16
bits instead of 32.

## Input

`TerminalUi::composer_` owns the UTF-8 text being edited and the cursor's byte
offset. `Composer::text()` exposes the display text as a read-only view.
Cursor movement steps over whole code points, and the composer wraps to at
most 6 rows.

When Up or Down cannot move the cursor, `recallMessage()` puts an older or
newer `User` entry of the transcript in the composer. `recalled_`
remembers which one. Only an empty composer or a recalled message that was not
edited is replaced, so nothing the user typed is lost.

termbox2 has no paste event, so `termbox.cpp` adds one. It registers an input
hook (`TB_FUNC_EXTRACT_PRE`) that recognizes the bracketed-paste markers
`ESC [200~` and `ESC [201~` and reports them as two custom event types. Keys
between the markers are collected as pasted text instead of being treated as
commands. The same hook turns the `ESC b`, `ESC f` and `ESC Backspace` pairs
that many terminals send for Option and Alt keys into single key events with
the Alt modifier.

A paste of more than 1,000 characters, or one with control or invisible
format characters, is not shown as typed text. The composer shows a label,
such as `[Pasted Content 1200 chars]`, and the real text is kept in
`Composer::pending_pastes_`. The label is edited as one unit: erasing any part
of it removes the whole paste. `Composer::message()` replaces each label with its text on submission.

### Dictation

Ctrl-G creates `TerminalUi::dictation_`, a `Dictation` (`dictation.cpp`), and
the main loop asks it for its transcript on each pass. To keep the executable
and its memory small, no audio library is linked: a shell command runs the
system's recorder, as `copyToClipboard()` does for the clipboard. It writes to
an unnamed temporary file, and stops when it reads a line. A worker thread then
sends the file to `/transcribe` on the ChatGPT backend, the endpoint Codex uses.
Codex's source is its only documentation, so it can change without notice.

### Selecting and copying text

The UI turns on mouse reporting so the wheel can scroll the transcript. That
also stops the terminal from selecting text itself, so the UI does it:
dragging with the left button highlights transcript text, and letting go
copies it. The selection stays highlighted until the next click, key or
resize. Dragging onto the top row or into the composer scrolls the
transcript by a line, so a selection can be longer than the screen.

`TerminalUi::selection_` stores both ends as a transcript line and a display
column, not as screen cells. Lines are numbered from the top of the wrapped
transcript, so the selection stays on the same text while new output streams
in below it or the view scrolls. `render()` records which lines it drew in
`view_`, which maps a mouse cell back to a line.

`copyToClipboard()`, which `/copy` uses too, copies two ways at once:

- It sends the OSC 52 escape (`ESC ] 52 ; c ; base64 BEL`), which asks the
  terminal to set the clipboard. This also works over SSH. Most current
  terminals support it; some, such as GNOME Terminal, do not, and tmux
  passes it on only with `set-clipboard on`.
- It pipes the text to the first of `pbcopy`, `wl-copy`, `xclip` or `xsel`
  that is installed and usable, for terminals without OSC 52.

Most terminals still do their own selection when Shift is held while
dragging (Option on macOS).

## Slash commands

A slash command never changes the UI or the agent itself. It returns a list
of **effects**, plain values that describe what should happen, and `Session`
carries each kind out in its own `Session::apply()`. This is the agent
event path in reverse: `CodexEvent`s are data the agent hands to a front end,
and effects are data a command hands to the session. Commands are therefore
plain functions of their input, and the code that parses, lists and draws
commands never names a specific one.

The code is split in three:

- `slash-command.h` defines the `SlashCommand` interface, registry interface
  and effect types. `slash-command.cpp` implements parsing and dispatch.
- `builtin-commands.cpp` holds the built-in handlers and the `commands` table.
  A shared `BuiltinCommand` wraps each handler's single effect in a list.
  The table checks names at compile time. No command depends on termbox.
- `session.cpp` asks the registry for effects and carries them out. `ui.cpp`
  draws the menu and the picker, and `serve.cpp` prints them as JSON.

`main.cpp` builds the registry with `makeBuiltinSlashCommands()` and passes it
to the front end.

### A command

A command is a `SlashCommand` subclass. The registry rejects a name that is
empty, uses characters other than lowercase letters, digits and `-`, or is
already registered.

| Method | Default | Meaning |
|---|---|---|
| `name()` | required | The text after `/`, such as `effort`. |
| `description()` | required | Shown in the menu. |
| `argumentHint()` | none | Shown after the name, such as `[level]`. A command without a hint takes no arguments. |
| `availableDuringTurn()` | `false` | Whether the command may run while a turn is running. |
| `run(arguments, snapshot)` | required | Returns the effects. `arguments` is the text after the name, trimmed. |

`run()` reads the agent only through its `CommandSnapshot`: whether a turn is
running and, when none is, a `CodexApiStatus` with the model, effort, saved
turn count, context size and the models of the model catalog. During a turn the agent's state belongs to the
worker thread, so the snapshot has no status then. The status is a copy, not
a reference into `CodexApi`.

### Rules for commands

`run()` is meant to be a pure function: the same arguments and snapshot always
give the same effects, and calling it changes nothing. The types enforce part
of this:

- `run()` is `const`, and the registry holds `std::shared_ptr<const SlashCommand>`,
  so a registered command is never modified.
- `run()` receives no `Session` and no `CodexApi`, only the arguments and the
  snapshot, so it cannot reach either one.

The rest is a convention that review has to check, because `const` does not
prevent `mutable` members, global variables or I/O:

- **A command owns no state.** The built-in handlers are free functions.
  State a command needs across calls, such as a toggle, belongs in `Session`
  or `CodexApi`: the command reads it through the snapshot and changes it by
  returning an effect.
- **Every change is a returned effect.** A command describes what should
  happen and `Session` decides whether and when it happens, for example never
  while a turn is running.
- **No I/O in `run()`.** `run()` runs on the main thread, between two frames,
  so a slow file or network call freezes the screen. Work like that needs an
  effect that the UI runs on the worker thread, as `/compact` does for its
  request and `/resume` for its list of conversations.

### Effects

| Effect | What `Session` does |
|---|---|
| `ShowNotice{text}`, `ShowError{text}` | Shows a `Notice` or `Error` event. |
| `SetComposerText{text}` | Shows a `Draft` event, which replaces the editable input without submitting. |
| `ResetConversation` | Calls `CodexApi::resetConversation()` and shows the new, empty conversation. |
| `CompactConversation` | Starts a compaction request on the turn worker. The session stays responsive and shows a notice or error when the request finishes. |
| `RewindConversation{turn, restore_files, fork}` | Without a turn, opens a picker of recent user messages. With one whose turn has a workspace snapshot and no `restore_files`, opens a picker that asks whether the files go back too. Otherwise calls `CodexApi::rewindConversation()`, with `fork` set for `/fork`, reloads the transcript and puts that turn's message in the composer. |
| `ResumeConversation{id}` | Without an ID, has the turn worker list the directory's conversations, because that reads a file for each one, and then opens a picker of them. With one, calls `CodexApi::resumeConversation()`, which also brings back the conversation's model, and reloads the transcript. |
| `CopyAnswer` | Shows a `Copy` event with the last assistant message of the newest saved turn that has one, or an error when there is none. The terminal UI puts its text on the clipboard. |
| `StopBackgroundCommand{pid}` | Calls `stopBackgroundCommand()`, and shows an error when no such command runs. The model hears of it like of any [ended command](turn-lifecycle.md#background-commands). |
| `Quit` | Ends the session. |
| `OpenPicker{title, options, selected}` | Opens a picker. Each option holds a full command line, such as `/effort high`. |
| `UpdateApi{apply}` | Calls `apply(CodexApi&)` on the main thread, and shows the text it returns as a notice or an error. Refused while a turn is running. |

A picker option runs its command line exactly as if the user had typed it, so
a picker needs no callbacks and the command validates its argument in one
place. `/effort` with no argument returns an `OpenPicker` whose options are
`/effort none` to `/effort persistent`. Choosing one runs that command, which
returns an `UpdateApi` that calls `CodexApi::setReasoningEffort()`. `/model`
works the same way with the catalog's models and `CodexApi::setModel()`, and
`/context` with `CodexApi::setContextWindow()`.

`UpdateApi` is the one effect that carries code. The command only builds the
function, and nothing runs until `Session` calls it:

```cpp
// In effortCommand(): builds the function and returns it, without calling it.
return microcodex::UpdateApi{
    [level = std::string(arguments)](microcodex::CodexApi& api) -> std::expected<std::string, std::string> {
        TRY_VOID(api.setReasoningEffort(level));  // Returns the error, if any.
        return "Reasoning effort set to " + level;
    }};
```

The function captures `level` by value, so it stays valid after `run()`
returns. `Session::apply()` refuses it while a turn is running, and
otherwise calls `apply(api)` and shows the returned text. So `run()` stays
pure, and the change to the agent happens later, in the session.

The cost is that a `std::function` cannot be inspected. A test can check that
`run("high", snapshot)` returned an `UpdateApi`, but not what it will do
without calling it on a real `CodexApi`. When that matters, add a dedicated
effect such as `SetReasoningEffort{level}`, which is plain data. That costs
one more variant case and one more `Session::apply()`; without it `session.cpp`
does not compile.
`UpdateApi` remains the general fallback.

### Running a command

```mermaid
flowchart LR
    enter["Enter"] --> submit["submitInput()"]
    submit --> dispatch["Session::runCommand()<br/>registry.dispatch()"]
    dispatch -->|"not a command"| turn["Session::send()"]
    dispatch -->|"refused or bad arguments"| error["ShowError"]
    dispatch -->|"allowed"| run["command.run()"]
    run --> effects["effects"]
    error --> effects
    effects --> apply["Session::apply()"] -->|"SessionView"| state[("TerminalUi")]
    apply -. "UpdateApi, ResetConversation, CompactConversation, RewindConversation, ResumeConversation" .-> api["CodexApi"]
```

`SlashCommandRegistry::dispatch()` reads the name up to the first whitespace.
Text that does not name a registered command is sent as a
normal message. For a known command, the registry first checks
`availableDuringTurn()` and whether arguments were given to a command that
takes none, and returns an error effect if either check fails. The UI then
clears the composer, applies the effects in order, and reads the model, effort,
context use and number of background commands back for the footer
(`refreshAgentStatus()`).

The footer's pull request comes from `Session::checkPullRequest()`.
`Session::update()` starts it on a short-lived thread, because it waits for the
network. It runs `gh`, whose `--jq`
filter also writes the text, and sends a `PullRequest` event when the text
changes.

### The menu and the picker

The menu adds a single member to `TerminalUi`: `command_selection_`. The matching
commands are not stored. `render()` and the key handler both call
`SlashCommandRegistry::completions(composer_.text())`, so they always agree with
the composer. The selection returns to the first entry whenever a key changes
the input.

The open picker is `TerminalUi::picker_`. While it is set, it takes every key
except Ctrl-Q, Ctrl-L and scrolling. Both are drawn below the composer and
show at most 10 entries at a time, scrolling to keep the selected one
visible. The footer shows their keys.

### Questions from the model

`ask_user_question` (see
[built-in tools](../reference/built-in-tools.md#ask_user_question)) does not
block its turn. When one of its calls finishes successfully, `Session`
reads the call's arguments with `readUserQuestions()` from
`ask-user-question.h`, the same reader the tool itself uses, and keeps
them in `asked_`. Once the turn has succeeded, it hands them to
`askQuestions()`, which opens them in `question_`. Like the picker, the open
questions take every key except Ctrl-Q, Ctrl-L and scrolling. The last answer
closes them and calls `Session::answer()`, which starts a turn with the
answers as its message.

### Adding a command

Follow [Adding a slash command](../development/adding-a-slash-command.md) to
implement, register and test a command. The guide shows when to reuse an
existing effect such as `OpenPicker` and how to extend the session when a command
needs a new interaction.
