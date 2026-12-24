<p align="center"><strong>MicroCodex</strong> is an ultra-lightweight coding agent that runs locally in your terminal.
<p align="center">
  <img src="assets/microcodex-splash-1.png" alt="MicroCodex splash" width="60%" />
</p>
</br>
MicroCodex is written in C++23 and provides one-shot prompts, an interactive terminal UI, local coding tools, durable conversations, and automatic context compaction.
</p>

---

## Quickstart

### Installing and running MicroCodex

Run the following on Mac or Linux to install MicroCodex:

```shell
curl -fsSL https://github.com/paoloanzn/microcodex/releases/latest/download/install.sh | sh
```

Then simply run `microcodex login` to sign in, followed by `microcodex` to get started.

<details>
<summary>You can also go to the <a href="https://github.com/paoloanzn/microcodex/releases/latest">latest GitHub Release</a> and download the appropriate binary for your platform.</summary>

Each GitHub Release contains these executables:

- macOS
  - Apple Silicon/arm64: `microcodex-aarch64-apple-darwin.tar.gz`
  - x86_64: `microcodex-x86_64-apple-darwin.tar.gz`
- Linux
  - x86_64: `microcodex-x86_64-unknown-linux-gnu.tar.gz`
  - arm64: `microcodex-aarch64-unknown-linux-gnu.tar.gz`

Each archive contains a single entry with the platform baked into the name (for example, `microcodex-aarch64-apple-darwin`), so you likely want to rename it to `microcodex` after extracting it.

</details>

The installer selects the native build for the current architecture.

To install a specific release, set `MICROCODEX_RELEASE`:

```shell
curl -fsSL https://github.com/paoloanzn/microcodex/releases/latest/download/install.sh | MICROCODEX_RELEASE=v0.1.0 sh
```

### Using MicroCodex with your ChatGPT plan

Run `microcodex login` and open the displayed URL in your browser. On a remote or headless machine, run `microcodex login --device-auth` and enter the displayed one-time code at the verification URL. MicroCodex stores the resulting OAuth credentials under `$CODEX_HOME`, or `~/.codex` when `CODEX_HOME` is unset.

You can then start an interactive session or pass a one-shot prompt:

```shell
microcodex
microcodex "Find the failing test, fix it, and run the relevant test suite"
microcodex --continue
```

### Using MicroCodex with Claude Pro or Max

```shell
microcodex login anthropic
microcodex --provider anthropic
microcodex --provider anthropic --model claude-sonnet-5-6 "Review this diff"
microcodex logout anthropic
```

