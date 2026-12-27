# Adding a slash command

This guide adds a command named `/draft` that puts text in the composer
without sending it. Read
[slash commands](../concepts/terminal-ui.md#slash-commands) first: a command
is a function that calls the `Session` and returns a text to show or an error.
The same function serves the terminal UI and [`serve`](../reference/cli.md#serve).
Steps 1 and 2 below write the function and register it. Step 3 tests the command
in the real UI.

## Before you start

- A working build (`make`) and test run (`make test`). See
  [CONTRIBUTING.md](../../CONTRIBUTING.md#development-setup).
- Ruby, which the test suite's mock server and UI drivers need.

Check that a slash command is what you need. It is for something the **user**
asks an interactive session to do. For something the **model** should be able to
do during a turn, [add a tool](adding-a-tool.md) instead.

A command must follow these rules. The reasons are in
[rules for commands](../concepts/terminal-ui.md#rules-for-commands):

- **It keeps no state between calls** and draws nothing. Both belong to
  `Session` and the front ends.
- **It is quick.** It runs between two frames, so reading a file or calling
  the network would freeze the screen.
- **It checks its own arguments.** They arrive as one piece of text, exactly
  as the user typed it. Return an error when they are wrong.

## 1. Write the function

Decide what each form of the command does before writing code. `/draft` has
two:

| The user types | What happens |
|---|---|
| `/draft review the diff` | The composer holds `review the diff`, ready to edit. |
| `/draft` | An error shows how to use the command. |

Add the function to [`builtin_commands.cpp`](../../libmicrocodex/sessions/builtin_commands.cpp),
next to the other `…Command()` functions:

```cpp
CommandResult draftCommand(const std::string_view arguments, Session& session) {
    if (arguments.empty()) return std::unexpected("Usage: /draft <text>");
    session.setDraft(std::string(arguments));
    return {};
}
```

- `arguments` is the text after the name, without the spaces around it. For
  `/draft review the diff` it is `review the diff`. It is not split into
  words, and quotes have no special meaning.
- `session` does the work. These cover most commands, and the others are listed
  under [what a command can do](../concepts/terminal-ui.md#what-a-command-can-do):

| To do this | Write | Used by |
|---|---|---|
| Show some text | `return text;` or `return std::unexpected(text);` | `/status` |
| Fill in the composer | `session.setDraft()` | `/draft` in this guide |
| Let the user choose one value from a list | `session.openPicker()` | `/effort` |
| Change a setting of the agent | `session.agent()` | `/effort high` |

An empty text, `return {};`, shows nothing.

## 2. Register the command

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

## 3. Add a test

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

## 4. Check and document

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

Each built-in command below shows how to handle one way a command can differ
from `/draft`.

### Reading the agent's state

`session.agent().status()` returns the model, the effort, the context size and
the list of models. `/status` does:

```cpp
TRY(agent, session.agent().status());
```

`TRY` returns the error when there is one, and otherwise makes `agent` the
value. The status is refused while a turn runs, because the agent then belongs
to another thread. `session.agent().backgroundCommands()` always works.

### Changing the agent

Call the agent and return the text to show. `/effort high` does this, after
checking the value:

```cpp
TRY_VOID(validateReasoningEffort(arguments, "/effort"));
TRY_VOID(session.agent().setReasoningEffort(std::string(arguments)));
return concat({"Reasoning effort set to ", arguments});
```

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

Open the picker when there are no arguments:

```cpp
if (arguments.empty()) {
    const std::string current = session.agent().reasoningEffort();
    OpenPicker picker{.title = "Reasoning effort"};
    for (const std::string_view level : reasoningEffortValues()) {
        if (level == current) picker.selected = picker.options.size();
        picker.options.push_back({
            .label = std::string(level),
            .description = level == current ? "current" : "",
            .command = "/effort " + std::string(level),
        });
    }
    session.openPicker(std::move(picker));
    return {};
}
```

`.label` and `.description` are what the row shows. `.command` is the line
that Enter runs, exactly as if the user had typed it. Choosing **high** runs
`/effort high`, so the value is checked and applied in one place and the
picker needs no code of its own. `.selected` is the row to start on.

A picker without options does nothing, so return a message instead when the
list can be empty. `/ps` shows `No background command is running`.

To test a picker, follow the `/effort` lines in the driver: open it, move
with `\x1b[B`, press Enter, and check the next request in the mock server.
Also test that closing the picker with Ctrl-C (`\x03`) changes nothing.

### Commands that run during a turn

Set `.during_turn = true`, as `/ps` and `/quit` do. Otherwise the command is
refused with `'/draft' is not available while a turn is running`. Only do so
if the command makes sense then: the agent belongs to another thread, so its
status and its settings are refused until the turn ends.

### Something a session cannot do yet

Add a function to `Session` when a command needs more than the agent and the
existing ones. Do not make `interactive.cpp` or a front end check for a
command's name.

1. Declare it in [`interactive.h`](../../libmicrocodex/sessions/interactive.h), in the part for slash
   commands, and return `std::expected<void, std::string>` if it can fail.
   `newConversation()` is a short one to copy.
2. If it needs the agent to be idle, leave the command's `.during_turn` unset.
   If it is slow, run it on the worker thread, as `compact()` does.
3. Show the result with an event that both front ends already draw, such as
   `Notice`, `Status` or `Draft`, or with `openPicker()`.

A new setting of the agent also needs a function in
[`microcodex.h`](../../libmicrocodex/microcodex.h), so that an application can
start with it.

### A new kind of dialog

A picker chooses one row. Suppose a `/tags` command should let the user tick
several rows with Space and apply them with Enter. Every front end has to show
that. Give `SessionView` a function for it, such as `openChecklist()`, next to
`openPicker()`, and `Session` one that calls it. In `microcodex.h`, add an event
type and a struct with the rows, which `c_api.cpp` fills in. `serve.cpp` prints
that event, and the client sends the full line back. In `session_screen.cpp`,
the dialog also needs its own keys and drawing. Follow `picker_` and handle
the new dialog in the same places:

| Place in `TerminalUi` | What to add |
|---|---|
| Members | The open dialog, as a `std::optional` like `picker_`: its rows, the selected row and the ticks. |
| `handleSessionEvent()`, and a function like `openPicker()` | Open it. Handle an empty list and a selected row that is out of range here, before any key can use them. |
| `handleKey()` | Send it every key while it is open, except the ones that quit, redraw or scroll. |
| A key handler, like `handlePickerKey()` | Change the selected row and the ticks. Esc closes the dialog without applying anything. Enter closes it and calls `runCommand()` with the full line, such as `/tags docs tests`. |
| `overlayLines()` | Return the rows to draw. |
| `footerLine()` | Show the keys that work in the dialog. |
| `loop()` | Pass `false` to `microcodex_session_update()` while the dialog is open. Otherwise a background command that ends would start a turn under it. |

As with a picker, the command itself still checks the values and applies them. Key handlers only change state, and `render()` draws
it; see
[state, events and a reducer](../concepts/terminal-ui.md#state-events-and-a-reducer).
