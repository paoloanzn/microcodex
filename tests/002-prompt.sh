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
Agent failed: API returned HTTP 429: rate limited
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
printf 'Claude only.\n' > "$project_home/CLAUDE.md" || exit 1
mkdir -p "$TEST_WORKDIR/outside/repository/.git" "$TEST_WORKDIR/outside/repository/a/b" || exit 1
printf 'Claude root.\n' > "$TEST_WORKDIR/outside/repository/CLAUDE.md" || exit 1
printf 'Claude nested.\n' > "$TEST_WORKDIR/outside/repository/a/CLAUDE.md" || exit 1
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
Agent failed: API returned HTTP 401: token expired. Could not renew the login: OAuth token endpoint returned HTTP 400: Log in again
STDERR

expect_process "T2.45: a token response over 1 MiB fails without exposing the body" 1 \
    run_with_mock login-oversized env CODEX_HOME="$ended_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Renew the login <<'STDOUT' 3<<'STDERR'
STDOUT
Warning: Models API returned HTTP 401: token expired. Using built-in context limits.
Agent failed: API returned HTTP 401: token expired. Could not renew the login: OAuth token response is too large
STDERR

# Use the actual browser callback without ever visiting the authorization URL.
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.
grant_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
openai_dir=$TEST_WORKDIR/openai
write_test_credentials "$openai_dir" || exit 1
printf 'OpenAI only' > "$openai_dir/AGENTS.md" || exit 1
case_cwd=$TEST_PROJECT
printf 'cch=00000' > "$case_cwd/fixture" || exit 1
# shellcheck disable=SC2016 # Ruby reads the grant and the callback response.
expect_process "T2.27: Anthropic browser login checks state and exchanges a PKCE grant" 0 \
    run_with_mock anthropic-login env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" -rjson -rsocket -ruri -rtimeout -e '
    Timeout.timeout(8) do
      IO.popen(%w[microcodex login anthropic]) do |cli|
        cli.gets
        url = URI(cli.gets.strip)
        grant = URI.decode_www_form(url.query).to_h
        abort unless url.host == "claude.ai" && grant["code_challenge_method"] == "S256"
        callback = URI(grant.fetch("redirect_uri"))
        abort unless callback.host == "localhost" && callback.path == "/callback"
        File.write(File.join(ARGV.first, "grant"), JSON.generate(grant))
        ["wrong", grant.fetch("state")].each_with_index do |state, i|
          TCPSocket.open("127.0.0.1", callback.port) do |socket|
            socket.write("GET /callback?code=test%2Bcode&state=#{state} HTTP/1.1\r\nHost: localhost\r\n\r\n")
            abort unless socket.read.start_with?("HTTP/1.1 #{i.zero? ? 400 : 200}")
          end
        end
        abort unless cli.read.end_with?("Logged in.\n")
      end
    end' "$grant_dir" </dev/null 3</dev/null

# A Claude skill must be visible; the AGENTS.md in the OpenAI home must not.
# shellcheck disable=SC2154 # run.sh sets an isolated CLAUDE_CONFIG_DIR.
mkdir -p "$CLAUDE_CONFIG_DIR/skills/check" "$openai_dir/skills/check" || exit 1
printf '%s\n' '---' 'name: check' 'description: Anthropic skill' '---' > "$CLAUDE_CONFIG_DIR/skills/check/SKILL.md" || exit 1
printf '%s\n' '---' 'name: check' 'description: OpenAI only' '---' > "$openai_dir/skills/check/SKILL.md" || exit 1
# No CLAUDE.md yet: even an override in the Claude home must be ignored.
printf 'OpenAI only' > "$CLAUDE_CONFIG_DIR/AGENTS.override.md" || exit 1
printf 'OpenAI only' > "$case_cwd/AGENTS.md" || exit 1

anthropic_session() {
    scenario_name=$1
    shift
    run_with_mock "$scenario_name" env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" \
        CLAUDE_CODE_DEVICE_ID= CLAUDE_CODE_ACCOUNT_UUID= \
        microcodex "$@"
}

expect_process "T2.28: Messages refresh, signed thinking, parallel tool calls and retry" 0 \
    anthropic_session anthropic-tools --provider anthropic 'Test🧩 漢 cch=00000' <<'STDOUT' 3<<'STDERR'
Read both
STDOUT

[tool read] {"path":"fixture","offset":0,"limit":32}

[tool read] {"path":"fixture","offset":0,"limit":32}
[tool read completed] cch=00000
[tool read completed] cch=00000
STDERR

set -- "$CLAUDE_CONFIG_DIR"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
claude_id=$(basename "$1" .jsonl)

# shellcheck disable=SC2016 # The inner sh receives the Claude conversation ID.
expect_process "T2.29: unqualified history commands never look in the Claude home" 0 \
    env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_API_ENDPOINT=http://127.0.0.1:1/responses \
        sh -ec 'microcodex list
            if microcodex show "$1"; then exit 1; fi
            if microcodex resume "$1" hello; then exit 1; fi
            if microcodex --continue hello; then exit 1; fi' sh "$claude_id" <<'STDOUT' 3<<STDERR
