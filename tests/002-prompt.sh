#!/bin/sh

prompt_home=$TEST_WORKDIR/prompt-home
write_test_credentials "$prompt_home" || exit 1
mkdir -p "$prompt_home/skills/test-skill" || exit 1
cat > "$prompt_home/skills/test-skill/SKILL.md" <<'EOF'
---
name: test-skill
description: Test shared Codex skill discovery.
---

# Test skill
EOF

expect_process "T2.1: prompt arguments and model produce streamed text" 0 \
    run_with_mock text env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Say hello from two arguments <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.2: API errors reach stderr and fail the command" 1 \
    run_with_mock http-error env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex trigger-error <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: Codex API returned HTTP 429: rate limited
STDERR

expect_process "T2.3: no --model sends the GPT-6.3 default" 0 \
    run_with_mock default-model env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
STDERR

expect_process "T2.4: --effort high reaches the request body" 0 \
    run_with_mock effort env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort high Say hello with high effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.5: MICROCODEX_EFFORT reaches the request body" 0 \
    run_with_mock effort-env env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=low PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello with env effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.6: --effort persistent sends the Responses API 'disabled' value" 0 \
    run_with_mock effort-persistent env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort persistent Say hello with persistent effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.10: --effort ultra sends the model wire top 'max'" 0 \
    run_with_mock effort-ultra env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort ultra Say hello with ultra effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.7: an invalid MICROCODEX_EFFORT fails with a clear error" 1 \
    env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=turbo PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T2.8: an empty MICROCODEX_EFFORT fails with a clear error" 1 \
    env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT= PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T2.9: --effort wins over MICROCODEX_EFFORT" 0 \
    run_with_mock effort env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=low PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort high Say hello with high effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.27: --fast asks for the priority tier and wins over MICROCODEX_FAST" 0 \
    run_with_mock fast env CODEX_HOME="$prompt_home" MICROCODEX_FAST=0 PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --fast Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.28: MICROCODEX_FAST=1 turns fast mode on" 0 \
    run_with_mock fast env CODEX_HOME="$prompt_home" MICROCODEX_FAST=1 PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.29: without a choice, a model is not fast unless the catalog says so" 0 \
    run_with_mock standard-speed env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.30: without a choice, a model that is fast by default is fast" 0 \
    run_with_mock fast env CODEX_HOME="$prompt_home" MICROCODEX_FAST= PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model gpt-6-sol Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.31: MICROCODEX_FAST=0 turns the default of a model off" 0 \
    run_with_mock standard-speed env CODEX_HOME="$prompt_home" MICROCODEX_FAST=0 PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model gpt-6-sol Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.32: --fast on a model without a fast mode warns and goes on" 0 \
    run_with_mock standard-speed env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --fast --model gpt-5.6-sol Say hello <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
Warning: The models catalog has no fast mode for gpt-5.6-sol. Using standard speed.
STDERR

expect_process "T2.33: an invalid MICROCODEX_FAST fails with a clear error" 1 \
    env CODEX_HOME="$prompt_home" MICROCODEX_FAST=yes PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_FAST must be 1 or 0
STDERR

agents_home=$TEST_WORKDIR/agents-home
write_test_credentials "$agents_home" || exit 1
printf '\n  Answer tersely.\n\n' > "$agents_home/AGENTS.md" || exit 1

expect_process "T2.11: the global AGENTS.md is sent before the prompt" 0 \
    run_with_mock agents-md env CODEX_HOME="$agents_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Follow the global instructions <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

set -- "$agents_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1

expect_process "T2.12: the global AGENTS.md is not saved with the conversation" 0 \
    env CODEX_HOME="$agents_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$(basename "$1" .jsonl)" <<'STDOUT' 3<<'STDERR'
user: Follow the global instructions
assistant: Instructions received
STDOUT
STDERR

override_home=$TEST_WORKDIR/override-home
write_test_credentials "$override_home" || exit 1
printf 'Ignored global rule.\n' > "$override_home/AGENTS.md" || exit 1
{ printf 'Override rule.\n' && head -c 39985 /dev/zero | tr '\0' x; } > "$override_home/AGENTS.override.md" || exit 1

expect_process "T2.13: AGENTS.override.md wins and is cut at 32 KiB with a note" 0 \
    run_with_mock agents-md-override env CODEX_HOME="$override_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Follow the override <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

