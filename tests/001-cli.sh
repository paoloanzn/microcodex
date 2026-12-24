#!/bin/sh

empty_home=$TEST_WORKDIR/empty-home
logout_home=$TEST_WORKDIR/logout-home
mkdir -p "$empty_home"

expect_process "T1.1: help describes every CLI mode" 0 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --help <<'STDOUT' 3<<'STDERR'
Usage:
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
STDOUT
STDERR

expect_process "T1.2: --model requires a value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --model <<'STDOUT' 3<<'STDERR'
Usage:
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
STDOUT
--model requires a model name
STDERR

expect_process "T1.9: --model rejects an option-looking value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --model --effort high hello <<'STDOUT' 3<<'STDERR'
Usage:
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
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
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
STDOUT
--effort requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.7: --effort rejects an unknown value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --effort turbo <<'STDOUT' 3<<'STDERR'
Usage:
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
STDOUT
--effort: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.8: --effort rejects an empty value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microcodex --effort "" <<'STDOUT' 3<<'STDERR'
Usage:
  microcodex login [openai|anthropic|--device-auth]
  microcodex logout [openai|anthropic]
  microcodex [--provider openai|anthropic] list
  microcodex [--provider openai|anthropic] show ID
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] resume ID [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] --continue [PROMPT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] serve [resume ID]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT]
  microcodex [--provider openai|anthropic] [--model MODEL] [--effort EFFORT] PROMPT

OpenAI effort: none, minimal, low, medium, high, xhigh, max, ultra, persistent (default: medium)
Anthropic effort: low, medium, high, xhigh, max (varies by model)
  MICROCODEX_EFFORT selects the effort when --effort is absent.
STDOUT
--effort requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T1.10: --effort checks the provider even when --provider comes later" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_API_ENDPOINT=http://127.0.0.1:1/v1/messages \
        sh -c 'microcodex --effort ultra --provider anthropic hi >/dev/null' <<'STDOUT' 3<<'STDERR'
STDOUT
--effort: unsupported reasoning effort 'ultra' (expected one of: low, medium, high, xhigh, max)
STDERR
