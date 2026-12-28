#!/bin/sh

empty_home=$TEST_WORKDIR/empty-home
logout_home=$TEST_WORKDIR/logout-home
mkdir -p "$empty_home"

expect_process "T1.1: help describes every CLI mode" 0 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --help <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
STDERR

expect_process "T1.2: --model requires a value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --model <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
--model requires a model name
STDERR

expect_process "T1.9: --model rejects an option-looking value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --model --effort high hello <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
--model requires a model name
STDERR

expect_process "T1.3: a prompt requires login" 1 \
    env CODEX_HOME="$empty_home" PATH="$TEST_BIN_DIR:$PATH" microcodex hello <<'STDOUT' 3<<'STDERR'
STDOUT
Not logged in. Run 'microcodex login' first.
STDERR

write_test_credentials "$logout_home" || exit 1
expect_process "T1.4: logout removes saved credentials" 0 \
    env CODEX_HOME="$logout_home" PATH="$TEST_BIN_DIR:$PATH" microcodex logout <<'STDOUT' 3<<'STDERR'
Logged out.
STDOUT
STDERR

expect_process "T1.5: repeated logout is idempotent" 0 \
    env CODEX_HOME="$logout_home" PATH="$TEST_BIN_DIR:$PATH" microcodex logout <<'STDOUT' 3<<'STDERR'
Already logged out.
STDOUT
STDERR

expect_process "T1.6: --effort requires a value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --effort <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
--effort requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.7: --effort rejects an unknown value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --effort turbo <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
--effort: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.8: --effort rejects an empty value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --effort "" <<'STDOUT' 3<<'STDERR'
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
  microcodex [--model MODEL] [--effort EFFORT] [--fast] [--image FILE]... PROMPT

Effort values: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
  MICROCODEX_EFFORT selects the effort when --effort is absent.

Fast mode answers faster and can use more of your plan. Not every model has it.
  MICROCODEX_FAST=1 or 0 turns it on or off when --fast is absent.
STDOUT
--effort requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.10: --ui never sends a trailing argument as a prompt" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --ui extra <<'STDOUT' 3<<'STDERR'
STDOUT
--ui takes no arguments
STDERR

if [ "$(uname -s)" = Darwin ]; then
    expect_process "T1.11: --ui diagnoses a missing app before login" 1 \
        env PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_APP_DIR="$TEST_WORKDIR/no app" microcodex --ui <<'STDOUT' 3<<'STDERR'
STDOUT
MicroCodex.app not found. Run the MicroCodex installer on macOS 15 or later.
STDERR
else
    expect_process "T1.11: --ui is only available on macOS" 1 \
        env PATH="$TEST_BIN_DIR:$PATH" microcodex --ui <<'STDOUT' 3<<'STDERR'
STDOUT
--ui requires macOS 15 or later
STDERR
fi