# HTTP transport details the default replies do not exercise.
transport_home=$TEST_WORKDIR/transport-home
write_test_credentials "$transport_home" || exit 1

expect_process "T2.14: a chunked reply whose coding is spelled Chunked is decoded" 0 \
    run_with_mock chunked-mixed-case env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Reply in chunks <<'STDOUT' 3<<'STDERR'
Hello in chunks
STDOUT
STDERR

expect_process "T2.15: a response header line over 64 KiB fails the request" 1 \
    run_with_mock long-header-line env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Send a huge header <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: HTTP request failed: Response line exceeds 65536 bytes
STDERR

# Containers without IPv6 have no ::1 to listen on; skip the case there.
if "$RUBY" -rsocket -e 'TCPServer.new("::1", 0).close' 2>/dev/null; then
    expect_process "T2.16: an IPv6 endpoint on a non-default port sends Host [::1]:PORT" 0 \
        run_with_mock ipv6-host env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
            microcodex --model test-model Connect over IPv6 <<'STDOUT' 3<<'STDERR'
Hello over IPv6
STDOUT
STDERR
fi

# macOS resolves localhost. to loopback in both families, without external DNS.
if [ "$(uname -s)" = Darwin ]; then
    expect_process "T2.17: a hostname can reach an IPv4-only listener" 0 \
        run_with_mock hostname-v4 env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
            microcodex --model test-model Connect by name <<'STDOUT' 3<<'STDERR'
Hello by name
STDOUT
STDERR
    if "$RUBY" -rsocket -e 'TCPServer.new("::1", 0).close' 2>/dev/null; then
        expect_process "T2.18: a hostname can reach an IPv6-only listener" 0 \
            run_with_mock hostname-v6 env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
                microcodex --model test-model Connect by name <<'STDOUT' 3<<'STDERR'
Hello by name
STDOUT
STDERR
    fi

    dns_stall=$TEST_WORKDIR/dns-stall
    "${CXX:-clang++}" -std=c++23 -Os -Wl,-dead_strip -isysroot "$(xcrun --show-sdk-path)" \
        -I"$ROOT_DIR" -isystem "$ROOT_DIR/vendor/bearssl/inc" "$TEST_DIR/dns-stall.cpp" -o "$dns_stall" || exit 1
    expect_process "T2.19: cancellation returns while DNS setup is pending" 0 \
        "$dns_stall" cancel </dev/null 3</dev/null
    expect_process "T2.20: the remaining total timeout wins over stalled DNS setup" 0 \
        "$dns_stall" deadline </dev/null 3</dev/null
    expect_process "T2.21: the resolver fallback starts after one second of stalled setup" 0 \
        "$dns_stall" fallback </dev/null 3</dev/null
fi

# The project's AGENTS.md files: from the root of the repository down to the
# working directory, after the global one. A file outside it is not read.
project_home=$TEST_WORKDIR/project-home
write_test_credentials "$project_home" || exit 1
printf 'Global rule.\n' > "$project_home/AGENTS.md" || exit 1
mkdir -p "$TEST_WORKDIR/outside/repository/.git" "$TEST_WORKDIR/outside/repository/a/b" || exit 1
printf 'Outside.\n' > "$TEST_WORKDIR/outside/AGENTS.md" || exit 1
printf 'Root rule.\n' > "$TEST_WORKDIR/outside/repository/AGENTS.md" || exit 1
printf 'Nested rule.\n' > "$TEST_WORKDIR/outside/repository/a/b/AGENTS.md" || exit 1
printf 'Nested override.\n' > "$TEST_WORKDIR/outside/repository/a/b/AGENTS.override.md" || exit 1
case_cwd=$TEST_WORKDIR/outside/repository/a/b expect_process \
    "T2.22: the project's AGENTS.md files follow the global one" 0 \
    run_with_mock agents-md-project env CODEX_HOME="$project_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Follow the project <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

login_home=$TEST_WORKDIR/login-home
write_test_credentials "$login_home" || exit 1
# A field of a newer Codex, which a renewal must keep.
sed 's/^{$/{ "future": {"kept": true}, "last_refresh": "2020-01-01T00:00:00Z",/' "$login_home/auth.json" > "$login_home/new" &&
    cat "$login_home/new" > "$login_home/auth.json" || exit 1

expect_process "T2.23: an expired login is renewed at startup and during a turn" 0 \
    run_with_mock login-renewal env CODEX_HOME="$login_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Renew the login <<'STDOUT' 3<<'STDERR'
