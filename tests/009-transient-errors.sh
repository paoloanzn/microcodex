#!/bin/sh

# A transient failure repeats the same sampling request, also when it cuts a
# reply. Once retries are exhausted, the turn remains resumable.

remote_home=$TEST_WORKDIR/remote-home
write_test_credentials "$remote_home" || exit 1

expect_process "T9.1: persistent HTTP 503 aborts the turn after three retries" 1 \
    run_with_mock remote-503 env CODEX_HOME="$remote_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Trigger remote failure <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: Codex API returned HTTP 503: service unavailable
STDERR

set -- "$remote_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
remote_id=$(basename "$1" .jsonl)

expect_process "T9.2: the aborted 503 turn is saved with its marker" 0 \
    grep -q "<turn_aborted>" "$remote_home"/conversations/*.jsonl <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T9.3: continuing after the 503 resumes from the aborted turn" 0 \
    run_with_mock remote-continue env CODEX_HOME="$remote_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex resume "$remote_id" continue <<'STDOUT' 3<<'STDERR'
Continued after remote failure
STDOUT
STDERR

drop_home=$TEST_WORKDIR/drop-home
write_test_credentials "$drop_home" || exit 1

expect_process "T9.4: a mid-stream drop aborts the turn once the retries fail too" 1 \
    run_with_mock stream-drop env CODEX_HOME="$drop_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Survive a mid-stream drop <<'STDOUT' 3<<'STDERR'
Partial then drop


STDOUT
Agent failed: HTTP request failed: Empty reply from server
STDERR

set -- "$drop_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
drop_id=$(basename "$1" .jsonl)

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T9.5: the dropped turn keeps its partial text and marker" 0 \
    sh -c 'grep -q "Partial then drop" "$0"/conversations/*.jsonl && grep -q "<turn_aborted>" "$0"/conversations/*.jsonl' "$drop_home" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T9.6: continuing after the drop resumes from the partial text" 0 \
    run_with_mock remote-continue env CODEX_HOME="$drop_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex resume "$drop_id" continue <<'STDOUT' 3<<'STDERR'
Continued after remote failure
STDOUT
STDERR

stream_home=$TEST_WORKDIR/stream-home
write_test_credentials "$stream_home" || exit 1

expect_process "T9.7: terminal stream verdicts stay transactional" 1 \
    run_with_mock stream-error env CODEX_HOME="$stream_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Trigger stream failure <<'STDOUT' 3<<'STDERR'
doomed
STDOUT
Agent failed: boom
STDERR

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T9.8: the transactional stream failure saves no aborted turn" 0 \
    sh -c '! grep -q "<turn_aborted>" "$0"/conversations/*.jsonl' "$stream_home" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

retry_home=$TEST_WORKDIR/retry-home
write_test_credentials "$retry_home" || exit 1
# The real write tool refuses to overwrite an existing file.
retry_project=$TEST_WORKDIR/retry-project
mkdir -p "$retry_project" || exit 1
case_cwd=$retry_project expect_process "T9.9: a dropped connection and a 503 recover without rerunning the tool" 0 \
    run_with_mock tool-write-retry env CODEX_HOME="$retry_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Create the requested file <<'STDOUT' 3<<'STDERR'
Created result.txt
STDOUT

[tool write] {"path":"result.txt","content":"made by tool\n"}
[tool write completed] Created result.txt
STDERR

# shellcheck disable=SC2016 # Ruby evaluates the JSONL records.
expect_process "T9.10: recovery saves one clean turn with a single tool call and output" 0 \
    "$RUBY" -rjson -e 'turns = ARGF.each_line.map { |line| JSON.parse(line) }.select { |r| r["type"] == "turn" }
        abort unless turns.size == 1
        items = turns.first.fetch("items")
        abort unless items.map { |i| i["role"] || i["type"] } == %w[user function_call function_call_output assistant]' \
        "$retry_home"/conversations/*.jsonl <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

limit_home=$TEST_WORKDIR/limit-home
write_test_credentials "$limit_home" || exit 1
expect_process "T9.11: rate limits are waited out, for as long as the server asks" 0 \
    run_with_mock rate-limit env CODEX_HOME="$limit_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Wait for the limit <<'STDOUT' 3<<'STDERR'
Allowed again
STDOUT
STDERR

tool_drop_home=$TEST_WORKDIR/tool-drop-home
write_test_credentials "$tool_drop_home" || exit 1
tool_drop_project=$TEST_WORKDIR/tool-drop-project
mkdir -p "$tool_drop_project" || exit 1
# The second message is sent by the process that saw the drop, so it continues
# from the conversation in memory.
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
case_cwd=$tool_drop_project expect_process "T9.12: tool calls of a dropped stream get an output without running" 0 \
    run_with_mock tool-drop env CODEX_HOME="$tool_drop_home" PATH="$TEST_BIN_DIR:$PATH" sh -c '
        wait_for() {
            attempt=0
            until grep -q "$1" "$0"; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 1000 ] || exit 1
                sleep 0.01
            done
        }
        : > "$0"
        {
            echo "{\"op\":\"send\",\"text\":\"Create the requested file\"}"
            wait_for "\"turn_interrupted\""
            echo "{\"op\":\"send\",\"text\":\"continue\"}"
            wait_for "\"turn_completed\""
        } | microcodex serve > "$0"
        sed -n "s/.*\"turn_completed\".*\"text\":\(.*\)}/\1/p" "$0"
        ls' "$TEST_WORKDIR/tool-drop.log" <<'STDOUT' 3<<'STDERR'
"Continued after the drop"
result.txt
STDOUT
STDERR

set -- "$tool_drop_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
tool_drop_file=$1
tool_drop_id=$(basename "$1" .jsonl)

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
case_cwd=$tool_drop_project expect_process "T9.13: the reopened conversation replays those outputs" 0 \
    run_with_mock tool-drop-resume env CODEX_HOME="$tool_drop_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex resume "$0" continue && ls' "$tool_drop_id" <<'STDOUT' 3<<'STDERR'
Continued after the drop
result.txt
STDOUT
STDERR

# Earlier versions saved such a turn without the outputs. Here the turn was
# also compacted while it ran, up to its first tool result.
# shellcheck disable=SC2016 # Ruby evaluates the JSONL records.
"$RUBY" -rjson -e '
    metadata, turn = File.readlines(ARGV[0]).first(2).map { |line| JSON.parse(line) }
    turn["items"].reject! { |i| i["type"] == "function_call_output" && i["call_id"].start_with?("call_dropped") }
    abort unless turn["items"].size == 6
    checkpoint = {type: "checkpoint", generation: 1, through_turn: 1, keep_from_turn: 1, skip_items: 3,
                  items: turn["items"].first(1)}
    File.write(ARGV[0], [metadata, turn, checkpoint].map { |record| JSON.generate(record) + "\n" }.join)' \
    "$tool_drop_file" || exit 1

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
case_cwd=$tool_drop_project expect_process "T9.14: resume repairs an interrupted turn saved without those outputs" 0 \
    run_with_mock tool-drop-resume env CODEX_HOME="$tool_drop_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex resume "$0" continue && ls' "$tool_drop_id" <<'STDOUT' 3<<'STDERR'
Continued after the drop
result.txt
STDOUT
STDERR

reset_home=$TEST_WORKDIR/reset-home
write_test_credentials "$reset_home" || exit 1
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T9.15: a reply cut by a connection reset starts over and completes" 0 \
    run_with_mock stream-reset env CODEX_HOME="$reset_home" PATH="$TEST_BIN_DIR:$PATH" sh -c '
        : > "$0"
        {
            echo "{\"op\":\"send\",\"text\":\"Survive a reset\"}"
            attempt=0
            until grep -q "\"turn_[ci]\|\"error\"" "$0"; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 1000 ] || exit 1
                sleep 0.01
            done
        } | microcodex serve > "$0"
        sed -n "/turn_started/,\$ { /\"status\"/d; s/\"turn\":\"[^\"]*\"/\"turn\":\"ID\"/; p; }" "$0"' \
        "$TEST_WORKDIR/reset.log" <<'STDOUT' 3<<'STDERR'
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Cut sho"}
{"event":"text_delta","turn":"ID","text":"\n\n"}
{"event":"notice","turn":"ID","message":"HTTP request failed: Receive failure: Connection reset by peer. Starting the reply over."}
{"event":"text_delta","turn":"ID","text":"Whole reply"}
{"event":"turn_completed","turn":"ID","text":"Whole reply"}
STDOUT
STDERR

# shellcheck disable=SC2016 # Ruby evaluates the JSONL records.
expect_process "T9.16: the saved turn holds only the whole reply" 0 \
    "$RUBY" -rjson -e 'turns = ARGF.each_line.map { |line| JSON.parse(line) }.select { |r| r["type"] == "turn" }
        puts turns.flat_map { |turn| turn.fetch("items") }.map { |item| item.dig("content", 0, "text") || item["type"] }' \
        "$reset_home"/conversations/*.jsonl <<'STDOUT' 3<<'STDERR'
Survive a reset
Whole reply
STDOUT
STDERR