Open the login URL in a browser on the same machine. The Anthropic login is
stored separately in `$CLAUDE_CONFIG_DIR/anthropic.json` (default `~/.claude/anthropic.json`).
Anthropic conversations, skills and global instructions use the same Claude
config directory. OpenAI keeps using `$CODEX_HOME` (default `~/.codex`).
This is unofficial subscription support based on [Pi Black](https://github.com/paoloanzn/pi-black),
pinned to Claude Code protocol `2.1.332`. Changes to the service may break it.
It uses OAuth, not an API key.

### Choosing a provider and continuing a conversation

OpenAI is the default, including for `list`, `show`, `resume` and `--continue`.
Each command looks only in the selected provider's home. To work with Claude
history, put `--provider anthropic` before the command:

```shell
microcodex --provider anthropic list
microcodex --provider anthropic show ID
microcodex --provider anthropic resume ID
microcodex --provider anthropic --continue
```

`--continue` picks the most recent conversation in the current directory.
Resume keeps the saved model unless you pass `--model`. New Anthropic sessions
start on the newest enabled Opus in the Claude Code model picker, or
`claude-opus-5-6` if the catalog is unavailable. Neither a model name nor a
conversation ID selects a provider. `/resume` and `/model` stay with the
current provider.

Servers and long waits, such as "tell me when CI is done", run in the
background: you can go on working, and the model picks up when the command
ends. `/ps` lists the running ones and stops them.

To choose how hard the model thinks, pass `--effort` or set `MICROCODEX_EFFORT`
(the flag wins when both are given):

```shell
microcodex --effort high "Find the failing test, fix it, and run the relevant test suite"
```

Use `/effort` to see the levels available for the current model. Anthropic
models can offer `low`, `medium`, `high`, `xhigh` and `max`. Some offer fewer
levels or no adjustable effort. OpenAI also accepts `none`, `minimal`, `ultra`
and `persistent`. The default is `medium` where supported. Unsupported values
are rejected. See the [CLI reference](docs/reference/cli.md) for details.

> [!WARNING]
> MicroCodex is not a sandbox. Before starting the user's shell, it applies a
> simple lexical denylist that blocks forced file removal (`rm -f`/`rm -rf`),
> `git reset --hard`, forced `git clean`, `git checkout --`, disk-formatting
> tools, and shutdown commands. This guard is not a shell parser and is not a
> complete security boundary: commands that do not match the denylist and all
> file operations run with the same permissions as the MicroCodex process.

### Instructions

| Provider | Global instructions | Project instructions |
|---|---|---|
| OpenAI | `$CODEX_HOME/AGENTS.md` (default `~/.codex/AGENTS.md`) | `AGENTS.md` |
| Anthropic | `$CLAUDE_CONFIG_DIR/CLAUDE.md` (default `~/.claude/CLAUDE.md`) | `CLAUDE.md` |

OpenAI uses a nonblank `AGENTS.override.md` instead of `AGENTS.md` in the
same directory. Neither provider falls back to the other's files. MicroCodex
reads global instructions first, then project files from the Git root down to
the working directory. It reads them at startup and sends up to 32 KiB of
each with every request.

### Using skills

MicroCodex discovers skills under the selected provider's `skills/` folder:
`$CODEX_HOME/skills` for OpenAI and `$CLAUDE_CONFIG_DIR/skills` for Anthropic. Each
skill must have a `SKILL.md` with YAML frontmatter containing a `name` and
`description`. Skill metadata is added to the agent instructions at session
startup; the complete skill is read only when its name or description matches
the task.

### Command hooks

Use `/hooks` to review commands from `hooks.json` in the provider home and
project `.codex/hooks.json` (OpenAI) or `.claude/hooks.json` (Anthropic).
Each command needs explicit approval before it can run. MicroCodex supports `SessionStart`, `UserPromptSubmit`, `PreToolUse`,
`PostToolUse` and `Stop`. See [command hooks](docs/reference/cli.md#command-hooks)
for an example, trust settings and differences from Codex.

### Building from source

Building requires a C++23 compiler and `make`. TLS comes from BearSSL, vendored as a git submodule with termbox2 and md4c.

```shell
git clone --recurse-submodules https://github.com/paoloanzn/microcodex.git
cd microcodex
make
```

The executable is written to `build/microcodex`. Run the test suite with `make test`.

`make` links the system's C and C++ libraries. The Linux release executables come from `make static` instead: one static file on musl and LLVM's libc++, which loads no shared library and so keeps a session's memory around 1 MiB. It needs [zig](https://ziglang.org) 0.14.1 for its bundled clang (`make static ZIG=/path/to/zig` when `zig` is not on `PATH`) and writes `build/static/microcodex`; `make test-static` tests it.

## Known bugs and issues

- [View all issues](https://github.com/paoloanzn/microcodex/issues)
- MCP support is not implemented yet.
- The bash safety gate is a lexical denylist, not a complete safe-command policy or sandbox; indirect or unrecognized destructive commands may not be blocked.

## Docs

- [**CLI usage**](#using-microcodex-with-your-chatgpt-plan)
- [**Installing & building**](#installing-and-running-microcodex)
- [**Tests**](tests/TESTS.md)
- [**Full documentation**](docs/README.md): architecture, data structures, file formats and the command-line reference

This repository is licensed under the [Apache-2.0 License](LICENSE).
