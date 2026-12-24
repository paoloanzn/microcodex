# Tests

The suite is a black-box contract test for the built `microcodex` executable.
It uses an isolated credentials directory and a pure-Ruby loopback HTTP server,
so it never reads the user's Codex credentials or contacts a remote API. The
fixture uses only Ruby's standard library and has no package dependencies.

Run all tests:

```sh
make test
```

Run one numbered test file:

```sh
sh tests/run.sh tests/003-tool-loop.sh
```

With more than one file, the files run in parallel, each in its own work
directory, and their output is printed in file order once all have finished.
Cases within a file still run in order, since they build on each other. By
default as many files run at once as there are processors;
`MICROCODEX_TEST_JOBS=1` runs them one at a time. Each run records how long
every file took in `build/test-durations`, and the next run starts the slowest
files first, and new files before those.

Keep the disposable work directory after a run:

```sh
MICROCODEX_TEST_KEEP=1 sh tests/run.sh
```

`MICROCODEX_TEST_WORKDIR=/path` selects a reusable parent directory. Each run
creates and keeps a new `run.XXXXXX` child beneath it.

## What the harness tests

`tests/run.sh` builds the production executable and starts
`tests/mock-server.rb` for API scenarios. Every case runs the real CLI and
compares all three observable process results:

- exit status;
- stdout, byte for byte;
- stderr, byte for byte.

The mock server also validates the authenticated model-catalog and Responses
requests before replying. Its scenarios cover dynamic context limits, streamed
text, an HTTP error, and a complete two-request tool loop in which the model
asks the real `write` tool to change the test working directory. This verifies
the CLI, credential loading, request construction, SSE handling, tool
execution, transcript replay, and final output together.
`tests/009-transient-errors.sh` exercises retry behavior. The fixture closes a
socket before sending headers or partway through a declared response body,
and can return HTTP 503 on selected attempts. The tests check the retry
delays, compare the requests sent after a tool call, and verify that recovery
leaves one clean saved turn. A rate limit is waited out for as long as the
server asks.
Login scenarios make the mock server refuse the saved token and play the login
server too, through `MICROCODEX_OAUTH_ISSUER`. They check that the login is
renewed at startup and during a turn, that two processes renew it once between
them, that nothing else in `auth.json` changes, and that a token response
over 1 MiB is rejected without printing its contents.
The Anthropic cases in `002-prompt.sh` drive the loopback PKCE callback and
refresh against the same fake issuer, with a separate `anthropic.json`. The
mock Claude Code selector checks the startup request, newest enabled Opus,
explicit and saved choices, context limits and offline fallback. Effort tests
check model-specific CLI and environment validation, the `/effort` picker,
and how switching models adjusts or disables effort for later turns.
The server independently checks the Unicode prompt fingerprint and normalized
request checksum, signed thinking, multiline tool arguments, parallel results,
post-tool retries, compaction and resume. A `max_tokens` stop in a fragmented
tool input preserves only the partial answer. A `serve` receipt checks cumulative
token counts across a failed tool and a cached reply. Mixed-home cases verify
that each provider gets its own instructions, skills and credentials, and
that Claude never falls back to `AGENTS.md`. The hook suite approves and
runs commands in both homes and project layers, checking separate trust logs.
The tool cases also verify that bash sees exports loaded from the user's shell
startup file. PTY-driven interruption cases exercise the real termbox UI and
prove that both partial assistant output and interrupted function calls are
replayed when the user sends `continue`.
Conversation scenarios also cover durable JSONL turns, listing and walking
saved history, identical IDs in both homes, misplaced provider metadata,
exact replay after resume, which conversation `--continue` picks, a turn
whose process is killed, compaction checkpoints, and the
invariant that compaction never removes the durable transcript.
Workspace snapshot scenarios drive `/rewind` and `/fork` through the real UI
in a scratch git repository: a rewind that restores a file the edit tool
changed, and a chat-only fork into a new conversation file. Every other case
runs inside this repository, so `tests/run.sh` sets
`MICROCODEX_WORKSPACE_SNAPSHOTS=0` and only these cases turn it back on.
`tests/run.sh` puts a stand-in for `gh` first on `PATH`, so no case asks GitHub
about a pull request. It prints the file that `TEST_PULL_REQUEST_FILE` names.
Serve scenarios drive `microcodex serve` through stdin and compare its JSON
event lines: a tool turn with edit display data, rejected commands, an
interrupt sent on stdin followed by a turn that continues the conversation, and
steering messages read after a tool call or sent as the next turn. A case in a
git repository checks the receipt of a turn whose commands changed files and
failed, and that the model does not get it. One case
sends the requests of the terminal UI's slash command case through `serve`:
the mock server's `slash-commands` scenario checks both, so the two front ends
cannot drift apart.
Background command scenarios cover all three modes: a one-shot turn that hears
that a command ended, `serve` and the terminal UI starting a turn for one that
ends while they are idle, `/ps` stopping one, and no command or output file
left after MicroCodex exits, also when its terminal hangs up.
Sub-agent scenarios run the real `agent` tool: the mock server answers the
parent and the MicroCodex process it starts in turn, through a first task and
a follow-up that resumes the sub-agent. Another case sends `SIGTERM` to a
headless parent while its sub-agent runs a command, and checks that the
command is gone when the parent exits.

The production servers are unchanged by default. The runner sets
`MICROCODEX_API_ENDPOINT` and `MICROCODEX_OAUTH_ISSUER` only for child
processes that use fake credentials. Do not point them at an untrusted server
while using real credentials: it receives the access or refresh token.

## Writing a case

Numbered test files are sourced by `tests/run.sh`. A case supplies expected
stdout on standard input and expected stderr on file descriptor 3:

```sh
expect_process "T4.1: example" 0 command arg <<'STDOUT' 3<<'STDERR'
normal output
STDOUT
diagnostic output
STDERR
```

Use `run_with_mock SCENARIO ...` when the command should talk to the local API
fixture. Add the scenario to `tests/mock-server.rb`, validate stable request
properties there, and avoid matching UUIDs or other per-run values.

## Footprint check

`make footprint` checks the size of the executable and the peak memory of a
session against the budgets at the top of `tests/footprint.sh`. It reuses the
mock server's scenarios, and `tests/peak-rss.c` measures the memory.
`default-model` and `anthropic-default-model` include catalog discovery and
use the same prompt and streamed reply without tool calls. `tool-finish-order`
exercises OpenAI parallel commands; `anthropic-parallel` exercises signed
thinking, two concurrent reads and the follow-up reply. Both Anthropic
scenarios use the default `.claude` directory in an isolated home.
`make footprint FOOTPRINT_BASE=origin/main` also builds that commit in a
temporary worktree and fails on too much growth over it. CI runs the check on
every push and pull request; see
[footprint budgets](../docs/development/ci-and-releases.md#footprint-budgets).