Renewed
STDOUT
STDERR

# shellcheck disable=SC2016 # Ruby evaluates the credentials file.
expect_process "T2.24: a renewal replaces only the tokens and the date in auth.json" 0 \
    "$RUBY" -rjson -e 'login = JSON.parse(File.read(ARGV[0]))
        abort login.to_s unless login.delete("last_refresh") > "2026"
        abort login.to_s unless File.stat(ARGV[0]).mode & 0o777 == 0o600
        abort login.to_s unless login == {"future" => {"kept" => true}, "auth_mode" => "chatgpt", "tokens" => {
          "id_token" => "test-id-token", "access_token" => "third", "refresh_token" => "second-refresh",
          "account_id" => "test-account"}}' "$login_home/auth.json" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

shared_home=$TEST_WORKDIR/shared-home
write_test_credentials "$shared_home" || exit 1
# shellcheck disable=SC2016 # The inner sh -c expands CODEX_HOME.
expect_process "T2.25: two processes with one expired login renew it once" 0 \
    run_with_mock login-shared env CODEX_HOME="$shared_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex --model test-model One > "$CODEX_HOME/one" & microcodex --model test-model Two; wait
            cat "$CODEX_HOME/one"' <<'STDOUT' 3<<'STDERR'
Renewed
Renewed
STDOUT
STDERR

ended_home=$TEST_WORKDIR/ended-home
write_test_credentials "$ended_home" || exit 1
expect_process "T2.26: a login that cannot be renewed says why" 1 \
    run_with_mock login-ended env CODEX_HOME="$ended_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Renew the login <<'STDOUT' 3<<'STDERR'
STDOUT
Warning: Models API returned HTTP 401: token expired. Using built-in context limits.
Agent failed: Codex API returned HTTP 401: token expired. Could not renew the login: OAuth token endpoint returned HTTP 400: Log in again
STDERR

# Skills in each folder that Codex reads. "deploy" is in the repository above
# the working directory and, through a link, also in the home folder, which
# makes it one skill. "twin" is in two places, so only a link calls it.
skill_home=$TEST_WORKDIR/skill-home
skill_user=$TEST_WORKDIR/skill-user
skill_repo=$TEST_WORKDIR/skill-repo
write_test_credentials "$skill_home" || exit 1
write_skill() {
    mkdir -p "$1/$2" || exit 1
    printf -- '---\nname: %s\ndescription: The %s skill.\n---\nBody of %s in %s.\n' "$2" "$2" "$2" "$3" > "$1/$2/SKILL.md"
}
write_skill "$skill_repo/.agents/skills" deploy repo
write_skill "$skill_repo/sub/.agents/skills" twin sub
write_skill "$skill_repo/.codex/skills" older project
write_skill "$skill_user/.agents/skills" twin user
write_skill "$skill_user/.agents/skills" home user
write_skill "$skill_home/skills" quiet codex
write_skill "$skill_home/skills" unused codex
ln -s "$skill_repo/.agents/skills/deploy" "$skill_user/.agents/skills/deploy" || exit 1
mkdir -p "$skill_repo/.git" "$skill_home/skills/quiet/agents" || exit 1
printf 'policy:\n  allow_implicit_invocation: false # only when called\n' > "$skill_home/skills/quiet/agents/openai.yaml"
twin=$(cd "$skill_user/.agents/skills/twin" && pwd -P)/SKILL.md

# shellcheck disable=SC2016,SC2034 # Skills are called with a literal $; run.sh runs each case from case_cwd.
case_cwd=$skill_repo/sub expect_process "T2.27: \$name gives the model a skill of the project, the user or Codex, unless the name is ambiguous or a common variable" 0 \
    run_with_mock skills env CODEX_HOME="$skill_home" HOME="$skill_user" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex 'Use $quiet, then $deploy, $deploy and $older, not $twin, $HOME, $home, $deployed or $5' <<'STDOUT' 3<<'STDERR'
Skills received
STDOUT
STDERR

# shellcheck disable=SC2034
case_cwd=$skill_repo/sub expect_process "T2.28: a link calls one of two skills with the same name" 0 \
    run_with_mock skill-link env CODEX_HOME="$skill_home" HOME="$skill_user" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex "Use [\$twin]($twin) and [\$deploy](/missing/SKILL.md)" <<'STDOUT' 3<<'STDERR'
Skills received
STDOUT
STDERR
