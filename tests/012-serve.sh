#!/bin/sh
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.

# Plays one serve session. Each step is a command line for its stdin, or
# "FILE TEXT", which waits until FILE contains TEXT before the next step.
# The session's stdout is printed with every UUID replaced by ID, and a
# background command's process ID and output file by PID and OUTPUT.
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
done | microcodex serve > "$log"
status=$?
sed -E "s/[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}/ID/g; s/(pid[^0-9]*|Process )[0-9]+/\1PID/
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
    run_with_mock tool-edit env CODEX_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{not json' '{"op":"bogus","id":"a"}' '{"op":"send","text":"Edit the requested file"}' \
        "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"error","message":"Invalid command: Expected a JSON string"}
{"event":"error","id":"a","message":"Expected {\"op\":\"send\",\"text\":\"...\"} or {\"op\":\"interrupt\"}"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_edit","tool":"edit","args":"{\"path\":\"edit-target.txt\",\"old_content\":\"line two\",\"new_content\":\"line two changed\"}"}
{"event":"tool_finished","turn":"ID","call":"call_edit","tool":"edit","output":"Edited edit-target.txt","ok":true,"edit":{"path":"edit-target.txt","hunks":[{"old_start":2,"new_start":2,"lines":[" line one","-line two","+line two changed"," line three"]}]}}
{"event":"text_delta","turn":"ID","text":"Edited edit-target.txt"}
{"event":"turn_completed","turn":"ID","text":"Edited edit-target.txt"}
STDOUT
STDERR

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
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Partial answer"}
{"event":"turn_interrupted","turn":"ID","reason":"Codex turn was interrupted"}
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
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Partial answer"}
{"event":"turn_interrupted","turn":"ID","reason":"Codex turn was interrupted"}
{"event":"steered","text":"continue"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Continued partial answer"}
{"event":"turn_completed","turn":"ID","text":"Continued partial answer"}
STDOUT
STDERR

# The error a bad command gets shows that the messages before it were read.
# The first turn's tool call waits for one, and its final answer for another.
log=$TEST_WORKDIR/serve-steer.log
expect_process "T12.5: the model reads joined steering messages after a tool call, and a later one as the next turn" 0 \
    run_with_mock steer env CODEX_HOME="$serve_home" STEER_LOG="$log" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Start steering test"}' "$log tool_started" \
        '{"op":"send","text":"first"}' '{"op":"send","text":"second"}' '{"op":"tool may end"}' "$log steered" \
        '{"op":"send","text":"third"}' '{"op":"answer may end"}' "$log completed.*Third" \
        <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_wait","tool":"bash","args":"{\"command\":\"until grep -q Expec[t]ed \\\"$STEER_LOG\\\"; do sleep 0.01; done\"}"}
{"event":"error","message":"Expected {\"op\":\"send\",\"text\":\"...\"} or {\"op\":\"interrupt\"}"}
{"event":"tool_finished","turn":"ID","call":"call_wait","tool":"bash","output":"{\"stdout\":\"\",\"stderr\":\"\",\"exit_code\":0}","ok":true}
{"event":"steered","turn":"ID","text":"first\n\nsecond"}
{"event":"error","message":"Expected {\"op\":\"send\",\"text\":\"...\"} or {\"op\":\"interrupt\"}"}
{"event":"text_delta","turn":"ID","text":"First answer"}
{"event":"turn_completed","turn":"ID","text":"First answer"}
{"event":"steered","text":"third"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Third answer"}
{"event":"turn_completed","turn":"ID","text":"Third answer"}
STDOUT
STDERR

# The command ends once the turn is over, so its end has to start the next one.
log=$TEST_WORKDIR/serve-background.log
expect_process "T12.6: a background command that ends while serve is idle starts a turn" 0 \
    run_with_mock background-serve env CODEX_HOME="$serve_home" SERVE_LOG="$log" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Wait in the background"}' "$log completed.*ended" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID"}
{"event":"turn_started","turn":"ID"}
{"event":"tool_started","turn":"ID","call":"call_0","tool":"bash","args":"{\"command\":\"until grep -q turn_comp[l]eted \\\"$SERVE_LOG\\\"; do sleep 0.01; done\",\"background\":true}"}
{"event":"tool_finished","turn":"ID","call":"call_0","tool":"bash","output":"{\"pid\":PID,\"output_file\":\"OUTPUT\"}","ok":true}
{"event":"text_delta","turn":"ID","text":"Waiting"}
{"event":"turn_completed","turn":"ID","text":"Waiting"}
{"event":"steered","text":"<background_command>\nProcess PID ended with exit code 0: until grep -q turn_comp[l]eted \"$SERVE_LOG\"; do sleep 0.01; done\nOutput: OUTPUT\n</background_command>"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"It ended"}
{"event":"turn_completed","turn":"ID","text":"It ended"}
STDOUT
STDERR
