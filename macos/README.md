# MicroCodex for macOS

An optional SwiftUI front end for [`microcodex serve`](../docs/reference/cli.md#serve).
Build with Swift 6.2 or newer and the macOS 26 SDK or newer. The app runs on
macOS 15 and later with a CLI supporting the `commands` and `status` events.
The floating composer uses native Liquid Glass on macOS 26 and later, with a
material fallback on macOS 15. Motion follows the system Reduce Motion setting.
The default CLI build, installation and release do not include this app.

## Run from this checkout

From the repository root, with the submodules initialized:

```sh
make
build/microcodex login  # only if you haven't signed in already
macos/build-app.sh
open --env MICROCODEX_BIN="$PWD/build/microcodex" macos/.build/MicroCodex.app
```

If the CLI linker reports `Unsupported stack probing method` with stale LLVM
objects, rebuild the CLI without link-time optimization:
`make -B OPTIMIZATION=-Os build/microcodex`.

Use the local, ad-hoc signed bundle for UI testing. The script links against
Apple’s installed SDK while keeping the minimum OS at 15. Some SwiftPM versions
report the deployment target as the SDK when using `swift run`, which can
cause macOS to render older window controls.

The app doesn't bundle the CLI. Use **File → Choose MicroCodex Executable…**
to select `build/microcodex`. The app looks for `MICROCODEX_BIN` first, then your
saved choice, then `microcodex` on PATH, in `~/.local/bin`, `/opt/homebrew/bin`
and `/usr/local/bin`. Finder doesn't inherit your terminal's environment. If you
use a custom `CODEX_HOME` or other environment settings, launch from your shell.

## Working with a project

Choose a trusted folder (⌘O). MicroCodex runs with your permissions, can edit
files and run shell commands, and is **not sandboxed**. Each workspace uses one
local CLI subprocess over stdin/stdout. The CLI handles sign-in credentials,
instructions, skills, hooks, tools, model calls and saved conversations. The app
stores recent folder paths and the executable selection in macOS preferences.

- Start a chat with ⌘N or search the sidebar for a previous chat in this folder.
  The server supplies recent messages when resuming; it may omit older turns.
- Focus the composer with ⌘L. Return sends; Shift-Return inserts a newline.
  Use macOS Dictation in this field for voice input. Up and Down recall messages
  from an empty composer. Sending while the agent works steers the current turn.
- Type `/` or press ⌘K in an empty composer to browse server commands. Use the
  arrow keys, Tab to complete, or Return to run. The Chat menu also lists them.
  Commands with options use the same list above the composer. Click a row or
  press Return to choose; Esc dismisses the list. Click the model name or type
  `/model` to change it. Use `/effort` and `/context` for the other settings.
- Expand a tool call for its arguments, output and available edit hunks. Use
  `/rewind` or `/fork` to choose an earlier message and, when available, whether
  to restore files too. **Chat only** is the default in the app. Choosing
  **Chat and files** can overwrite later changes.
- Esc or ⌘. interrupts active work. Use `/ps` to inspect or stop background
  commands before switching folders. `/quit` ends the current server session.

## Tests

```sh
swift test --package-path macos
# After building the CLI: also exercise a real serve session with the repo's
# Ruby loopback fixture, temporary credentials and an isolated project.
MICROCODEX_INTEGRATION=1 swift test --package-path macos
```
