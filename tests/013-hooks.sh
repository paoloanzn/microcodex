#!/bin/sh

# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$TEST_PROJECT
hook_home=$TEST_WORKDIR/hook-home
write_test_credentials "$hook_home" || exit 1
mkdir -p "$TEST_PROJECT/.codex" || exit 1

cat > "$hook_home/hooks.json" <<'JSON'
{"hooks":{
  "SessionStart":[{"matcher":"startup","hooks":[{"type":"command","command":"cat > start.json; echo startup context"}]}],
  "UserPromptSubmit":[{"hooks":[{"type":"command","additionalContextLimit":5,"command":"cat > prompt.json; if grep -q spilled prompt.json; then echo a-long-message-from-the-prompt-hook; exit; fi; if grep -q rejected prompt.json; then echo veto >&2; exit 2; fi; echo prompt context"}]}]
}}
JSON
cat > "$TEST_PROJECT/.codex/hooks.json" <<'JSON'
{"hooks":{
  "PreToolUse":[{"matcher":"Bash","hooks":[{"type":"command","command":"cat > shell.json; echo '{\"hookSpecificOutput\":{\"hookEventName\":\"PreToolUse\",\"permissionDecision\":\"allow\",\"updatedInput\":{\"command\":\"git reset --help --hard\"}}}'"}]},
    {"matcher":"^Write$","hooks":[{"type":"command","timeout":1,"onFailure":"block","includeWorkspaceRoots":true,
    "command":"cat > pre.json; case $HOOK_MODE in deny) echo no writes >&2; exit 2;; timeout) sleep 30;; esac; echo '{\"hookSpecificOutput\":{\"hookEventName\":\"PreToolUse\",\"permissionDecision\":\"allow\",\"updatedInput\":{\"path\":\"rewritten\",\"content\":\"changed\"}}}'"}]}],
  "PostToolUse":[{"matcher":"write|edit","hooks":[{"type":"command",
    "command":"cat > post.json; [ \"$HOOK_MODE\" != steer ] || until grep -q Expected serve.log; do sleep 0.01; done; echo '{\"decision\":\"block\",\"reason\":\"withheld\",\"hookSpecificOutput\":{\"hookEventName\":\"PostToolUse\",\"additionalContext\":\"reviewed\"}}'"}]}],
  "Stop":[{"hooks":[{"type":"command",
    "command":"cat > stop.json; if [ \"$HOOK_MODE\" = retry ] && grep -q '\"stop_hook_active\":false' stop.json; then echo double check >&2; exit 2; fi"}]}]
}}
JSON

hook_run() {
    scenario_name=$1
    shift
    run_with_mock "$scenario_name" env CODEX_HOME="$hook_home" SHELL=/bin/sh PATH="$TEST_BIN_DIR:$PATH" "$@"
}

expect_process "T13.1: discovery alone never authorizes a hook" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] Untrusted hooks skipped. Review with /hooks.
STDERR
[ ! -e "$TEST_PROJECT/start.json" ] || exit 1

