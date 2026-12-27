# Adding a slash command

This guide adds a command named `/draft` that puts text in the composer
without sending it. Read
[slash commands](../concepts/terminal-ui.md#slash-commands) first: a command
is a function that returns an **effect**, a plain value that says what should
happen, and `Session` carries it out, for the terminal UI and for
[`serve`](../reference/cli.md#serve). Steps 1 to 3 below choose the effect,
write the function and register it. Step 4 tests the command in the real UI.

## Before you start

- A working build (`make`) and test run (`make test`). See
  [CONTRIBUTING.md](../../CONTRIBUTING.md#development-setup).
- Ruby, which the test suite's mock server and UI drivers need.

Check that a slash command is what you need. It is for something the **user**
asks an interactive session to do. For something the **model** should be able to
do during a turn, [add a tool](adding-a-tool.md) instead.

A command must follow these rules. The reasons are in
[rules for commands](../concepts/terminal-ui.md#rules-for-commands):

- **It changes nothing itself.** It returns an effect, and only `Session` acts
  on it. The command never draws and keeps no state between calls.
- **It is quick.** It runs between two frames, so reading a file or calling
  the network would freeze the screen.
- **It checks its own arguments.** They arrive as one piece of text, exactly
  as the user typed it. Return `ShowError` when they are wrong.

## 1. Choose the effect

Decide what each form of the command does before writing code. `/draft` has
two:

| The user types | What happens | Effect |
|---|---|---|
| `/draft review the diff` | The composer holds `review the diff`, ready to edit. | `SetComposerText` |
| `/draft` | An error shows how to use the command. | `ShowError` |

Both effects already exist, so nothing else needs a change. These cover most
commands:

| To do this | Return | Used by |
|---|---|---|
| Show some text | `ShowNotice` or `ShowError` | `/status` |
| Fill in the composer | `SetComposerText` | `/draft` in this guide |
| Let the user choose one value from a list | `OpenPicker` | `/effort` |
| Change a setting of the agent | `UpdateApi` | `/effort high` |

The others, such as `ResetConversation`, are listed under
[effects](../concepts/terminal-ui.md#effects). If none fits, see
[a new kind of effect](#a-new-kind-of-effect).

## 2. Write the function

Add it to [`builtin-commands.cpp`](../../libmicrocodex/sessions/builtin-commands.cpp), next to the
other `…Command()` functions:

```cpp
CommandEffect draftCommand(const std::string_view arguments, const CommandSnapshot& /*snapshot*/) {
    if (arguments.empty()) return ShowError{"Usage: /draft <text>"};
    return SetComposerText{std::string(arguments)};
}
```

Every command function has these two parameters:

- `arguments` is the text after the name, without the spaces around it. For
  `/draft review the diff` it is `review the diff`. It is not split into
  words, and quotes have no special meaning.
- `snapshot` is a copy of what a command may know about the session. `/draft`
  does not need it. See [reading the agent's state](#reading-the-agents-state).

The effect gets its own `std::string`, because `arguments` only points into
the submitted line, which may be gone when the UI uses the effect.

## 3. Register the command

Add one entry to `commands`, further down in the same file:

```cpp
{.name = "draft",
 .description = "Put text in the composer without sending it",
 .hint = "<text>",
 .run = draftCommand},
```

| Field | Default | Meaning |
|---|---|---|
| `.name` | required | What the user types after `/`. Only `a`–`z`, `0`–`9` and `-`. The build fails if it is empty, invalid or already taken. |
| `.description` | required | One line for the menu. |
| `.hint` | required | The arguments, shown after the name. By convention `<text>` is required and `[text]` is optional. With `{}` the command takes no arguments, and any that are typed are refused before your function runs. |
| `.run` | required | The function. |
| `.during_turn` | `false` | Whether the command may run [during a turn](#commands-that-run-during-a-turn). |

A hint only allows arguments. It does not check that there are any, which is
why `draftCommand()` tests for empty text itself.

Run `make`, start `build/microcodex` and type `/dr`. The command is in the
menu, in the order of the table:

```text
› /dr

› /draft <text>   Put text in the composer without sending it
  gpt-6.3-astra medium  ·  0% context  ·  ↑ / ↓ select   tab complete   enter run
```

Tab completes the name and adds a space, so you can type the text. Enter in
the menu runs `/draft` without any, which shows the error:

```text
✗ Usage: /draft <text>
```

## 4. Add a test

[`tests/slash-commands-ui.rb`](../../tests/slash-commands-ui.rb) runs the
real UI in a pseudoterminal and types into it. Two helpers do most of the
work:

- `type.call("…")` sends keys. `\r` is Enter and `\x1b[B` is Down.
- `wait_for_text.call("…")` waits until the text is in the terminal's output,
  and fails after 5 seconds.

The UI only sends the cells that changed. If a part of your text was already
in the same place on the screen, the output never holds it in one piece and
the wait fails. Wait for text that is new, or send Ctrl-L (`\x0c`) first, which
draws every cell again.

What the model receives is checked on the other side, in the
`slash-commands` scenario of
[`tests/mock-server.rb`](../../tests/mock-server.rb). It already expects the
message `third` right after `/new`. For `/draft`, type that message in two
parts. In the driver, replace this line:

```ruby
type.call("third\r")
```

with these:

```ruby
type.call("/draft\r")       # Refused: the text is missing.
wait_for_text.call("Usage: /draft <text>")
type.call("/draft thi\r")   # Leaves "thi" in the composer.
type.call("rd\r")           # Completes and sends "third".
```

Run the file on its own:

```text
$ sh tests/run.sh tests/011-slash-commands.sh
…
ok 010 - T11.10: a background command's end starts a turn, /ps stops one, and leaving stops the rest
10 tests, 0 failures
```

The first case, T11.1, runs this driver. It passes only if the whole path
works: `/draft` alone sends nothing, `/draft thi` leaves its text in the
composer with the cursor at the end, and the next message is exactly `third`.

## 5. Check and document

Run the same checks as CI:

```shell
make WERROR=1
make test
make lint
make format-check
```

Then add each form of the command to the
[slash commands reference](../reference/cli.md#slash-commands), with what it
does and whether it is refused during a turn.

## Going further

`/draft` is the simplest kind of command: it only looks at its arguments and
returns an effect the UI already knows. Each built-in command below shows how
to handle one way a command can differ from it.

### Reading the agent's state

`snapshot.agent` holds the model, the effort, the context size and the list
of models. It is empty while a turn runs, because the agent then belongs to
another thread, so check it first. `/status` does:

```cpp
if (!snapshot.agent) return ShowError{"The agent status is not available"};
const CodexApiStatus& agent = *snapshot.agent;
```

`snapshot.background` lists the running background commands and is always
filled in.

### Changing the agent

Return `UpdateApi` with a function that makes the change. The UI calls it and
shows the text it returns, as a notice or as an error. `/effort high` does
this, after checking the value:

```cpp
auto valid = validateReasoningEffort(arguments, "/effort");
if (!valid) return ShowError{valid.error()};
return UpdateApi{[level = std::string(arguments)](CodexApi& api) -> std::expected<std::string, std::string> {
    TRY_VOID(api.setReasoningEffort(level));
    return "Reasoning effort set to " + level;
}};
```

The function runs after `effortCommand()` has returned, so it must own what it
uses. That is why it copies the argument into `level`.

### Letting the user choose a value

Give the command two forms: `/effort high` sets a value, and `/effort` alone
opens a picker that helps the user write the first form:

```text
  Reasoning effort
  none
  minimal
  low
› medium       current
  high
  …
```

Return `OpenPicker` when there are no arguments:

```cpp
if (arguments.empty()) {
    const std::string_view current = snapshot.agent ? snapshot.agent->reasoning_effort : std::string_view{};
    OpenPicker picker{.title = "Reasoning effort"};
    for (const std::string_view level : reasoningEffortValues()) {
        if (level == current) picker.selected = picker.options.size();
        picker.options.push_back({
            .label = std::string(level),
            .description = level == current ? "current" : "",
            .command = "/effort " + std::string(level),
        });
    }
    return picker;
}
```

`.label` and `.description` are what the row shows. `.command` is the line
that Enter runs, exactly as if the user had typed it. Choosing **high** runs
`/effort high`, so the value is checked and applied in one place and the
picker needs no code of its own. `.selected` is the row to start on.

An `OpenPicker` without options does nothing, so return a message when the
list can be empty. `/ps` shows `No background command is running`.

To test a picker, follow the `/effort` lines in the driver: open it, move
with `\x1b[B`, press Enter, and check the next request in the mock server.
Also test that closing the picker with Ctrl-C (`\x03`) changes nothing.

### Commands that run during a turn

Set `.during_turn = true`, as `/ps` and `/quit` do. Otherwise the command is
refused with `'/draft' is not available while a turn is running`. Only do so
if the command makes sense then: `snapshot.agent` is empty, and `Session` refuses
`UpdateApi` until the turn ends.

### A new kind of effect

Add an effect when a session has to do something it cannot do yet. Do not make
`session.cpp` or a front end check for a command's name.

1. In [`slash-command.h`](../../libmicrocodex/sessions/slash-command.h), define a struct with the
   data it needs, and add it to the `CommandEffect` variant.
2. In [`session.cpp`](../../libmicrocodex/sessions/session.cpp), add a `Session::apply()` for the struct. The
   build fails until you do. `apply(const StopBackgroundCommand&)` is a short
   one to copy.
3. If it needs the agent to be idle, leave the command's `.during_turn` unset.
   If it is slow, run it on the worker thread, as `CompactConversation` does.
4. Show the result with an event that both front ends already draw, such as
   `Notice`, `Error` or `Draft`, or with `openPicker()`.

### A new kind of dialog

A picker chooses one row. Suppose a `/tags` command should let the user tick
several rows with Space and apply them with Enter. That is a new effect, such
as `OpenChecklist`, that every front end has to show. Give `SessionView` a
function for it next to `openPicker()`. In `serve.cpp`, that function prints
an event with the rows, and the client sends the full line back. In `ui.cpp`,
the dialog also needs its own keys and drawing. Follow `picker_` and handle
the new dialog in the same places:

| Place in `TerminalUi` | What to add |
|---|---|
| Members | The open dialog, as a `std::optional` like `picker_`: its rows, the selected row and the ticks. |
| The `SessionView` function, like `openPicker()` | Open it. Handle an empty list and a selected row that is out of range here, before any key can use them. |
| `handleKey()` | Send it every key while it is open, except the ones that quit, redraw or scroll. |
| A key handler, like `handlePickerKey()` | Change the selected row and the ticks. Esc closes the dialog without applying anything. Enter closes it and calls `runCommand()` with the full line, such as `/tags docs tests`. |
| `overlayLines()` | Return the rows to draw. |
| `footerLine()` | Show the keys that work in the dialog. |
| `loop()` | Pass `false` to `session_.update()` while the dialog is open. Otherwise a background command that ends would start a turn under it. |

As with a picker, the command itself still checks the values and returns the
effect that applies them. Key handlers only change state, and `render()` draws
it; see
[state, events and a reducer](../concepts/terminal-ui.md#state-events-and-a-reducer).
