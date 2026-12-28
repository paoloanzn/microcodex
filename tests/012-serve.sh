#!/bin/sh
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.

# Plays one serve session. Each step is a command line for its stdin, or
# "FILE TEXT", which waits until FILE contains TEXT before the next step.
# The session's stdout is printed with every UUID replaced by ID, and a
# background command's process ID and output file by PID and OUTPUT. The
# status lines are left out, and the commands line unless SERVE_COMMANDS is
# set. SERVE_RESUME is a conversation to resume.
# shellcheck disable=SC2016 # The script is expanded by the child shell.
serve_session='
log=$1
shift
for step in "$@"; do
    case $step in
        "{"*) printf "%s\n" "$step" ;;
        *)
            attempt=0
            until grep -q "${step#* }" "${step%% *}" 2>/dev/null; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 1000 ] || exit 1
                sleep 0.01
            done
            ;;
    esac
done | microcodex serve ${SERVE_RESUME:+resume "$SERVE_RESUME"} > "$log"
status=$?
[ -n "$SERVE_COMMANDS" ] || drop="/\"event\":\"commands\"/d"
sed -E "$drop
    /\"event\":\"status\"/d
    s/[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}/ID/g; s/(pid[^0-9]*|Process )[0-9]+/\1PID/
    s#/[^ ]*/microcodex-output\.[A-Za-z0-9]+#OUTPUT#" "$log"
exit "$status"
'

serve_home=$TEST_WORKDIR/serve-home
write_test_credentials "$serve_home" || exit 1
serve_project=$TEST_WORKDIR/serve-project
mkdir -p "$serve_project" || exit 1
printf 'line one\nline two\nline three\n' > "$serve_project/edit-target.txt" || exit 1
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$serve_project

