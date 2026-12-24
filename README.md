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
microcodex --provider anthropic --model claude-opus-4-6 "Review this diff"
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

`--provider openai` is the default for new conversations. `--provider anthropic`
starts on `claude-sonnet-4-6`. Model names never select a provider. `resume ID`
and `--continue` restore the saved provider. Passing `--provider` to `--continue`
chooses that provider's most recent conversation in the current directory.
In a session, `/resume` and `/model` stay with the current provider.

Servers and long waits, such as "tell me when CI is done", run in the
background: you can go on working, and the model picks up when the command
ends. `/ps` lists the running ones and stops them.

To choose how hard the model thinks, pass `--effort` or set `MICROCODEX_EFFORT`
(the flag wins when both are given):

```shell
microcodex --effort high "Find the failing test, fix it, and run the relevant test suite"
```

Accepted values are `none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`,
`ultra`, and `persistent`; the default is `medium`. Empty or unknown values are
rejected with an error. OpenAI uses `reasoning.effort`; Anthropic uses adaptive
thinking with `output_config.effort`. See the [CLI reference](docs/reference/cli.md) for mappings.

> [!WARNING]
> MicroCodex is not a sandbox. Before starting the user's shell, it applies a
> simple lexical denylist that blocks forced file removal (`rm -f`/`rm -rf`),
> `git reset --hard`, forced `git clean`, `git checkout --`, disk-formatting
> tools, and shutdown commands. This guard is not a shell parser and is not a
> complete security boundary: commands that do not match the denylist and all
> file operations run with the same permissions as the MicroCodex process.

### Instructions

For OpenAI, global instructions go in `$CODEX_HOME/AGENTS.md` (default
`~/.codex/AGENTS.md`). Anthropic looks in `$CLAUDE_CONFIG_DIR` (default
`~/.claude`) and prefers `CLAUDE.md` over `AGENTS.md` there and in the project.
Where `AGENTS.md` is used, `AGENTS.override.md` in the same directory takes
its place when it exists.
Instructions for one project go in `AGENTS.md` files in the project, from the
root of its git repository down to the directory you work in. The files are
read at startup and sent with every request; at most 32 KiB of each is used.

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