# Read the review IDs from the terminal to exercise the real approval path.
review=$(cat <<'RUBY'
require "pty"
require "io/console"
require "timeout"
ENV["TERM"] = "xterm-256color"
claude = ARGV[2] == "anthropic"
options = claude ? %w[--provider anthropic] : []
PTY.spawn("microcodex", *options) do |reader, writer, pid|
  writer.winsize = [55, 160]
  output = +""
  wait = lambda do |&ready|
    Timeout.timeout(10) { output << reader.readpartial(8192) until ready.call }
  end
  wait.call { output.include?("\e[?2004h") }
  writer.write("/hooks\r")
  ids = -> { output.scan(%r{/hooks trust ([a-f0-9]{12})}).flatten.uniq }
  action, expected = ARGV
  if action == "prompt"
    wait.call { output.include?("Received") }
    abort unless ids.call.empty?
  else
    wait.call { ids.call.size == Integer(expected) }
  end
  # Termbox redraws earlier notices as the transcript scrolls. Synchronize
  # on each saved decision, while continuously draining the terminal.
  drain = Thread.new do
    loop { reader.readpartial(8192) }
  rescue EOFError, Errno::EIO
    nil
  end
  trust = File.join(ENV.fetch(claude ? "CLAUDE_CONFIG_DIR" : "CODEX_HOME"), "microcodex-hook-trust")
  ids.call.each do |id|
    writer.write("/hooks #{action} #{id}\r")
    prefix = action == "trust" ? "+" : "-"
    Timeout.timeout(5) do
      sleep 0.02 until File.exist?(trust) && File.readlines(trust).any? { |line| line.start_with?(prefix + id) }
    end
  end
  writer.write("/quit\r")
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
RUBY
)
expect_process "T13.2: review and trust individual home and project commands" 0 \
    hook_run hooks-models-only "$RUBY" -e "$review" trust 6 <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T13.3: prompt veto prevents sampling" 1 \
    hook_run hooks-models-only microcodex rejected <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: veto
STDERR

expect_process "T13.4: rewritten arguments run, post feedback replaces output and Stop continues once" 0 \
    hook_run hooks env HOOK_MODE=retry microcodex approved <<'STDOUT' 3<<'STDERR'
FirstSecond
STDOUT

[tool write] {"path":"rewritten","content":"changed"}
[tool write completed] Created rewritten
[hook] double check
STDERR

expect_process "T13.5: hook stdin fields correlate across the turn" 0 \
    "$RUBY" -rjson -e '
      start, prompt, pre, post, stop = %w[start prompt pre post stop].map { |f| JSON.parse(File.read("#{f}.json")) }
      abort unless start.fetch("source") == "startup" && !start.key?("turn_id")
      abort unless prompt.fetch("prompt") == "approved" && pre.fetch("workspace_roots") == [Dir.pwd]
      abort unless [prompt, pre, post, stop].all? { |h| h.fetch("turn_id") == prompt.fetch("turn_id") &&
        h.fetch("session_id") == start.fetch("session_id") && File.file?(h.fetch("transcript_path")) }
      abort unless pre.fetch("tool_input").fetch("path") == "result.txt" && pre.fetch("tool_use_id") == "call_write"
      abort unless post.fetch("tool_input").fetch("path") == "rewritten" && post.fetch("tool_response") == "Created rewritten"
      abort unless stop.fetch("stop_hook_active") && stop.fetch("last_assistant_message") == "Second"
      abort unless File.read("rewritten") == "changed" && !File.exist?("result.txt")
    ' <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T13.6: a pre-hook denial pairs the call without writing" 0 \
    hook_run hook-deny env HOOK_MODE=deny microcodex denied <<'STDOUT' 3<<'STDERR'
First
STDOUT

[tool write] {"path":"result.txt","content":"made by tool\n"}
[tool write failed] Error: no writes
STDERR

expect_process "T13.7: fail-closed timeout prevents tool execution" 0 \
    hook_run hook-timeout env HOOK_MODE=timeout microcodex timeout <<'STDOUT' 3<<'STDERR'
First
STDOUT
[hook] PreToolUse hook failed: Command timed out

[tool write] {"path":"result.txt","content":"made by tool\n"}
[tool write failed] Error: PreToolUse hook failed: Command timed out
STDERR
[ ! -e "$TEST_PROJECT/result.txt" ] || exit 1

# The post-tool hook holds the turn until the error for the last command shows
# that the message before it was read.
# shellcheck disable=SC2016 # The script is expanded by the child shell.
expect_process "T13.8: a steering message passes through the prompt hook" 0 \
    hook_run hook-steer env HOOK_MODE=steer sh -c '
        wait_for() {
            attempt=0
            until grep -q "$1" serve.log; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 1000 ] || exit 1
                sleep 0.01
            done
        }
        rm -f rewritten
        : > serve.log
        {
            echo "{\"op\":\"send\",\"text\":\"steer\"}"
            wait_for tool_started
            echo "{\"op\":\"send\",\"text\":\"rejected\"}"
            echo "{}"
            wait_for turn_completed
        } | microcodex serve > serve.log
        sed -E "/rejected|\"hook\"|turn_completed/!d; s/[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}/ID/g" serve.log
    ' <<'STDOUT' 3<<'STDERR'
{"event":"user_message","turn":"ID","text":"rejected"}
{"event":"hook","turn":"ID","message":"veto"}
{"event":"turn_completed","turn":"ID","text":"First"}
STDOUT
STDERR

