# Fuzzing

The session fuzzer runs the real terminal UI through random sessions and checks
rules that must hold in every one of them. It finds bugs that nobody thought of
writing a test for: a resize during a redraw, a kill in the middle of a turn, a
connection that drops after a rewind. This page explains how to run it, how to
work on a failure, and how to extend it. The code is `tests/fuzz.rb`, which
needs only Ruby.

It complements the [test suite](../../tests/TESTS.md), which runs on every
change. The fuzzer runs [every night](ci-and-releases.md#nightly-fuzzing) and
by hand.

## Running it

```sh
make fuzz                                  # one minute, from a random seed
make fuzz FUZZ='--seed 7 --seconds 600'    # ten minutes, from seed 7
make fuzz FUZZ='--seed 7 --runs 1'         # only the session of seed 7
ruby tests/fuzz.rb --help                  # every option
```

Each session gets a home directory, a git repository and a temporary directory
of its own, and stand-ins for `gh`, the clipboard programs and the audio
recorders. It does not touch your login, files, clipboard or microphone, and
talks only to a fake model on the loopback interface. The shell commands that the fake model asks for do run for
real. They are a fixed list, `SHELL_COMMANDS`.

## Working on a failure

The fuzzer repeats the first failure of each kind, removes the steps that it
does not need, and saves it under `build/fuzz/<check>-<seed>/`:

| File | Contents |
|---|---|
| `report.txt` | What went wrong, how often it failed, and the command to replay it. |
| `scenario.json` | The session, with one step on each line. Edit it to try a variation. |
| `terminal-N.log` | What the program's Nth start wrote to the terminal. |
| `requests.jsonl` | The requests that the model got. |
| `<id>.jsonl` | The conversation files. |

```sh
ruby tests/fuzz.rb --replay build/fuzz/exit-7/scenario.json --times 10
```

A seed always gives the same steps, but not the same timing: the program's
threads, processes and clocks are real. `failed in 1 of 4 runs` means that
timing matters, so replay it with a higher `--times`. A scenario is also safer
to keep than a seed, whose steps change when the generator does.

Once the bug is fixed, add an ordinary case for it to the test suite.

To look for memory errors as well, build with AddressSanitizer in a separate
checkout and pass that program:

```sh
make CXX=g++ OPTIMIZATION='-O1 -g -fsanitize=address -fno-omit-frame-pointer'
ruby tests/fuzz.rb --app /path/to/checkout/build/microcodex.unstripped
```

## How it works

A session is plain data, a `Scenario`. The parts that carry it out do not know
each other. Only the `Runner` knows them all.

```mermaid
flowchart LR
    seed --> scenario["Scenario<br/>actions + replies"] --> runner["Runner"]
    runner --> terminal["TerminalSession"] <--> app["microcodex"]
    runner --> model["ModelServer"] <--> app
    runner --> run["Run<br/>what happened"] --> checks["CHECKS"] --> result["Result"]
    result -. "failed" .-> shrinker["Shrinker"] -. "smaller scenario" .-> runner
```

- **`ACTIONS`** is what the user does: chat, type, press keys, paste, use the
  mouse, resize, run slash commands, quit, kill and start again. Some actions
  wait for the program, as a patient user does. Others do not.
- **`REPLIES`** is what the model does with each request, in order: answer, call
  tools, stall, drop the connection, or fail.
- After the last action, a **probe** checks that the program still works: a new
  message must reach the model, and its turn must be saved.
- **`CHECKS`** judge the finished `Run`. They drive nothing, so they can be read
  and changed one by one.

| Check | Rule |
|---|---|
| `hang` | The program starts, reads its input and quits in time (`--limit`). |
| `exit` | It ends with status 0, unless it was killed. |
| `terminal` | It switches off every terminal mode and restores the settings. |
| `leftovers` | It leaves no process and no temporary file behind. |
| `injection` | Control sequences in model or tool text never reach the terminal. |
| `request` | Every request is valid, and each tool call has one output. |
| `context` | The model gets exactly the saved conversation, also after a compaction, a rewind, a fork or a kill. |
| `conversation` | Each file follows the [rules](../reference/conversation-files.md#rules), and `show` can print it. |
| `append-only` | A saved record never changes. |
| `continue` | `--continue` finds a conversation when one was saved. |
| `probe` | The program still works at the end of the session. |

The `context` and `conversation` checks use a reader of their own, written from
the file format's documentation. When the format changes, change both.

Left-over processes and terminal settings are only checked on Linux.
Sub-agents, `serve`, hooks and login are not covered yet.

## Extending it

Add an entry to `ACTIONS`, `REPLIES` or `CHECKS`. Nothing else has to change. A
step has a weight, which is how often it is chosen, a `generate` that returns
its arguments as data that survives JSON, and a `perform` that carries it out:

```ruby
"focus" => Step.new(weight: 2, generate: ->(rng) { {"in" => rng.rand < 0.5} },
                    perform: ->(session, step) { session.write(step["in"] ? "\e[I" : "\e[O") }),
```

Take every random choice from `rng`, and only in `generate`, or the scenario
cannot be replayed.

A check gets the `Run` and returns its problems as `"kind: detail"`. Keep the
kind the same from run to run, because failures of the same kind are treated as
one bug. Then plant a bug for the new check in `tests/014-fuzz.sh`: a check that
never fails looks the same as one that does not work.