STDOUT
Conversation '$claude_id' was not found
Conversation '$claude_id' was not found
There is no conversation to continue in this directory
STDERR

expect_process "T2.30: Anthropic continue replays signed blocks from its own home" 0 \
    anthropic_session anthropic-resume --provider anthropic --continue Continue now <<'STDOUT' 3<<'STDERR'
Resumed
STDOUT
STDERR

expect_process "T2.31: Anthropic compaction uses a tool-free summary request" 0 \
    run_with_mock anthropic-compact env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" \
        CLAUDE_CODE_DEVICE_ID= CLAUDE_CODE_ACCOUNT_UUID= \
        MICROCODEX_COMPACT_AT_TOKENS=1 MICROCODEX_RETAINED_CONTEXT_TOKENS=0 \
        microcodex --provider anthropic --continue Compact now <<'STDOUT' 3<<'STDERR'
Compacted
STDOUT
STDERR

expect_process "T2.32: Anthropic max_tokens interrupts a truncated tool without running it" 1 \
    anthropic_session anthropic-limit --provider anthropic --continue Start <<'STDOUT' 3<<'STDERR'
Partial answer
STDOUT
Agent failed: The response was incomplete: max_output_tokens
STDERR

expect_process "T2.33: Anthropic resumes partial text without an orphaned tool call" 0 \
    anthropic_session anthropic-recover --provider anthropic resume "$claude_id" Finish <<'STDOUT' 3<<'STDERR'
Finished
STDOUT
STDERR

# shellcheck disable=SC2016 # Ruby drives the serving process through its pipes.
expect_process "T2.34: Anthropic receipts count cumulative usage once and exclude cache hits" 0 \
    run_with_mock anthropic-usage env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" \
        CLAUDE_CODE_DEVICE_ID= CLAUDE_CODE_ACCOUNT_UUID= \
        "$RUBY" -rjson -rtimeout -e '
    Timeout.timeout(8) do
      IO.popen(%w[microcodex --provider anthropic serve], "r+") do |cli|
        cli.puts JSON.generate(op: "send", text: "Run the test")
        cli.each_line do |line|
          event = JSON.parse(line)
          abort line if event["event"] == "error"
          next unless event["event"] == "notice"
          puts event["message"]
          break
        end
      end
    end' <<'STDOUT' 3<<'STDERR'
1 command failed · 37 new tokens
STDOUT
STDERR

# Repeat T2.22 with both providers' files present and no Claude instructions
# at the leaf. The AGENTS.override.md there must not be used.
printf '  Claude global.\n' > "$CLAUDE_CONFIG_DIR/CLAUDE.md" || exit 1
case_cwd=$TEST_WORKDIR/outside/repository/a/b expect_process \
    "T2.35: an explicit Opus uses its native effort and only Claude instructions" 0 \
    anthropic_session anthropic-explicit --provider anthropic --model claude-opus-4-6 --effort high Test <<'STDOUT' 3<<'STDERR'
Done
STDOUT
STDERR

expect_process "T2.36: a selector without Opus uses its first enabled model and supports max effort" 0 \
    anthropic_session anthropic-sonnet --provider anthropic --effort max Test <<'STDOUT' 3<<'STDERR'
Done
STDOUT
STDERR

expect_process "T2.37: an unavailable selector falls back to the built-in Opus" 0 \
    anthropic_session anthropic-offline --provider anthropic Test <<'STDOUT' 3<<'STDERR'
Done
STDOUT
Warning: Models API returned HTTP 503. Using built-in Anthropic catalog.
STDERR