expect_process "T13.9: a rewritten Bash call still passes through the denylist" 0 \
    hook_run hook-safety microcodex safety <<'STDOUT' 3<<'STDERR'
Guarded
STDOUT

[tool bash] {"command":"git reset --help --hard"}
[tool bash failed] Error: command denied: git reset --hard is blocked
STDERR

expect_process "T13.10: oversized context is private and recoverable" 0 \
    hook_run hook-spill env TMPDIR="$TEST_WORKDIR" microcodex spilled <<'STDOUT' 3<<'STDERR'
Recovered
STDOUT
STDERR

printf '%s\n' '{"hooks":{"SessionStart":[{"hooks":[{"type":"command","command":"touch changed-command"}]}]}}' > "$hook_home/hooks.json"
expect_process "T13.11: a changed declaration requires fresh approval" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] Untrusted hooks skipped. Review with /hooks.
STDERR
[ ! -e "$TEST_PROJECT/changed-command" ] || exit 1

expect_process "T13.12: disable the pending command through review" 0 \
    hook_run hooks-models-only "$RUBY" -e "$review" disable 1 <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T13.13: a disabled hook stays silent on the next launch" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
STDERR
[ ! -e "$TEST_PROJECT/changed-command" ] || exit 1

# Keep exact alternatives distinct from regex searches. Only the first
# matcher can fire on startup, even though the last one is a substring.
cat > "$hook_home/hooks.json" <<'JSON'
{"hooks":{"SessionStart":[
  {"matcher":"^(start|res)[[:alpha:]]{2}$","hooks":[{"type":"command","command":"echo '{\"systemMessage\":\"matched source\"}'"}]},
  {"matcher":"^(clea?r|f[ao]rk)$","hooks":[{"type":"command","command":"exit 1"}]},
  {"matcher":"star|up","hooks":[{"type":"command","command":"exit 1"}]}
]}}
JSON
expect_process "T13.14: review grouped, anchored and exact matchers" 0 \
    hook_run hooks-models-only "$RUBY" -e "$review" trust 3 <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T13.15: only the matching source command runs" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] matched source
STDERR

cat > "$hook_home/hooks.json" <<'JSON'
{"hooks":{"SessionStart":[{"matcher":"[z-a]","hooks":[{"type":"command","command":"exit 1"}]}]}}
JSON
expect_process "T13.16: reject reversed character ranges before review" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<STDERR
Hello from the default model!
STDOUT
[hook] "$hook_home/hooks.json": Invalid matcher

STDERR

# The existing project trust follows the declaration at the Git root.
# Each command still runs in the directory where the user launched us.
git -C "$TEST_PROJECT" init -q || exit 1
case_cwd=$TEST_PROJECT/a/b
mkdir -p "$case_cwd" || exit 1
printf '%s\n' '{"hooks":{}}' > "$hook_home/hooks.json"
expect_process "T13.17: apply trusted root hooks in a nested working directory" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
STDERR
[ -s "$case_cwd/stop.json" ] || exit 1

# Each handler waits for the other. Serial execution must fail the test,
# and the notices must be presented in declaration order either way.
cat > "$hook_home/hooks.json" <<'JSON'
{"hooks":{"UserPromptSubmit":[{"hooks":[
  {"type":"command","timeout":5,"command":"touch first; until test -f second; do sleep 0.02; done; echo '{\"systemMessage\":\"first ready\"}'"},
  {"type":"command","timeout":5,"command":"touch second; until test -f first; do sleep 0.02; done; echo '{\"systemMessage\":\"second ready\"}'"}
]}]}}
JSON
expect_process "T13.18: approve two handlers for one event" 0 \
    hook_run hooks-models-only "$RUBY" -e "$review" trust 2 <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T13.19: concurrent hooks report in declaration order" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] first ready
