# Adding a slash command

This guide adds `/draft <text>` to the interactive composer. Typing `/draft
review the diff` and pressing Enter leaves `review the diff` ready to edit;
it does not send a message. `/draft` is a worked example, not a built-in
command. For a command that needs a UI of its own, see [how `/effort` opens
a picker](#reuse-the-picker-effort-and-model) and [when to add a new
interaction](#when-the-picker-is-not-enough).

Use a slash command for something the **user** asks the interactive session
to do. If the **model** should be able to request the operation during a
turn, [add a tool](adding-a-tool.md) instead. Slash commands are not CLI
flags: `microcodex '/draft hello'` runs a prompt, not a composer command.

## 1. Decide what Enter should do

Design the typed form first. Decide what happens with an argument, without
one, and while a turn is running. Then look for an existing `CommandEffect`
in [`src/frontends/slash-command.h`](../../src/frontends/slash-command.h) that expresses the result.
For `/draft` the choices are:

| Input or condition | Result | Who implements it |
|---|---|---|
| `/draft review the diff` | Replace the composer text and put the cursor at the end. | The command returns `SetComposerText`; the UI already handles it. |
| `/draft` | Show how to supply the missing text. | The command returns `ShowError`. |
| A turn is running | Refuse the command. | The registry enforces the default `availableDuringTurn() == false`. |

`run()` gets the argument text and a read-only `CommandSnapshot`. It returns
**effects**: descriptions of what the UI should do, in order. Don't draw,
perform I/O, or keep mutable state in the command. Read agent settings from
`snapshot.agent` when present. During a turn the worker owns the agent and
that field is empty. Only opt into `availableDuringTurn()` if the action is
safe then, as `/quit` is; opting in does not make agent settings available.

## 2. Implement and register the command

Put this class beside `EffortCommand` in the anonymous namespace of
[`src/frontends/slash-command.cpp`](../../src/frontends/slash-command.cpp). The file already imports
`CommandEffect` and `CommandSnapshot` there.

```cpp
class DraftCommand final : public microcodex::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "draft"; }
    [[nodiscard]] std::string_view description() const override { return "Put text in the composer without sending it"; }
    [[nodiscard]] std::string_view argumentHint() const override { return "<text>"; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& /*snapshot*/) const override {
        if (arguments.empty()) return {microcodex::ShowError{"Usage: /draft <text>"}};
        return {microcodex::SetComposerText{std::string(arguments)}};
    }
};
```

The registry splits at the first whitespace after the name and trims the
remaining text. It does not split that text into words or interpret quotes.
An empty `argumentHint()` makes the registry reject **any** arguments; a
nonempty hint allows arguments but doesn't require or validate them. That's
why `/draft` checks for empty input itself. The effect owns a `std::string`
because the argument view need not survive dispatch.

Add one entry to the initializer list in `makeBuiltinSlashCommands()`:

```cpp
std::shared_ptr<const SlashCommand>(std::make_shared<DraftCommand>()),
```

Use a unique, nonempty name made of `a`–`z`, `0`–`9` and `-`, without the
leading slash. The registry rejects invalid and duplicate names. Registration
also adds the command to the completion menu, in list order. Tab on `/dr`
completes `/draft ` so the user can type the argument; Enter on the same
menu entry runs `/draft` with no argument.

No change to `src/frontends/ui.cpp` is needed. Its `runCommand()` clears the composer
*before* applying the effects, so the draft replaces the submitted line and
survives the redraw. A submitted line that doesn't name a registered command
(such as `/etc/hosts is fine`) still goes through the normal message path.

## Reuse the picker: `/effort` and `/model`

If the user needs to **choose one value**, the picker is already implemented.
Give the command two forms: `/effort high` applies a value; `/effort` helps
the user construct that same command. The completion menu chooses a command;
the picker it opens chooses an argument.

Here is the no-argument branch of `EffortCommand::run()`:

```cpp
if (arguments.empty()) {
    const std::string_view current = snapshot.agent ? snapshot.agent->reasoning_effort : std::string_view{};
    microcodex::OpenPicker picker{.title = "Reasoning effort", .options = {}, .selected = 0};
    for (const std::string_view level : microcodex::reasoningEffortValues()) {
        if (level == current) picker.selected = picker.options.size();
        picker.options.push_back({
            .label = std::string(level),
            .description = level == current ? "current" : "",
            .command = "/effort " + std::string(level),
        });
    }
    return {std::move(picker)};
}
```

`label` and `description` are for display. `command` is the **full line to
run on Enter**, not a callback. `selected` is a zero-based index: setting it
before appending the current level highlights that row. For a dynamic list,
follow `ModelCommand`: it takes the choices from `snapshot.agent->models`
and returns `ShowError` if status or the catalog is unavailable. An empty
`OpenPicker` is ignored by the UI, so it won't tell the user what's wrong.

Once the picker opens, the command's job is done until the user chooses:

1. In [`src/frontends/ui.cpp`](../../src/frontends/ui.cpp), `applyCommandEffect()` stores the picker in
   `UiState::picker`. `overlayLines()` reads it to draw the rows.
2. `handlePickerKey()` moves the selection with Up/Down. Esc or Ctrl-C
   closes the picker without applying anything. Enter takes the selected
   line, closes the picker, and passes the line to `runCommand()` with a
   fresh snapshot.
3. Choosing **high** now follows the exact path of typing `/effort high`.
   `EffortCommand` checks `validateReasoningEffort()` and returns `ShowError`
   on failure. On success it returns `UpdateApi` with a function that captures
   `level = std::string(arguments)` by value and calls
   `CodexApi::setReasoningEffort(level)`. The UI refuses that effect during
   a turn; otherwise it runs the function and shows the returned success text
   as a notice or the error text as an error.

For a new picker command, supply the title, rows and command lines; keep
validation and the action in the argument-taking branch. That gives typed
input and picker selection the same behavior without a command-specific
key handler, renderer or API call in the picker.

## When the picker is not enough

Suppose a proposed `/tags` command needs Space to toggle **several** rows
and Enter to apply them together. `OpenPicker` commits a single row on
Enter. This is a new interaction, not a reason for `src/frontends/ui.cpp` to check whether
the command name is `tags`. Use the existing picker as a map for the change:

1. **Describe what to open.** In `src/frontends/slash-command.h`, define a data type such
   as `OpenChecklist` holding a title, choices and initial selections. Add it
   to the `CommandEffect` variant. Have `/tags` return that effect. Keep
   termbox keys, drawing code and live UI state out of the command.
2. **Give the UI ownership.** In `src/frontends/ui.cpp`, add state to `UiState` for the
   active checklist, focused row and checked rows. Add a case to the
   `std::visit` in `applyCommandEffect()` that initializes this state. Decide
   how to handle an empty list and an out-of-range initial selection before
   any key handler indexes it. Only one modal should own input at a time.
3. **Draw from state.** Extend `overlayLines()` to return `StyledLine` rows
   for focus and check marks. Let `render()` place them in the available
   space and update `Overlay` and `footerLine()` so the advertised keys match
   the interaction. Key handlers change state and mark it `dirty`; they
   don't draw directly.
4. **Route keys and commit once.** In `handleKey()`, give the active modal
   first chance at keys, before the completion menu or composer. Follow
   `handlePickerKey()` for cancel, quit, redraw and scrolling. Space should
   change only the pending selection; Esc should discard it. On Enter,
   build the typed form (for example `/tags docs tests`), close the modal,
   then call `runCommand()`. The command still owns validation and the final
   effect. As in the picker, report an unrecognized selection as an error;
   don't submit it as a model prompt.

`OpenChecklist` and `/tags` are design examples, not existing types or
commands. For the state and rendering rules behind these steps, see
[State, events and a reducer](../concepts/terminal-ui.md#state-events-and-a-reducer).

## Test through the composer

Start with a [working build](../../CONTRIBUTING.md#development-setup) and
Ruby. [`tests/slash-commands-ui.rb`](../../tests/slash-commands-ui.rb) drives
the real interactive executable through a pseudoterminal. The `slash-commands`
scenario in [`tests/mock-server.rb`](../../tests/mock-server.rb) checks what
the *next request* contains. This tests the effect of a key sequence without
depending on terminal colors or escape sequences in the output.

For `/draft`, replace the driver's `type.call("third\r")` immediately after
`/new` with these two lines:

```ruby
type.call("/draft thi\r")
type.call("rd\r")
```

Keep the mock's existing assertion: the first message in the new conversation
must be exactly `third`. Sending `/draft thi` to the model, submitting `thi`
prematurely, or putting the cursor at the start would all fail that check.
Run the focused test from the repository root:

```sh
sh tests/run.sh tests/011-slash-commands.sh
```

For a picker, use the driver's `/effort` sequence as a template: Enter opens
it on the current value, Down then Enter chooses `high`, and the mock checks
`reasoning.effort` on the next request. Also test direct entry, a rejected
argument, and cancellation: move off the current row, cancel, then verify the
next request still uses the original setting. For a custom modal, exercise
its distinctive behavior too (for a checklist, toggle two rows and confirm
both, then reopen and cancel an edit).

When shipping a command, add its forms, effects and availability during a
turn to the [slash commands reference](../reference/cli.md#slash-commands)
and run the [contributor checks](../../CONTRIBUTING.md#making-changes).
