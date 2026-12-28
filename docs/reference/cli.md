# Command line

This page lists every command, option, environment variable and file that
MicroCodex uses, and the keys of the interactive UI. Installing is covered in
the [root README](../../README.md#quickstart), and the installer and launcher
variables are covered in [CI and releases](../development/ci-and-releases.md#installer-and-launcher).

## Usage

```text
$ microcodex --help
Usage:
  microcodex login [--device-auth]
  microcodex logout
  microcodex --ui (macOS)
  microcodex list
  microcodex show ID
  microcodex [--model MODEL] [--effort EFFORT] [--fast] resume ID [PROMPT]
  microcodex [--model MODEL] [--effort EFFORT] [--fast] --continue [PROMPT]
  microcodex [--model MODEL] [--effort EFFORT] [--fast] serve [resume ID]
  microcodex [--model MODEL] [--effort EFFORT] [--fast]
  microcodex [--model MODEL] [--effort EFFORT] [--fast] PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
```

Every command exits with status 0 on success and 1 on failure. Errors are
printed to stderr.

## Commands

### Mac app

```shell
microcodex --ui
```

Opens [MicroCodex for Mac](../../macos/README.md) on macOS 15 or later. The
CLI looks in `~/Applications`, then `/Applications`. Set `MICROCODEX_APP_DIR`
to use another directory. A newly launched app uses this CLI executable for
`serve`. The flag takes no arguments and does not send a prompt.

### Prompt and interactive session

```shell
microcodex [--model MODEL] [--effort EFFORT] [--fast] [PROMPT]
```

With `PROMPT`, MicroCodex runs one turn, prints the answer to stdout and
exits. Tool activity goes to stderr (see
[turn lifecycle](../concepts/turn-lifecycle.md#events)). `SIGINT` (Ctrl-C) or
`SIGTERM` interrupts the turn: running tools are stopped, together with the
commands they started, and MicroCodex exits with status 1. A second signal
ends it at once. A signal that was ignored when MicroCodex started, as
`SIGINT` is for a background job, stays ignored. All remaining words
are joined with spaces into one prompt, so quoting is optional.

Without `PROMPT`, it starts the interactive UI. Both forms start a new saved
conversation and record the current directory as its working directory. With
[`--continue`](#--continue) they go on with the last one instead.

The options must come before the prompt:

| Option | Default | Notes |
|---|---|---|
| `--model MODEL` | `gpt-6.3-astra` | Any model the account can use. A value that starts with `--` is rejected. |
| `--effort EFFORT` | `medium` | One of the values below. Overrides `MICROCODEX_EFFORT`. |
| `--fast` | from the model catalog | Turn [fast mode](#fast-mode) on. Overrides `MICROCODEX_FAST`. |

The effort is sent as the request's `reasoning.effort`. In an interactive
session, `/effort` changes it for the following turns. Two values are renamed
on the way:

| Value | Sent as |
|---|---|
| `none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max` | unchanged |
| `ultra` | `max` |
| `persistent` | `disabled` |

`ultra` is the same as `max`, the highest effort every GPT-6 model accepts,
and does not start sub-agents by itself. Sub-agents work at every effort, but
only when the user asks for them (see the
[`agent` tool](built-in-tools.md#agent)).

An empty or unknown value is an error, reported before any network request:

```text
$ microcodex --effort bogus hi
--effort: unsupported reasoning effort 'bogus' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
```

The usage text follows the error.

#### Fast mode

Fast mode makes the model answer faster, at about 1.5 or 2 times the speed. On
most models it uses more of the plan's allowance. Requests then carry
`"service_tier":"priority"`, as the official Codex client sends it.

`--fast`, `MICROCODEX_FAST` and [`/fast`](#slash-commands) turn it on or off.
Without any of them, the model catalog decides for each model, and most are not
fast by default. The choice applies to every model of the session and to new
[sub-agents](built-in-tools.md#agent), and is not saved.

A model without a fast mode in the catalog runs at standard speed, also when
the catalog could not be read. `--fast` then prints a warning:

```text
Warning: The models catalog has no fast mode for gpt-x. Using standard speed.
```

### `resume`

```shell
microcodex [--model MODEL] [--effort EFFORT] [--fast] resume ID [PROMPT]
```

Continues a saved conversation. `ID` is the conversation ID printed by
`list`, with or without the `.jsonl` suffix. MicroCodex changes to the
conversation's saved working directory and uses its newest saved model
(the one last chosen with [`/model`](#slash-commands), or the one it started
with) unless `--model` is given. A `--model` that differs from the saved model
is saved too, so the next `resume` keeps it. With `PROMPT` it runs one more turn; without it, it opens
the interactive UI with the recent history shown.

A damaged last line, left by a crash during a write, is removed before the
new turn is saved. See
[conversation files](conversation-files.md#damaged-files).

### `--continue`

```shell
microcodex [--model MODEL] [--effort EFFORT] [--fast] --continue [PROMPT]
```

Like `resume`, for the conversation last used in the current directory.
Conversations without a message and those of sub-agents are passed over. When
none is left, it prints `There is no conversation to continue in this directory`.

### `serve`

```shell
microcodex [--model MODEL] [--effort EFFORT] [--fast] serve [resume ID]
```

Serves an interactive session to another program, for example a graphical
interface, as JSON lines: commands on stdin, events on stdout. It has what the
terminal UI has, because both are front ends of
[the same session](../concepts/architecture.md#one-session-several-front-ends):
slash commands, pickers, questions, history and background commands.

It starts a new conversation in the current directory, or continues the saved
one given with `resume ID`. MicroCodex opens no network port. A program that
serves a web page runs `microcodex serve` itself and passes the lines on.

```text
← {"event":"commands","commands":[{"name":"model","description":"Choose the model for the next turns","arguments":"[name]","during_turn":false},…]}
← {"event":"conversation","id":"f96644a6-…"}
← {"event":"status","busy":false,"model":"gpt-6.3-astra","effort":"medium","fast":false,"context_percent":0,"background_commands":0,"context_tokens":0,"context_limit_tokens":258400,"context_window_tokens":272000}
→ {"op":"send","text":"Fix the typo in edit-target.txt"}
← {"event":"status","busy":true,…}
← {"event":"user_message","text":"Fix the typo in edit-target.txt"}
← {"event":"turn_started","turn":"7c0e…"}
← {"event":"tool_started","turn":"7c0e…","call":"call_edit","tool":"edit","args":"{\"path\":\"edit-target.txt\",…}"}
← {"event":"tool_finished","turn":"7c0e…","call":"call_edit","tool":"edit","output":"Edited edit-target.txt","ok":true,"edit":{"path":"edit-target.txt","hunks":[{"old_start":2,"new_start":2,"lines":[" line one","-line two","+line too"," line three"]}]}}
← {"event":"text_delta","turn":"7c0e…","text":"Fixed."}
← {"event":"turn_completed","turn":"7c0e…","text":"Fixed."}
← {"event":"status","busy":false,…}
```

| Command | Effect |
|---|---|
| `{"op":"send","text":"…"}` | Starts a turn. While one runs, [steers](../concepts/turn-lifecycle.md#steering) it instead. The text is always a message, even when it starts with `/`. |
| `{"op":"command","text":"/effort high"}` | Runs a [slash command](#slash-commands), exactly as typed in the terminal UI. |
| `{"op":"answer","answers":["…"]}` | Answers the last `questions` event, with one string for each question, and sends the answers as the next message. |
| `{"op":"interrupt"}` | Interrupts the running turn, which ends with `turn_interrupted`. A steering message it had not read then starts the next turn. Does nothing between turns. |

Every event has its name under `event`. Empty fields are left out.

| Event | Fields | Meaning |
|---|---|---|
| `commands` | `commands`: `name`, `description`, `arguments`, `during_turn` | The slash commands, for a menu. Printed once, at the start. |
| `conversation` | `id` | A conversation was opened: at the start, and after `/new`, `/resume`, `/rewind` and `/fork`. Clear the transcript; its history follows. |
| `status` | `busy`, `model`, `effort`, `fast`, `context_percent`, `background_commands`, `context_tokens`, `context_limit_tokens`, `context_window_tokens` | `context_tokens` estimates current use (as of the last request during a turn). `context_percent` is relative to the usable `context_limit_tokens`, not the configured `context_window_tokens` (0 if unknown). Printed when a value changes. `busy` is true while a turn, `/compact` or the search for conversations runs. |
| `user_message` | `turn`, `text` | A message was sent, or the running turn read a steering message. |
| `turn_started` | `turn` | |
| `text_delta` | `turn`, `text` | The next piece of the answer. |
| `tool_started` | `turn`, `call`, `tool`, `args` | `args` is the arguments as a JSON string. |
| `tool_finished` | `turn`, `call`, `tool`, `output`, `ok`, `edit` | `edit` comes with a successful edit: its hunks, each with its lines prefixed `' '`, `'-'` or `'+'` as in a unified diff. |
| `turn_completed` | `turn`, `text` | `text` repeats the whole answer. |
| `turn_interrupted` | `turn`, `reason` | |
| `hook` | `message` | Status or feedback of a [command hook](#command-hooks). It can arrive before `turn_started`. |
| `notice`, `error` | `message` | Text for the user, such as the output of `/status`. The news that a [background command](built-in-tools.md#background-commands) ended is a `notice` too, and so is a turn's [receipt](#receipts), which comes after the turn's last event. |
| `draft` | `text` | Put this text in the input field: `/rewind` and `/fork` give back the message to edit. |
| `copy` | `text` | Put this text on the clipboard: the answer that `/copy` found. |
| `pull_request` | `text` | The current branch's [pull request](#pull-request-status), such as `PR #7 ✓ approved`, or no `text` when there is none any more. Printed when it changes, at any time. |
| `picker` | `title`, `selected`, `options`: `label`, `description`, `command` | Let the user choose an option, then send its `command` as a `command`. `selected` is the index to start on. To cancel, send nothing. |
| `questions` | `questions`: `question`, `header`, `multi_select`, `options`: `label`, `description` | The model [asked these](built-in-tools.md#ask_user_question). Reply with `answer`, or ignore them and `send` a message. |

A saved conversation is shown as the events its turns had, without
`turn_started`, so a client needs no second way to draw it.

A line that is not valid JSON or not a known command gets an `error` event.
When the line has an `"id"` member, of any JSON type, that error repeats it.

Events are written as they happen. A client that stops reading stdout pauses
the turn at its next event, until it reads again. Closing stdin or `/quit`
ends the session: a running turn is interrupted, and MicroCodex exits with
status 0.

### `list`

Prints one line per saved conversation, newest first, with four
tab-separated fields: ID, creation time (UTC), the model it started with and
working directory.
It needs no login. Files whose first line cannot be read are skipped.

```text
$ microcodex list
f96644a6-fb86-416f-8799-c8effe96549e	2026-11-19T13:35:23Z	test-model	/home/user/project
```

### `show`

```shell
microcodex show ID
```

Prints every saved turn of a conversation, including turns that compaction
removed from the model's context. Each item becomes one line:

```text
$ microcodex show 2f1c…
user: Remember alpha
assistant: Alpha stored
```

Tool calls print as `tool NAME: ARGUMENTS` and their outputs as
`tool output CALL_ID: OUTPUT`. Other item types are skipped. An unknown ID
prints `Conversation 'ID' was not found`.

### `login`

```shell
microcodex login [--device-auth]
```

Signs in with a ChatGPT account through OAuth and saves the tokens to
`auth.json`.

- **Browser login** (the default) prints an authorization URL and waits up to
  5 minutes for the browser to return to a listener on `127.0.0.1`, port
  1455. Port 1457 is used when 1455 is busy. The listener only binds to the
  loopback interface. The login uses PKCE and checks the `state` value.
- **Device login** (`--device-auth`) prints a URL and a one-time code to
  enter there. It needs no local port, so it works over SSH. It polls for up
  to 15 minutes.

The access token expires after some days. When the server refuses it with
HTTP 401, MicroCodex gets a new one with the saved refresh token, updates
`auth.json` and repeats the request. Processes that share `auth.json`, sub-agents
and the Codex CLI included, take turns through `auth.lock`, so only the first
one renews the login and the others use its token. If the login cannot be renewed, the
error says why; run `microcodex login` again:

```text
Agent failed: Codex API returned HTTP 401: token expired. Could not renew the login: OAuth token endpoint returned HTTP 400: Log in again
```

### `logout`

Deletes `auth.json`. It prints `Logged out.`, or `Already logged out.` when
there was no file.

## Environment variables

| Variable | Default | Effect |
|---|---|---|
| `CODEX_HOME` | `~/.codex` | Directory for `auth.json`, `AGENTS.md`, `conversations/` and `skills/`. |
| `HOME` | | Used for `~/.codex` when `CODEX_HOME` is unset. If neither is set, every command that needs `auth.json` fails with `Cannot find OAuth credentials path: HOME is not set`. |
| `MICROCODEX_EFFORT` | `medium` | Reasoning effort when `--effort` is absent. Same values as `--effort`. It is checked after the credentials are loaded, and an error starts with `MICROCODEX_EFFORT:` and has no usage text. |
| `MICROCODEX_FAST` | from the model catalog | `1` turns [fast mode](#fast-mode) on and `0` turns it off when `--fast` is absent. Any other value is an error, and an empty one counts as unset. |
| `MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS` | `120` | Time limit for each call of a tool that has no limit of its own (see [timeouts](../concepts/tools.md#timeouts)); of the built-in tools, only `agent` has one. `0` disables it. The maximum is 31536000 (one year). |
| `MICROCODEX_CONTEXT_WINDOW_TOKENS` | from the model catalog | [Context window](../concepts/context-compaction.md#limits) of every model, up to the model's maximum: a larger number uses the maximum. `0` uses each model's default. It has no effect on a model the catalog does not list. [`/context`](#slash-commands) changes it for the session. |
| `MICROCODEX_COMPACT_AT_TOKENS` | from the model catalog | Context size that triggers compaction. It starts [in the background](../concepts/context-compaction.md#in-the-background) at 13/18 of this. `0` disables automatic compaction. It also applies after `/model`. |
| `MICROCODEX_RETAINED_CONTEXT_TOKENS` | `64000` | Token budget for the user's messages that compaction keeps word for word. |
| `MICROCODEX_WORKSPACE_SNAPSHOTS` | on | `0` turns off the [workspace snapshot](#workspace-snapshots) taken before each turn. Any other value leaves them on. |
| `MICROCODEX_API_ENDPOINT` | `https://chatgpt.com/backend-api/codex/responses` | Responses endpoint. The model catalog is read from the same base URL, with `/responses` replaced by `/models?client_version=0.177.0`. The backend lists only the models that version supports, which includes gpt-6.3-astra and the GPT-6.2 models; any other model prints `Warning: Models API did not return metadata for 'MODEL'. Using built-in context limits.` |
| `MICROCODEX_OAUTH_ISSUER` | `https://auth.openai.com` | Server that renews the login. Like `MICROCODEX_API_ENDPOINT`, it exists for the test suite. `login` does not use it. |
| `https_proxy`, `HTTPS_PROXY`, `http_proxy`, `no_proxy`, `NO_PROXY` | unset | An `http://` proxy for HTTPS requests (through a `CONNECT` tunnel) and for plain HTTP requests, and the comma-separated hosts, with their subdomains, that bypass it (`*` for all). The lowercase name wins. Proxies over HTTPS and proxy credentials in the URL are not supported. |
| `SSL_CERT_FILE` | the system CA bundle | PEM file of the certificate authorities trusted for HTTPS. When set, only this file is used, and a file that cannot be read or holds no certificates is an error that names it. Without it, the first bundle with certificates among `/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/ca-bundle.pem`, `/etc/ssl/cert.pem` and `/etc/pki/tls/cacert.pem` is used. |
| `MICROCODEX_SUB_AGENT` | unset | Set to `1` by the `agent` tool for the sub-agents it starts. When it is set to anything but `0`, the `agent` tool is left out, so sub-agents never nest, and a run with `PROMPT` ends its stderr with `[conversation ID]`. Not meant to be set by hand. |
| `SHELL` | `/bin/sh` | Shell used by the `bash` tool. See [built-in tools](built-in-tools.md#bash). |

The numeric variables must be unsigned integers; an empty value counts as
unset. They are checked after the model catalog lookup, so a warning about the
catalog can come first. An invalid value stops the command before the first
model request:

```text
MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS must be an unsigned integer
```

`MICROCODEX_API_ENDPOINT` exists so the test suite can run against a local
mock server. The endpoint receives the access token, and
`MICROCODEX_OAUTH_ISSUER` the refresh token, so never point either at a
server you do not trust while you are logged in.

## Files

All paths are relative to `CODEX_HOME`. MicroCodex uses the same layout as
the Codex CLI, so the two share credentials, global instructions and skills.

| Path | Contents |
|---|---|
| `auth.json` | OAuth tokens, written atomically with mode `0600`: `{"auth_mode":"chatgpt","OPENAI_API_KEY":null,"tokens":{"id_token","access_token","refresh_token","account_id"},"last_refresh"}`. |
| `auth.lock` | Empty. Locked while the login is renewed. The Codex CLI uses the same file. |
| `AGENTS.md` | Instructions for every project, read at startup and sent in the first message of every request, before those of [the project](../concepts/turn-lifecycle.md#agentsmd-files). At most 32 KiB is used; a longer file ends with a `<truncated>` note to the model. |
| `AGENTS.override.md` | Used instead of `AGENTS.md` when it exists and is not blank. |
| `conversations/` | One `<id>.jsonl` file per conversation, and `<id>.jsonl.turn` while [a turn runs](conversation-files.md#the-running-turn). The directory has mode `0700` and each file `0600`. Format: [conversation files](conversation-files.md). |
| `skills/` | Skills, read at startup. Every `SKILL.md` up to 6 directory levels deep whose YAML front matter has a `name` (at most 128 characters) and a `description` (at most 1024) is listed in the model's instructions with its absolute path. Files over 1 MiB are skipped. Skills are also read from `~/.agents/skills`, `/etc/codex/skills`, and from `.agents/skills` and `.codex/skills` in each directory from the root of the git repository down to the working directory; outside a repository, only in the working directory. See [calling skills](#calling-skills). |

The `bash` tool also creates one temporary file per process,
`microcodex-shell-snapshot.XXXXXX` in the system temporary directory, and
deletes it on exit.

## Interactive keys

The footer shows the most common keys. All of them:

| Key | Action |
|---|---|
| Enter | Send the message, or run a [slash command](#slash-commands). While a turn runs, the message [steers](../concepts/turn-lifecycle.md#steering) it. |
| Ctrl-J | Insert a newline. |
| Esc, Ctrl-C | Interrupt the running turn, or clear the composer when no turn is running. A steering message the turn had not read is sent right away. |
| Ctrl-D | Quit when no turn is running and the composer is empty; otherwise delete the character under the cursor. |
| Ctrl-Q | Quit. A running turn is interrupted first. |
| Ctrl-R | Start a new conversation. Refused while a turn is running. The old conversation stays saved. |
| Ctrl-T | Show or collapse long tool output. |
| Ctrl-L | Redraw the screen. |
| Ctrl-G | Start [dictating](#dictation), and press again to finish. Esc or Ctrl-C discards the recording. |
| Left, Right | Move by one character. With Alt or Ctrl, move by one word. |
| Alt-B, Alt-F | Move one word back or forward. |
| Up, Down | Move between composer lines. With Alt, go to the start or end of the line. Up in an empty composer brings back the last message you sent, and further presses older ones; Down goes back to newer ones. Text you typed or edited is never replaced. |
| Ctrl-A, Ctrl-E | Go to the start or end of the line. |
| Home, End | Go to the start or end of the whole message. |
| Backspace, Delete | Delete the character before or under the cursor. Alt-Backspace deletes the word before it. |
| Ctrl-U, Ctrl-K | Delete to the start or the end of the message. |
| Page Up, Page Down | Scroll the transcript by one screen. |
| Mouse wheel | Scroll the transcript by three rows. |
| Mouse drag | Select transcript text and copy it to the clipboard. Hold Shift (Option on macOS) for the terminal's own selection. |

Large pastes appear as a `[Pasted Content N chars]` label; see
[terminal UI](../concepts/terminal-ui.md#input).

### Mentioning files

Type `@` at the start of a word to list files and folders. More letters filter
the list: names that start with them come first, then names and then folders
that contain them, then paths that have the letters in order. Up and Down select.
Enter inserts the path, and Tab does too but keeps a folder open to look
inside. Esc closes the list. Enter on a path that is already typed in full
sends the message.

The search covers the working directory and 4 levels of folders below it.
Typing a folder moves the search there: `@src/`, `@../`, `@~/` and `@/etc/`
each cover that folder and 4 levels below it, so any place on the disk can be
reached. `~` is replaced with the path of your home folder as you type it. Left out until you type their folder are:

- hidden files and folders. Type `@.` for the ones in the searched folder.
- the contents of `node_modules`, `__pycache__`, `venv`, `target`, `build` and
  `dist`, of linked folders, and of other file systems.
- in a very large folder, the deepest names. One search keeps 128 KiB of names,
  about 7,500 files.

The message has only the path, as in `@src/main.cpp` or `@"my file.txt"`. The
model reads the file when it needs it.

### Calling skills

Type `$` at the start of a word to list the [skills](#files). More letters
filter the list: they must be in the name in the same order, and names that
start with them come first. Up and Down select, Enter and Tab insert, and Esc
closes the list. Enter on a name that is already typed in full sends the
message.

A message that has `$name` anywhere in it gives the model the whole `SKILL.md`
of that skill, right after the message. This also works in a one-shot prompt,
in `serve` and in a message that steers a running turn. In a shell, put the
prompt in single quotes, so that the shell leaves the `$` alone:

```shell
microcodex '$deploy to staging'
```

The rules are Codex's:

- The name must match exactly, and ends at the first character that is not an
  ASCII letter, a digit, `-`, `_` or `:`.
- The names of common variables, such as `$HOME` and `$PATH`, call nothing.
- When two skills have the same name, `$name` calls neither. The list then
  inserts a link that says which one: `[$name](/path/to/SKILL.md)`.
- A skill whose `agents/openai.yaml` has `allow_implicit_invocation: false` is
  not in the model's list of skills. Only `$name` calls it.

### Dictation

Ctrl-G records from the default microphone, also while a turn runs. When you
press it again, or after two minutes, the recording goes to ChatGPT's
transcription service with your login, and the text appears at the cursor for
you to edit and send. The recording is not kept.

- **Linux** records with `parec` (`pulseaudio-utils`) or `arecord`
  (`alsa-utils`), whichever is installed.
- **macOS** records with `osascript`, which is part of the system. It may ask
  whether the terminal can use the microphone.

The microphone is the one of the machine MicroCodex runs on, so dictation does
not work over SSH.

## Slash commands

Typing `/` as the first character of the composer opens a menu of commands
below it, and further letters filter it by name. While the menu is open, Up
and Down select a command, Tab completes its name, and Enter runs the selected
command, so `/st` followed by Enter runs `/status`.

| Command | During a turn | Action |
|---|---|---|
| `/model` | refused | Open a picker of the models in the model catalog, with the current one selected. |
| `/model NAME` | refused | Use `NAME` for the following turns, with its context limits. The change is saved, so `resume` continues with it. |
| `/effort` | refused | Open a picker of the effort values, with the current one selected. |
| `/effort LEVEL` | refused | Set the effort for the following turns. `LEVEL` is one of the [effort values](#prompt-and-interactive-session). |
| `/fast` | refused | Turn [fast mode](#fast-mode) on, or off when it is on. |
| `/fast on`, `/fast off` | refused | Turn fast mode on or off. `on` is an error for a model without a fast mode. |
| `/context` | refused | Open a picker with the model's default context window, its maximum, and 500,000 tokens when that is between them. The title shows the current size. |
| `/context TOKENS` | refused | Use a context window of `TOKENS`, up to the model's maximum, for the rest of the session, also after `/model` and for new sub-agents. `/context default` goes back to each model's default. |
| `/compact` | refused | Compact all completed turns now, even when automatic compaction is off. The saved transcript is unchanged. |
| `/rewind` | refused | Open a picker of recent user messages, with the newest one selected. |
| `/rewind TURN` | refused | Drop turn `TURN` and every later turn, and put that turn's message in the composer to edit and send again. When the turn has a [workspace snapshot](#workspace-snapshots), first ask whether the files go back too. |
| `/rewind TURN files` | refused | The same, and first restore the files to how they were before turn `TURN`. |
| `/rewind TURN chat` | refused | The same, and leave the files as they are. |
| `/fork`, `/fork TURN [files\|chat]` | refused | Like `/rewind`, but in a new conversation that starts as a copy of this one. This conversation is left as it is and can still be resumed. |
| `/resume` | refused | Open a picker of this directory's other conversations, last used first. It leaves out the ones `--continue` passes over. |
| `/resume ID` | refused | Continue the conversation `ID` with its saved model. One of another directory is refused; use [`microcodex resume`](#resume) for it. |
| `/new` | refused | Start a new conversation, like Ctrl-R. |
| `/copy` | refused | Copy the last answer to the clipboard as the model wrote it, without the screen's line breaks and indentation. |
| `/status` | refused | Show the model, effort, fast mode, saved turns and context usage in tokens and as a percentage of the usable window. |
| `/ps` | allowed | Open a picker of the running [background commands](built-in-tools.md#background-commands), to stop one. |
| `/ps stop PID` | allowed | Send `SIGTERM` to a background command. For one that is still there, the same again sends `SIGKILL`. |
| `/hooks` | refused | Reload and [review command hooks](#command-hooks). |
| `/hooks trust ID`, `/hooks disable ID` | refused | Save a decision for one command shown by `/hooks`. |
| `/quit` | allowed | Quit, like Ctrl-Q. |

The footer shows the current model and effort, `fast` in fast mode, and how full the context window
is; during a turn, as of its last request. While background commands run, it
also shows how many, as in `2 running /ps`. The command text is never sent
to the model. Text that starts with `/` but does not name a command, such as
`/etc/hosts is wrong`, is sent as a normal message. A command that is refused
or given unexpected arguments shows an error:

```text
✗ '/new' is not available while a turn is running
✗ '/new' takes no arguments
✗ /effort: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
✗ /model: unsupported model 'turbo' (expected one of: gpt-6.3-astra, gpt-6.2-sol, gpt-6.2-astra)
```

`/model` lists the models the model catalog returned at startup. When the
catalog could not be read, it shows
`✗ /model: the model list is not available, because the models catalog could not be read at startup`.
When the conversation is already larger than the new model's compaction
threshold, the notice says so, and the context is
[compacted](../concepts/context-compaction.md) before the next request:

```text
• Model set to gpt-6.2-astra
  The context (250,112 tokens) is over this model's compaction limit, so it is compacted before the next request
```

`/context` shows the size in use, which is the model's maximum when a larger one
was asked for. It is not saved, so a resumed conversation starts with
`MICROCODEX_CONTEXT_WINDOW_TOKENS` or the model's default:

```text
• Context window set to 872,000 tokens, compacts at 784,800
```

It cannot be used when the catalog has no limits for the model:

```text
✗ /context: the models catalog has no context window for gpt-x
```

`/compact` takes no arguments and does not add a turn. Esc or Ctrl-C can
interrupt the request; the previous context stays in use if the
request fails or is interrupted. See [context compaction](../concepts/context-compaction.md#when-compaction-runs).

`/rewind` appends a [`rewind` record](conversation-files.md#rewind) to the
conversation file, so `resume` and `show` also skip the dropped turns, which
stay in the file. Rewinding to a turn that was compacted brings it
back word for word, and the compaction is dropped. The conversation keeps its
ID, so the prompt cache stays in use. A model chosen with `/model` stays
in use after a rewind.

`/fork` writes a new conversation file: a copy of every record of this one,
then a `rewind` record. The new conversation has its own ID, so the prompt
cache starts over, and the UI shows the ID of the original:

```text
• Forked from conversation f96644a6-fb86-416f-8799-c8effe96549e at turn 2. Resume the original with: microcodex resume f96644a6-fb86-416f-8799-c8effe96549e
```

### Receipts

A turn that changed files or had a command fail ends with a receipt in the
terminal UI and `serve`:

```text
2 files changed, 82 insertions(+), 17 deletions(-) · 3 commands failed · 18k new tokens
```

It comes from what MicroCodex saw, not from the model, and the model does not
get it. It is not saved with the conversation.

- **Files:** git compares the work tree with the turn's
  [workspace snapshot](#workspace-snapshots), so changes made by commands
  count, and so do your own edits during the turn. Ignored files do not. A turn
  without a snapshot has no file counts.
- **Failed commands:** `bash` calls that exited with a code other than 0, timed
  out or were refused. `grep` exits with 1 when it finds nothing, so it counts
  too. Commands that you interrupted, background commands and the commands of
  sub-agents do not.
- **New tokens:** the output, and the input that was not in the server's prompt
  cache, over all requests of the turn. The tokens of sub-agents are not
  included.

### Pull request status

When the current branch has a pull request on GitHub, the footer shows its
number and state, and `serve` prints a `pull_request` event. This needs
[GitHub's CLI](https://cli.github.com), `gh`, installed and logged in. Without
it, outside a git repository, or when it fails or takes longer than 30 seconds,
nothing is shown, and no error either. Without `gh` or a repository it is not
tried again in that session; after a failure it is.

The first of these that applies is shown:

| State | Color | Meaning |
|---|---|---|
| `merged`, `closed` | gray | |
| `✗ checks failed` | red | A check failed, timed out, was cancelled or needs an action. |
| `✗ changes requested` | red | |
| `• checks running` | yellow | A check has not finished. |
| `draft` | gray | |
| `✓ approved` | green | |
| `open` | gray | It has no checks. |
| `✓ checks passed` | green | |

MicroCodex runs `gh pr view` at the start, after each turn and every minute.
One-shot prompts and sub-agents do not.

### Workspace snapshots

When the working directory is inside a git work tree, every saved turn records
a workspace snapshot taken just before the turn started: a git tree of every
file that is tracked, or untracked and not ignored, as it was on disk. The
snapshot is written with a separate index, so the index, `HEAD`, branches and
`git status` are not changed. A reference named
`refs/microcodex/CONVERSATION_ID/TURN_ID` keeps each tree from being removed
by `git gc`; `git for-each-ref refs/microcodex` lists them, and
`git update-ref -d` deletes one. Outside a git work tree, or when `git` is not
installed, turns have no snapshot and `/rewind` only changes the conversation.

`/rewind TURN files` and `/fork TURN files` make the work tree match the
snapshot of turn `TURN`: changed files are rewritten, missing ones are
created, and files that the snapshot does not hold are deleted. Ignored files
and the index are left as they are. When a file cannot be restored, for
example because an ignored file is in the way, nothing is rewound and the
error starts with `Could not restore files:`.

`MICROCODEX_WORKSPACE_SNAPSHOTS=0` turns snapshots off. Sub-agents never take
one: they work on the files of their parent's turn, whose snapshot already
holds them.

`/status` prints, for example:

```text
• Model: gpt-6.3-astra
  Reasoning effort: high
  Saved turns: 2
  Context: 120,000 of 258,400 tokens (46.4%), compacts at 244,800
```

## Command hooks

MicroCodex reads `$CODEX_HOME/hooks.json` (default `~/.codex/hooks.json`),
then each `.codex/hooks.json` from the nearest Git root down to the working
directory. Outside Git it checks just the working directory after the home
file. This release covers five Codex command events. TOML, plugins, managed
hooks, MCP handlers and other events are outside this subset.

For example, to require a second look at shell commands that use sudo, put
this in `.codex/hooks.json` in the project. This example uses `jq`.

```json
{
  "hooks": {
    "PreToolUse": [{
      "matcher": "Bash",
      "hooks": [{
        "type": "command",
        "command": "if jq -e '.tool_input.command | contains(\"sudo\")' >/dev/null; then echo 'Use an unprivileged command' >&2; exit 2; fi",
        "timeout": 5,
        "onFailure": "block"
      }]
    }]
  }
}
```

Start MicroCodex after adding your first hook. The `/hooks` command appears
when startup finds a command or a configuration error. Review the source path,
matcher, command and any scripts it invokes. Run the displayed
`/hooks trust ID` for each command you want to enable. Use `/hooks disable ID`
to switch it off. Reload with `/hooks` after editing a file. One-shot prompts
and `serve` use the same saved decisions.

**Approved commands run with your account's permissions.** They can read
prompts, tool inputs and outputs, and can change files. The Bash tool's
denylist does not sandbox hooks. A home hook can run in any project, so use
absolute paths to trusted scripts. Decisions live in
`$CODEX_HOME/microcodex-hook-trust`, separately from Codex approvals. They
cover the source path, position, event, matcher and command declaration.
Editing a referenced script leaves the declaration unchanged.

The shell (`$SHELL -lc`, default `/bin/sh -lc`) receives one JSON object on
stdin with `hook_event_name`, `session_id`, `transcript_path`, `cwd`, `model`
and `permission_mode` (`bypassPermissions`). All events except `SessionStart`
also have `turn_id`.

| Event | Input and effect |
|---|---|
| `SessionStart` | Matches `source` before the first prompt (`startup`, `resume`, `clear` or `fork`) and after compaction (`compact`). Plain stdout adds context. |
| `UserPromptSubmit` | Receives `prompt`. Plain stdout adds context. Blocking prevents the model request, or drops a steering message. |
| `PreToolUse` | Matches the tool name and receives `tool_name`, `tool_use_id` and `tool_input`. Blocking skips the call. A rewrite goes through normal tool validation and safety checks. |
| `PostToolUse` | Receives the actual arguments and `tool_response` after a successful call. Blocking replaces the result sent to the model. Side effects remain. |
| `Stop` | Receives `last_assistant_message` and `stop_hook_active`. Blocking sends the reason back to the model in the same turn. Check the active flag to avoid repeating the request. The number of continuations is not limited, so a hook that always blocks keeps the turn running. |

An omitted matcher, an empty string or `*` matches everything. Simple names
and alternatives such as `Write|Edit` match exactly. Other patterns use
extended regular expression syntax on ASCII names, with up to 63 nested
groups. The tool names are MicroCodex's own,
except `bash` appears as `Bash` and `agent` as `spawn_agent`. Matchers also
accept native names, capitalized aliases and `apply_patch` for writes and
edits. Prompt and stop hooks ignore matchers.

A successful command can print JSON. For example, a pre-hook can replace
the complete argument object with
`{"hookSpecificOutput":{"hookEventName":"PreToolUse","permissionDecision":"allow","updatedInput":{"command":"pwd"}}}`.
Use `"deny"` with `permissionDecisionReason` to reject a call. A denial wins
over rewrites. The last rewrite to finish wins among concurrent handlers.
To supply developer context, set `additionalContext` inside
`hookSpecificOutput` with the matching `hookEventName` on any event except
`Stop`. Use top-level `systemMessage` for a user-facing notice.

Except for `SessionStart`, a command can block with exit 2 and a reason on
stderr, or with `{"decision":"block","reason":"..."}`. For session and prompt
hooks, `{"continue":false,"stopReason":"..."}` stops submission. On `Stop`
it ends the turn and on `PostToolUse` it supplies model feedback.

Handlers accept `timeout` in seconds (default 600), `statusMessage` and
`onFailure` (`continue` by default, or `block` for synchronous hooks).
`async: true` runs in the background without blocking or rewriting. Up to
eight async handlers can run at once. Completed context is collected before
the next model request. `includeWorkspaceRoots: true` adds `workspace_roots`
on tool and stop events. Context above `additionalContextLimit` (default
2,500 estimated tokens, zero disables the limit) is saved in a private file
in the temporary directory. The model receives a preview and the file path.