log=$TEST_WORKDIR/serve-edit.log
expect_process "T12.1: serve streams a tool turn as JSON lines and rejects bad commands" 0 \
    run_with_mock tool-edit env CODEX_HOME="$serve_home" SERVE_COMMANDS=1 PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{not json' '{"op":"bogus","id":"a"}' '{"op":"send","text":"Edit the requested file"}' \
        "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"commands","commands":[{"name":"model","description":"Choose the model for the next turns","arguments":"[name]","during_turn":false},{"name":"effort","description":"Choose how hard the model thinks","arguments":"[level]","during_turn":false},{"name":"fast","description":"Turn faster answers on or off, which can use more of your plan","arguments":"[on|off]","during_turn":false},{"name":"context","description":"Choose the size of the context window","arguments":"[tokens|default]","during_turn":false},{"name":"compact","description":"Summarize the conversation context now","during_turn":false},{"name":"rewind","description":"Go back to an earlier message and edit it","arguments":"[turn] [files|chat]","during_turn":false},{"name":"fork","description":"Start a new conversation from an earlier message","arguments":"[turn] [files|chat]","during_turn":false},{"name":"resume","description":"Continue an earlier conversation of this directory","arguments":"[id]","during_turn":false},{"name":"new","description":"Start a new conversation","during_turn":false},{"name":"copy","description":"Copy the last answer","during_turn":false},{"name":"status","description":"Show the model, effort and context usage","during_turn":false},{"name":"ps","description":"List background commands and stop one","arguments":"[stop pid]","during_turn":true},{"name":"quit","description":"Exit MicroCodex","during_turn":true}]}
{"event":"conversation","id":"ID"}
{"event":"error","message":"Invalid command: Expected a JSON string"}
{"event":"error","id":"a","message":"Expected the op send with a text, command, answer or interrupt"}
{"event":"user_message","text":"Edit the requested file"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_edit","tool":"edit","args":"{\"path\":\"edit-target.txt\",\"old_content\":\"line two\",\"new_content\":\"line two changed\"}"}
{"event":"tool_finished","turn":"ID","call":"call_edit","tool":"edit","output":"Edited edit-target.txt","ok":true,"edit":{"path":"edit-target.txt","hunks":[{"old_start":2,"new_start":2,"lines":[" line one","-line two","+line two changed"," line three"]}]}}
{"event":"text_delta","turn":"ID","text":"Edited edit-target.txt"}
{"event":"turn_completed","turn":"ID","text":"Edited edit-target.txt"}
STDOUT
STDERR

edited_id=$(basename "$serve_home"/conversations/*.jsonl .jsonl)

# expect_process increments tests_run before run_with_mock allocates its fixture.
mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
log=$TEST_WORKDIR/serve-interrupt.log
expect_process "T12.2: serve interrupts a turn from stdin and continues the conversation" 0 \
    run_with_mock interrupt-output env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Start interrupt test"}' "$mock_dir/interrupt-ready ready" \
        '{"op":"interrupt"}' "$log turn_interrupted" \
        '{"op":"send","text":"continue"}' "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Start interrupt test"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Partial answer"}
{"event":"turn_interrupted","turn":"ID","reason":"Codex turn was interrupted"}
{"event":"user_message","text":"continue"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Continued partial answer"}
{"event":"turn_completed","turn":"ID","text":"Continued partial answer"}
STDOUT
STDERR

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
log=$TEST_WORKDIR/serve-backoff.log
expect_process "T12.3: interrupt during retry backoff ends the same turn" 0 \
    run_with_mock interrupt-retry env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Interrupt the retry"}' "$mock_dir/interrupt-ready ready" \
        '{"op":"interrupt"}' "$log turn_interrupted" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Interrupt the retry"}
{"event":"turn_started","turn":"ID"}
{"event":"turn_interrupted","turn":"ID","reason":"Codex turn was interrupted"}
STDOUT
STDERR

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
log=$TEST_WORKDIR/serve-steer-interrupt.log
expect_process "T12.4: an interrupt sends an unread steering message as the next turn" 0 \
    run_with_mock interrupt-output env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Start interrupt test"}' "$mock_dir/interrupt-ready ready" \
        '{"op":"send","text":"continue"}' '{"op":"interrupt"}' "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Start interrupt test"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Partial answer"}
{"event":"turn_interrupted","turn":"ID","reason":"Codex turn was interrupted"}
{"event":"user_message","text":"continue"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Continued partial answer"}
{"event":"turn_completed","turn":"ID","text":"Continued partial answer"}
STDOUT
STDERR

# The error a bad command gets shows that the messages before it were read.
# The first turn's tool call waits for one, and its final answer for another.
mkdir -p "$serve_home/skills/steered" || exit 1
printf -- '---\nname: steered\ndescription: Called by a steering message.\n---\n' > "$serve_home/skills/steered/SKILL.md"
log=$TEST_WORKDIR/serve-steer.log
expect_process "T12.5: the model reads joined steering messages after a tool call, and a later one as the next turn" 0 \
    run_with_mock steer env CODEX_HOME="$serve_home" STEER_LOG="$log" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Start steering test"}' "$log tool_started" \
        '{"op":"send","text":"first"}' '{"op":"send","text":"$steered second"}' '{"op":"tool may end"}' "$log first.n.n.steered second" \
        '{"op":"send","text":"third"}' '{"op":"answer may end"}' "$log completed.*Third" \
        <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Start steering test"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_wait","tool":"bash","args":"{\"command\":\"until grep -q Expec[t]ed \\\"$STEER_LOG\\\"; do sleep 0.01; done\"}"}
{"event":"error","message":"Expected the op send with a text, command, answer or interrupt"}
{"event":"tool_finished","turn":"ID","call":"call_wait","tool":"bash","output":"{\"stdout\":\"\",\"stderr\":\"\",\"exit_code\":0}","ok":true}
{"event":"user_message","turn":"ID","text":"first\n\n$steered second"}
{"event":"error","message":"Expected the op send with a text, command, answer or interrupt"}
{"event":"text_delta","turn":"ID","text":"First answer"}
{"event":"turn_completed","turn":"ID","text":"First answer"}
{"event":"user_message","text":"third"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Third answer"}
{"event":"turn_completed","turn":"ID","text":"Third answer"}
STDOUT
STDERR

steered_id=$(basename "$(grep -l "Start steering test" "$serve_home"/conversations/*.jsonl)" .jsonl)
log=$TEST_WORKDIR/serve-skill-history.log
expect_process "T12.15: a resumed conversation does not show the text of the skills it called" 0 \
    run_with_mock hooks-models-only env CODEX_HOME="$serve_home" SERVE_RESUME="$steered_id" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" "$log Third" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","turn":"ID","text":"Start steering test"}
{"event":"tool_started","turn":"ID","call":"call_wait","tool":"bash","args":"{\"command\":\"until grep -q Expec[t]ed \\\"$STEER_LOG\\\"; do sleep 0.01; done\"}"}
{"event":"tool_finished","turn":"ID","call":"call_wait","output":"{\"stdout\":\"\",\"stderr\":\"\",\"exit_code\":0}","ok":true}
{"event":"user_message","turn":"ID","text":"first\n\n$steered second"}
{"event":"text_delta","turn":"ID","text":"First answer"}
{"event":"turn_completed","turn":"ID"}
{"event":"user_message","turn":"ID","text":"third"}
{"event":"text_delta","turn":"ID","text":"Third answer"}
{"event":"turn_completed","turn":"ID"}
STDOUT
STDERR

# The command ends once the turn is over, so its end has to start the next one.
log=$TEST_WORKDIR/serve-background.log
expect_process "T12.6: a background command that ends while serve is idle starts a turn" 0 \
    run_with_mock background-serve env CODEX_HOME="$serve_home" SERVE_LOG="$log" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Wait in the background"}' "$log completed.*ended" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Wait in the background"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_0","tool":"bash","args":"{\"command\":\"until grep -q turn_comp[l]eted \\\"$SERVE_LOG\\\"; do sleep 0.01; done\",\"background\":true}"}
{"event":"tool_finished","turn":"ID","call":"call_0","tool":"bash","output":"{\"pid\":PID,\"output_file\":\"OUTPUT\"}","ok":true}
{"event":"text_delta","turn":"ID","text":"Waiting"}
{"event":"turn_completed","turn":"ID","text":"Waiting"}
{"event":"notice","message":"Process PID ended with exit code 0: until grep -q turn_comp[l]eted \"$SERVE_LOG\"; do sleep 0.01; done\nOutput: OUTPUT"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"It ended"}
{"event":"turn_completed","turn":"ID","text":"It ended"}
STDOUT
STDERR

# Does through serve what T11.1 does in the terminal UI, against the same mock
# scenario, so both must send the same requests. Prints what a client shows.
serve_driver=$(cat <<'RUBY'
require "json"
require "timeout"

mock_dir = ARGV.fetch(0)
serve = IO.popen(["microcodex", "serve"], "r+")
send = ->(op, **members) { serve.puts(JSON.generate({op: op, **members})) }
run = ->(line) { send.call("command", text: line) }
# The next event of that name, and optionally with those members. Skipped
# errors would hide a failure, so they end the test.
wait = lambda do |name, **members|
  Timeout.timeout(10) do
    loop do
      event = JSON.parse(serve.readline, symbolize_names: true)
      return event if event[:event] == name && members.all? { |key, value| event[key] == value }
      abort "unexpected error: #{event[:message]}" if event[:event] == "error"
    end
  end
end
exists = ->(file) { Timeout.timeout(10) { sleep 0.01 until File.exist?(File.join(mock_dir, file)) } }
fails = -> { puts "error: #{wait.call("error")[:message]}" }
says = -> { puts wait.call("notice")[:message] }
ends = lambda do
  wait.call("status", busy: true)
  wait.call("status", busy: false)
end
# Opens a picker and chooses the option `step` rows from the selected one.
pick = lambda do |line, step|
  run.call(line)
  picker = wait.call("picker")
  option = picker[:options].fetch(picker[:selected] + step)
  puts "#{picker[:title]}: #{option[:label]}"
  run.call(option[:command])
end

run.call("/compact extra")
fails.call
run.call("/compact")
fails.call
run.call("/copy")
fails.call
run.call("/status")
says.call
pick.call("/effort", 1)
says.call
run.call("/etc/hosts is fine") # Not a command, so a client sends it.
fails.call
send.call("send", text: "/etc/hosts is fine")
exists.call("request-1.txt")
run.call("/new")
fails.call
send.call("send", text: "second")
puts "#{ends.call[:context_percent]}% context"
run.call("/copy")
puts "copy: #{wait.call("copy")[:text]}"
run.call("/effort low")
says.call
run.call("/model nope")
fails.call
pick.call("/model", 1)
says.call
run.call("/new")
send.call("send", text: "third")
ends.call

run.call("/compact")
exists.call("interrupt-ready")
send.call("send", text: "too early")
fails.call
send.call("interrupt")
fails.call
run.call("/compact")
says.call
send.call("send", text: "after compact")
ends.call
run.call("/rewind 9")
fails.call
pick.call("/rewind", -1)
send.call("send", text: "#{wait.call("draft")[:text]} again")
ends.call

send.call("answer", answers: ["None"])
fails.call
run.call("/new")
send.call("send", text: "Ask me")
puts JSON.generate(wait.call("questions")[:questions])
send.call("answer", answers: ["Flat JSON files"])
fails.call
send.call("answer", answers: ["Flat JSON files", "Linux, macOS, BSD"])
puts wait.call("user_message")[:text]
puts wait.call("questions")[:questions].first[:question]
run.call("/model gpt-6.3-astra")
says.call
run.call("/resume nope")
fails.call
send.call("send", text: "kept")
ends.call
run.call("/resume")
# Conversations used in the same second are listed in any order.
option = wait.call("picker")[:options].find { |choice| choice[:description] == "/etc/hosts is fine" }
run.call(option[:command])
wait.call("conversation")
until (event = JSON.parse(serve.readline))["event"] == "notice"
  puts "#{event["event"]}: #{event["text"]}".rstrip
end
send.call("send", text: "fourth")
ends.call
run.call("/quit")
Timeout.timeout(5) { serve.read }
serve.close
exit($?.exitstatus || 1)
RUBY
)

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
expect_process "T12.7: serve has the terminal UI's commands, pickers, questions and history" 0 \
    run_with_mock slash-commands env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_COMPACT_AT_TOKENS=0 \
        "$RUBY" -e "$serve_driver" "$mock_dir" <<'STDOUT' 3<<'STDERR'
error: '/compact' takes no arguments
error: Could not compact context: There are no completed turns to compact
error: There is no answer to copy
Model: gpt-6.3-astra
Reasoning effort: medium
Fast mode: off
Saved turns: 0
Context: 0 of 258,400 tokens (0.0%), automatic compaction off
Reasoning effort: high
Reasoning effort set to high
error: Unknown command '/etc/hosts is fine'
error: '/new' is not available while a turn is running
46% context
copy: Command test reply
Reasoning effort set to low
error: /model: unsupported model 'nope' (expected one of: gpt-6.3-astra, gpt-6.2-sol, gpt-6.2-astra, gpt-6-sol, gpt-6-astra, gpt-6-luna, gpt-5.6-sol, test-model)
Model: gpt-6.2-sol
Model set to gpt-6.2-sol
error: The message cannot be sent while a command is running
error: Context compaction interrupted
Context compacted
error: There is no saved turn 9
Rewind to: third
error: There are no questions to answer
[{"question":"Which storage should the cache use?","header":"Storage","multi_select":false,"options":[{"label":"SQLite","description":"One file"},{"label":"Flat JSON files","description":"No dependency"}]},{"question":"Which platforms must it support?","header":"Platforms","multi_select":true,"options":[{"label":"Linux","description":"x86_64 and arm64"},{"label":"macOS","description":"arm64"},{"label":"Windows","description":"x86_64"}]}]
error: Expected 2 answers
My answers to your questions:
- Which storage should the cache use? Flat JSON files
- Which platforms must it support? Linux, macOS, BSD
Anything else?
Model set to gpt-6.3-astra
error: Conversation 'nope' was not found
user_message: /etc/hosts is fine
text_delta: Command test reply
turn_completed:
user_message: second
text_delta: Command test reply
turn_completed:
STDOUT
STDERR

log=$TEST_WORKDIR/serve-resume.log
expect_process "T12.8: serve shows a resumed conversation as the events its turns had" 0 \
    run_with_mock hooks-models-only env CODEX_HOME="$serve_home" SERVE_RESUME="$edited_id" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" "$log status" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","turn":"ID","text":"Edit the requested file"}
{"event":"tool_started","turn":"ID","call":"call_edit","tool":"edit","args":"{\"path\":\"edit-target.txt\",\"old_content\":\"line two\",\"new_content\":\"line two changed\"}"}
{"event":"tool_finished","turn":"ID","call":"call_edit","output":"Edited edit-target.txt","ok":true}
{"event":"text_delta","turn":"ID","text":"Edited edit-target.txt"}
{"event":"turn_completed","turn":"ID"}
STDOUT
STDERR

# In a git repository, which snapshots need. The tool events are left out: the
# commands run at the same time and end in any order.
receipt_project=$TEST_WORKDIR/receipt-project
mkdir -p "$receipt_project" || exit 1
(cd "$receipt_project" && git init -q && printf 'one\n' > edit-target.txt && printf 'mine\n' > untracked.txt) || exit 1
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$receipt_project
log=$TEST_WORKDIR/serve-receipt.log
expect_process "T12.9: a turn that changed files or had commands fail ends with a receipt, and another does not" 0 \
    run_with_mock receipt env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_WORKSPACE_SNAPSHOTS=1 \
        sh -c "($serve_session) | grep -v tool_" serve-session "$log" \
        '{"op":"send","text":"Change files"}' "$log new.tokens" \
        '{"op":"send","text":"Change nothing"}' "$log completed.*Nothing" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"user_message","text":"Change files"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"All good"}
{"event":"turn_completed","turn":"ID","text":"All good"}
{"event":"notice","turn":"ID","message":"2 files changed, 2 insertions(+) · 2 commands failed · 2k new tokens"}
{"event":"user_message","text":"Change nothing"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Nothing to do"}
{"event":"turn_completed","turn":"ID","text":"Nothing to do"}
STDOUT
STDERR

# The stand-in for gh prints the file that the turn edits.
pull_request_project=$TEST_WORKDIR/pull-request-project
mkdir -p "$pull_request_project" && git init -q "$pull_request_project" || exit 1
printf 'PR #7 line two\n' > "$pull_request_project/edit-target.txt" || exit 1
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$pull_request_project
log=$TEST_WORKDIR/serve-pull-request.log
expect_process "T12.10: serve reports the branch's pull request, and checks it again after a turn" 0 \
    run_with_mock tool-edit env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        TEST_PULL_REQUEST_FILE=edit-target.txt sh -c "($serve_session) | grep pull_request" serve-session "$log" \
        "$log pull_request" '{"op":"send","text":"Edit the requested file"}' "$log request.*changed" \
        <<'STDOUT' 3<<'STDERR'
{"event":"pull_request","text":"PR #7 line two"}
{"event":"pull_request","text":"PR #7 line two changed"}
STDOUT
STDERR

# The server refuses the second and the third turn. The second one starts while
# the first is compacted in the background, and the third is itself compacted.
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$serve_project
log=$TEST_WORKDIR/serve-compaction.log
expect_process "T12.11: the context is compacted in the background after a turn, and a failed turn is taken back" 0 \
    run_with_mock compaction-serve env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "($serve_session) | grep -E \"text_delta|error\"" serve-session "$log" \
        '{"op":"send","text":"First"}' "$log turn_completed" '{"op":"send","text":"Second"}' "$log refused" \
        '{"op":"send","text":"Third"}' "$log refused.again" '{"op":"send","text":"Fourth"}' "$log completed.*Four" <<'STDOUT' 3<<'STDERR'
{"event":"text_delta","turn":"ID","text":"One"}
{"event":"error","turn":"ID","message":"Codex API returned HTTP 400: refused"}
{"event":"error","turn":"ID","message":"Codex API returned HTTP 400: refused again"}
{"event":"text_delta","turn":"ID","text":"Four"}
STDOUT
STDERR

# 900000 is above every model's maximum in the catalog.
log=$TEST_WORKDIR/serve-context.log
expect_process "T12.12: the context window is set by its variable and /context, up to the model's maximum, also for sub-agents" 0 \
    run_with_mock context-window env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        MICROCODEX_CONTEXT_WINDOW_TOKENS=900000 \
        sh -c "($serve_session) | grep -E \"picker|notice|error\"" serve-session "$log" \
        '{"op":"command","text":"/status"}' '{"op":"command","text":"/context"}' \
        '{"op":"command","text":"/context 600000"}' '{"op":"send","text":"Ask a sub-agent"}' "$log false.*percent.:21" \
        '{"op":"command","text":"/context 100000"}' \
        '{"op":"command","text":"/context 600000"}' '{"op":"command","text":"/model gpt-5.6-sol"}' \
        '{"op":"command","text":"/context"}' '{"op":"command","text":"/model gpt-6.2-sol"}' \
        '{"op":"command","text":"/context default"}' '{"op":"command","text":"/context 500k"}' <<'STDOUT' 3<<'STDERR'
{"event":"notice","message":"Model: gpt-6.3-astra\nReasoning effort: medium\nFast mode: off\nSaved turns: 0\nContext: 0 of 828,400 tokens (0.0%), compacts at 784,800"}
{"event":"picker","title":"Context window: 872,000 tokens","selected":2,"options":[{"label":"272,000","description":"default","command":"/context default"},{"label":"500,000","command":"/context 500000"},{"label":"872,000","description":"maximum","command":"/context 872000"}]}
{"event":"notice","message":"Context window set to 600,000 tokens, compacts at 540,000"}
{"event":"notice","message":"Context window set to 100,000 tokens, compacts at 90,000\nThe context (120,000 tokens) is over this model's compaction limit, so it is compacted before the next request"}
{"event":"notice","message":"Context window set to 600,000 tokens, compacts at 540,000"}
{"event":"notice","message":"Model set to gpt-5.6-sol"}
{"event":"picker","title":"Context window: 272,000 tokens","selected":0,"options":[{"label":"272,000","description":"default","command":"/context default"}]}
{"event":"notice","message":"Model set to gpt-6.2-sol"}
{"event":"notice","message":"Context window set to 500,000 tokens, compacts at 450,000"}
{"event":"error","message":"Usage: /context [tokens|default]"}
STDOUT
STDERR

expect_process "T12.13: /context needs the model's limits from the catalog" 0 \
    run_with_mock hooks-models-only env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'echo "{\"op\":\"command\",\"text\":\"/context\"}" | microcodex --model other serve | grep error' \
        <<'STDOUT' 3<<'STDERR'
{"event":"error","message":"/context: the models catalog has no context window for other"}
STDOUT
Warning: Models API did not return metadata for 'other'. Using built-in context limits.
STDERR

# The variable turns fast mode on. The sub-agents inherit it, so they show that
# /fast wins over it.
log=$TEST_WORKDIR/serve-fast.log
expect_process "T12.14: /fast turns fast mode on and off, also for sub-agents, on models that have one" 0 \
    run_with_mock fast-serve env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_FAST=1 \
        sh -c "($serve_session) | grep -E \"event.:.(notice|error)\"; grep -o \"model.:.gpt.*fast[^,]*\" $log | uniq" serve-session "$log" \
        '{"op":"command","text":"/fast"}' '{"op":"send","text":"One"}' "$log false.*percent.:46" \
        '{"op":"command","text":"/fast on"}' '{"op":"send","text":"Two"}' "$log false.*percent.:50" \
        '{"op":"command","text":"/model gpt-5.6-sol"}' "$log 5.6-sol.*fast.:false" \
        '{"op":"command","text":"/fast"}' '{"op":"command","text":"/fast maybe"}' \
        '{"op":"command","text":"/model gpt-6-sol"}' "$log 6-sol.*fast.:true" '{"op":"command","text":"/fast off"}' <<'STDOUT' 3<<'STDERR'
{"event":"notice","message":"Fast mode off"}
{"event":"notice","message":"Fast mode on"}
{"event":"notice","message":"Model set to gpt-5.6-sol"}
{"event":"error","message":"The models catalog has no fast mode for gpt-5.6-sol"}
{"event":"error","message":"Usage: /fast [on|off]"}
{"event":"notice","message":"Model set to gpt-6-sol"}
{"event":"notice","message":"Fast mode off"}
model":"gpt-6.3-astra","effort":"medium","fast":true
model":"gpt-6.3-astra","effort":"medium","fast":false
model":"gpt-6.3-astra","effort":"medium","fast":true
model":"gpt-5.6-sol","effort":"medium","fast":false
model":"gpt-6-sol","effort":"medium","fast":true
model":"gpt-6-sol","effort":"medium","fast":false
STDOUT
STDERR