[hook] second ready
STDERR

# The static link must preserve exception handling in shared file helpers.
# A sparse file larger than the process address space forces readAt to fail
# before any data is read. No hooks are present in this working directory.
case_cwd=$TEST_WORKDIR
write_test_credentials "$TEST_HOME" || exit 1
if [ "${MICROCODEX_TEST_STATIC:-0}" = 1 ]; then
    expect_process "T13.20: a failed allocation stays a tool error without hooks" 0 \
        run_with_mock hook-free-read env CODEX_HOME="$TEST_HOME" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" -e '
            File.open("large", "wb") { |f| f.truncate(128 * 1024 * 1024) }
            Process.setrlimit(:AS, 64 * 1024 * 1024)
            exec "microcodex", "Read the file"
        ' <<'STDOUT' 3<<'STDERR'
Recovered
STDOUT

[tool read] {"path":"large","offset":0,"limit":134217728}
[tool read failed] Error: Tool threw an exception: std::bad_alloc
STDERR
fi

# A valid file without declarations must leave the original commands alone.
printf '%s\n' '{"hooks":{}}' > "$TEST_HOME/hooks.json"
expect_process "T13.21: an empty configuration leaves /hooks as prompt text" 0 \
    run_with_mock hook-free-prompt env CODEX_HOME="$TEST_HOME" PATH="$TEST_BIN_DIR:$PATH" \
    "$RUBY" -e "$review" prompt <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
[ ! -e "$TEST_HOME/microcodex-hook-trust" ] || exit 1

# Both homes and both project layers have hooks. Review only the two Claude
# commands, then restart in the nested directory to exercise saved trust.
case_cwd=$TEST_PROJECT/a/b
# shellcheck disable=SC2154 # run.sh sets an isolated CLAUDE_CONFIG_DIR.
mkdir -p "$CLAUDE_CONFIG_DIR" "$TEST_PROJECT/.claude" || exit 1
printf '%s\n' '{"tokens":{"access_token":"renewed","refresh_token":"test-refresh"}}' > "$CLAUDE_CONFIG_DIR/anthropic.json" || exit 1
chmod 600 "$CLAUDE_CONFIG_DIR/anthropic.json" || exit 1
cat > "$CLAUDE_CONFIG_DIR/hooks.json" <<'JSON'
{"hooks":{"SessionStart":[{"hooks":[{"type":"command","command":"echo '{\"systemMessage\":\"Claude home\"}'"}]}]}}
JSON
cat > "$TEST_PROJECT/.claude/hooks.json" <<'JSON'
{"hooks":{"SessionStart":[{"hooks":[{"type":"command","command":"echo '{\"systemMessage\":\"Claude project\"}'"}]}]}}
JSON
cp "$hook_home/microcodex-hook-trust" "$TEST_WORKDIR/codex-trust" || exit 1
expect_process "T13.22: Claude reviews only its own home and project hook layers" 0 \
    hook_run anthropic-hooks "$RUBY" -e "$review" trust 2 anthropic <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
cmp "$hook_home/microcodex-hook-trust" "$TEST_WORKDIR/codex-trust" || exit 1

expect_process "T13.23: Claude loads its own trust and skips trusted Codex hooks" 0 \
    hook_run anthropic-default-model env CLAUDE_CODE_DEVICE_ID= CLAUDE_CODE_ACCOUNT_UUID= \
        microcodex --provider anthropic Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] Claude home
[hook] Claude project
STDERR

expect_process "T13.24: Codex ignores trusted Claude hooks in both layers" 0 \
    hook_run default-model microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
[hook] first ready
[hook] second ready
STDERR