# shellcheck disable=SC2016 # Ruby checks picker order and the selected model through the serve protocol.
expect_process "T2.38: /model filters the selector and updates context limits and thinking" 0 \
    run_with_mock anthropic-picker env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" \
        CLAUDE_CODE_DEVICE_ID= CLAUDE_CODE_ACCOUNT_UUID= \
        "$RUBY" -rjson -rtimeout -e '
    Timeout.timeout(8) do
      IO.popen(%w[microcodex --provider anthropic serve], "r+") do |cli|
        events = cli.each_line.lazy.map { |line| JSON.parse(line) }
        cli.puts JSON.generate(op: "command", text: "/model")
        picker = events.find { |e| e["event"] == "picker" }
        puts picker.fetch("options").map { |o| o.fetch("label") }.join(" ")
        abort unless picker.fetch("selected") == 2
        # The picker, the active level and validation follow the model together.
        command = ->(text) { cli.puts JSON.generate(op: "command", text: text) }
        levels = lambda do
          command.call("/effort")
          list = events.find { |e| e["event"] == "picker" }
          options = list.fetch("options").map { |o| o.fetch("label") }
          puts "#{options.join(" ")} (#{options.fetch(list.fetch("selected"))})"
        end
        levels.call
        command.call("/effort none")
        puts events.find { |e| e["event"] == "error" }.fetch("message")
        command.call("/effort xhigh")
        command.call("/model claude-opus-4-6")
        levels.call
        command.call("/effort xhigh")
        puts events.find { |e| e["event"] == "error" }.fetch("message")
        command.call("/model claude-opus-5-10")
        levels.call
        cli.puts JSON.generate(op: "send", text: "Test adjusted effort")
        abort unless events.find { |e| e["event"] == "turn_completed" }
        idle = events.find { |e| e["event"] == "status" && !e["busy"] }
        abort unless idle.fetch("effort") == "high"
        # The offline session saved an Opus that is absent from this picker.
        previous = IO.popen(%w[microcodex --provider anthropic list], &:read).lines.find { |row| row.include?("claude-opus-5-6") }
        command.call("/resume #{previous.split.first}")
        command.call("/status")
        restored = events.find { |e| e["event"] == "notice" && e["message"].include?("Context:") }
        abort unless restored.fetch("message").include?("Model: claude-opus-5-6")
        command.call(picker.fetch("options").last.fetch("command"))
        command.call("/status")
        status = events.find { |e| e["event"] == "notice" && e["message"].include?("Context:") }
        abort unless status.fetch("message").match?(/190,000 tokens.*compacts at 180,000/)
        abort unless status.fetch("message").include?("Reasoning effort: not adjustable")
        command.call("/effort")
        puts events.find { |e| e["event"] == "notice" }.fetch("message")
        command.call("/effort medium")
        puts events.find { |e| e["event"] == "error" }.fetch("message")
        cli.puts JSON.generate(op: "send", text: "Test")
        abort unless events.find { |e| e["event"] == "turn_completed" }
      end
    end' <<'STDOUT' 3<<'STDERR'
claude-sonnet-5-6 claude-opus-5-9 claude-opus-5-10 claude-opus-4-6 claude-haiku-4-5-20251001
low medium high xhigh max (medium)
/effort: unsupported reasoning effort 'none' (expected one of: low, medium, high, xhigh, max)
low medium high max (high)
/effort: unsupported reasoning effort 'xhigh' (expected one of: low, medium, high, max)
low medium high xhigh max (high)
This model has no adjustable reasoning effort
/effort: this model has no adjustable reasoning effort
STDOUT
STDERR

expect_process "T2.39: a missing cc surface falls back without exposing the chat list" 0 \
    anthropic_session anthropic-missing --provider anthropic Test <<'STDOUT' 3<<'STDERR'
Done
STDOUT
Warning: Claude Code selector returned no usable models. Using built-in Anthropic catalog.
STDERR

expect_process "T2.40: --effort rejects a level missing from the selected model" 1 \
    anthropic_session anthropic-invalid-effort --provider anthropic --model claude-opus-4-6 --effort xhigh Test <<'STDOUT' 3<<'STDERR'
STDOUT
--effort: unsupported reasoning effort 'xhigh' (expected one of: low, medium, high, max)
STDERR

expect_process "T2.41: a model with no effort control rejects explicit environment effort" 1 \
    run_with_mock anthropic-invalid-effort env MICROCODEX_EFFORT=medium PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --provider anthropic --model claude-haiku-4-5-20251001 Test <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT: this model has no adjustable reasoning effort
STDERR

expect_process "T2.42: Anthropic rejects Codex environment aliases before discovery" 1 \
    env MICROCODEX_EFFORT=minimal MICROCODEX_API_ENDPOINT=http://127.0.0.1:1/v1/messages PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --provider anthropic Test <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT: unsupported reasoning effort 'minimal' (expected one of: low, medium, high, xhigh, max)
STDERR

expect_process "T2.43: a 401 during discovery refreshes the token and retries the selector once" 0 \
    anthropic_session anthropic-selector-renew --provider anthropic Test <<'STDOUT' 3<<'STDERR'
Done
STDOUT
STDERR

# shellcheck disable=SC2016 # The inner sh checks its own credential paths.
expect_process "T2.44: logout removes only the Anthropic credentials" 0 \
    env CODEX_HOME="$openai_dir" PATH="$TEST_BIN_DIR:$PATH" sh -ec '
        test -f "$CLAUDE_CONFIG_DIR/anthropic.lock"
        grep -q refresh-rotated "$CLAUDE_CONFIG_DIR/anthropic.json"
        test ! -e "$CODEX_HOME/anthropic.lock"
        test ! -e "$CODEX_HOME/anthropic.json"
        test ! -e "$CODEX_HOME/conversations"
        microcodex logout anthropic
        test ! -e "$CLAUDE_CONFIG_DIR/anthropic.json"
        grep -q test-access-token "$CODEX_HOME/auth.json"' <<'STDOUT' 3<<'STDERR'
Logged out.
STDOUT
STDERR
