# MicroCodex for macOS

MicroCodex is a native Mac app for the [MicroCodex CLI](../README.md). It uses the same login, tools, and conversations as the terminal.

## Quickstart

On macOS 15 or later, install the nightly build:

```shell
curl -fsSL https://github.com/paoloanzn/microcodex/releases/download/nightly/install.sh | MICROCODEX_RELEASE=nightly sh
```

The installer puts the app in `~/Applications` and the CLI in `~/.local/bin`. Sign in and open the app:

```shell
microcodex login
microcodex --ui
```

You can also open MicroCodex from Finder. Press ⌘O to choose a trusted folder, then ask a question or type `/` to see the available commands. Use the paperclip, or drop files on the message, to attach images.

## Building from source

From the repository root, with the submodules initialized and the macOS 26 SDK or newer installed:

```shell
make
macos/build-app.sh
MICROCODEX_APP_DIR="$PWD/macos/.build" build/microcodex --ui
```

The app runs [`microcodex serve`](../docs/reference/cli.md#serve). To use a different build from Finder, choose **File → Choose MicroCodex Executable…**.
