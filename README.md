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

`--continue` picks up the last conversation of the current directory. In a
session, `/resume` lists the earlier ones.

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
rejected with an error. The value is sent to the API as the request's
`reasoning.effort` field, the same field the official Codex client uses.

> [!WARNING]
> MicroCodex is not a sandbox. Before starting the user's shell, it applies a
> simple lexical denylist that blocks forced file removal (`rm -f`/`rm -rf`),
> `git reset --hard`, forced `git clean`, `git checkout --`, disk-formatting
> tools, and shutdown commands. This guard is not a shell parser and is not a
> complete security boundary: commands that do not match the denylist and all
> file operations run with the same permissions as the MicroCodex process.

### Instructions

Instructions for every project go in `$CODEX_HOME/AGENTS.md`, or
`~/.codex/AGENTS.md` when `CODEX_HOME` is unset, the same file Codex reads.
`AGENTS.override.md` in the same directory takes its place when it exists.
Instructions for one project go in `AGENTS.md` files in the project, from the
root of its git repository down to the directory you work in. The files are
read at startup and sent with every request; at most 32 KiB of each is used.

### Using Codex skills

MicroCodex discovers the same filesystem skills installed for Codex under
`$CODEX_HOME/skills`, or `~/.codex/skills` when `CODEX_HOME` is unset. Each
skill must have a `SKILL.md` with YAML frontmatter containing a `name` and
`description`. Skill metadata is added to the agent instructions at session
startup; the complete skill is read only when its name or description matches
the task.

### Command hooks

Use `/hooks` to review commands from `$CODEX_HOME/hooks.json` and project
`.codex/hooks.json` files. Each command needs explicit approval before it
can run. MicroCodex supports `SessionStart`, `UserPromptSubmit`, `PreToolUse`,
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

### Compact build

Run `make packed` to build `build/packed/microcodex`. The usual release
executable stays in place. The build verifies the original bytes and checks
that both programs print the same help before replacing the compact copy.

- On Linux x86-64 and ARM64, build with Zig 0.14.1, Zopfli and curl.
  The first build downloads and verifies [libdeflate 1.27](https://github.com/ebiggers/libdeflate/releases/tag/v1.27)
  and caches its source archive in `build/packed/`.
  The build normalizes relative branch targets and compresses the executable
  in independent 128 KiB blocks. The standalone launcher restores one block
  at a time, then Linux loads the original executable on demand. Sub-agents
  reuse it through `/proc/self/exe`.
- On Apple Silicon, build on an APFS volume that supports compression. macOS
  decompresses blocks on demand. The signed executable runs as an ordinary
  user without a helper, extra mount or temporary executable. Its logical
  size stays the same. A byte-only copy loses the disk savings, so apply
  compression on the destination volume.

The Linux launcher needs `/proc` and a writable, executable filesystem with
`O_TMPFILE` support at `$TMPDIR` (default `/tmp`). Each independent launch
uses temporary space equal to the uncompressed executable until the last
process using it exits. Linux removes it automatically. Prefer disk-backed
storage when RAM is tight. On tmpfs the entire temporary file consumes
memory even when only some pages count toward process RSS. Tools that read
the kernel process name may show an inode number instead of `microcodex`.

Run `make test-packed` for the application suite and `make footprint PACKED=1`
for size and peak memory. Add `FOOTPRINT_BASE=origin/main` to compare against
the base release under the same growth limits. Linux and Apple Silicon CI
also compare the compact build with the ordinary release from the same
commit. These checks cover process RSS. See the [standalone measurements](tests/TESTS.md#standalone-demand-paging)
for filesystem and kernel memory costs.

### Demand-paged Linux image

On a Linux host with 4 KiB pages, install `squashfs-tools` and Zig 0.14.1,
then run `make paged`. It builds `build/paged/microcodex.squashfs`. The image
contains the byte-identical static release in independent 4 KiB XZ blocks.
Linux decompresses blocks on demand and shares cached pages across launches.
There is no temporary executable or userspace decoder at runtime.

The image needs a read-only mount. It suits machines where an administrator
can set up the mount once and leave it in place. Direct I/O and disabling
read-ahead on the dedicated loop device matter for memory use. Loading
kernel modules or allocating a decoder per CPU can exceed the 5% growth
limit. See [mount instructions and measurements](tests/TESTS.md#demand-paged-linux-image)
before choosing this build. If you need one Linux executable with no
mount or unpacking step, use `make static`. We have yet to verify a
compressed standalone Linux build within the 5% total-memory limit.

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
