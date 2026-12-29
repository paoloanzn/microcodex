#!/bin/sh
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.

conversation_home=$TEST_WORKDIR/conversation-home
write_test_credentials "$conversation_home" || exit 1

expect_process "T4.1: a completed prompt is saved as a conversation" 0 \
    run_with_mock conversation-first env CODEX_HOME="$conversation_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --model test-model Remember alpha \
        <<'STDOUT' 3<<'STDERR'
Alpha stored
STDOUT
STDERR

set -- "$conversation_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
conversation_id=$(basename "$1" .jsonl)

expect_process "T4.2: show walks the complete saved transcript" 0 \
    env CODEX_HOME="$conversation_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$conversation_id" <<'STDOUT' 3<<'STDERR'
user: Remember alpha
assistant: Alpha stored
STDOUT
STDERR

# Simulate a process dying midway through its next JSONL append. A writable
# resume must discard this tail before committing another complete turn.
printf '%s' '{"type":"turn","number":2' >> "$1" || exit 1

expect_process "T4.3: resume replays exact saved items and commits another turn" 0 \
    run_with_mock conversation-resume env CODEX_HOME="$conversation_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex resume "$conversation_id" \
        Recall beta <<'STDOUT' 3<<'STDERR'
Alpha and beta recalled
STDOUT
STDERR

expect_process "T4.4: show remains complete after resume" 0 \
    env CODEX_HOME="$conversation_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$conversation_id" <<'STDOUT' 3<<'STDERR'
user: Remember alpha
assistant: Alpha stored
user: Recall beta
assistant: Alpha and beta recalled
STDOUT
STDERR

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T4.5: list reads conversation metadata without login" 0 \
    sh -c 'CODEX_HOME="$1" PATH="$2:$PATH" microcodex list | cut -f1,3' \
        sh "$conversation_home" "$TEST_BIN_DIR" <<STDOUT 3<<'STDERR'
$conversation_id	test-model
STDOUT
STDERR

compaction_home=$TEST_WORKDIR/compaction-home
write_test_credentials "$compaction_home" || exit 1

expect_process "T4.6: create context that a later process will compact" 0 \
    run_with_mock compaction-seed env CODEX_HOME="$compaction_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --model test-model \
        Seed compactable context <<'STDOUT' 3<<'STDERR'
Seed response
STDOUT
STDERR

set -- "$compaction_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
compaction_id=$(basename "$1" .jsonl)

expect_process "T4.7: resume compacts old turns before sending the new prompt" 0 \
    run_with_mock compaction-resume env CODEX_HOME="$compaction_home" \
        MICROCODEX_RETAINED_CONTEXT_TOKENS=1 \
        PATH="$TEST_BIN_DIR:$PATH" microcodex resume "$compaction_id" \
        Continue after compaction <<'STDOUT' 3<<'STDERR'
Continued from compacted state
STDOUT
STDERR

expect_process "T4.8: compaction never removes turns from the durable transcript" 0 \
    env CODEX_HOME="$compaction_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$compaction_id" <<'STDOUT' 3<<'STDERR'
user: Seed compactable context
assistant: Seed response
user: Continue after compaction
assistant: Continued from compacted state
STDOUT
STDERR

context_error_home=$TEST_WORKDIR/context-error-home
write_test_credentials "$context_error_home" || exit 1

expect_process "T4.9: create history for context-limit recovery" 0 \
    run_with_mock context-error-seed env CODEX_HOME="$context_error_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --model test-model \
        Seed context error recovery <<'STDOUT' 3<<'STDERR'
Context error seed response
STDOUT
STDERR

set -- "$context_error_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1
context_error_id=$(basename "$1" .jsonl)

expect_process "T4.10: a provider context error compacts and retries once" 0 \
    run_with_mock context-error-retry env CODEX_HOME="$context_error_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex resume "$context_error_id" \
        Recover from context error <<'STDOUT' 3<<'STDERR'
Recovered after retry
STDOUT
STDERR

# --continue must pass over the conversations below, although all of them were
# used later: one of a sub-agent, one without a message, one of another
# directory. The last one is of this directory, but older.
expect_process "T4.11: a sub-agent's conversation is saved" 0 \
    run_with_mock conversation-first env CODEX_HOME="$conversation_home" MICROCODEX_SUB_AGENT=1 \
        PATH="$TEST_BIN_DIR:$PATH" sh -c 'microcodex Remember alpha 2>/dev/null' <<'STDOUT' 3<<'STDERR'
Alpha stored
STDOUT
STDERR

saved=$conversation_home/conversations
sub_agent_file=$(grep -l '"sub_agent":true}$' "$saved"/*.jsonl)
[ -f "$sub_agent_file" ] || exit 1
head -n 1 "$saved/$conversation_id.jsonl" | sed "s/$conversation_id/empty/" > "$saved/empty.jsonl" || exit 1
sed "s/$conversation_id/elsewhere/; s/\"working_directory\":\"/&\/elsewhere/" \
    "$saved/$conversation_id.jsonl" > "$saved/elsewhere.jsonl" || exit 1
sed "s/$conversation_id/older/; s/Remember alpha/Older/" \
    "$saved/$conversation_id.jsonl" > "$saved/older.jsonl" || exit 1
touch -t 203001010000 "$sub_agent_file" "$saved/empty.jsonl" "$saved/elsewhere.jsonl" || exit 1
touch -t 202001010000 "$saved/older.jsonl" || exit 1

expect_process "T4.12: --continue resumes the directory's last used conversation" 0 \
    run_with_mock conversation-resume env CODEX_HOME="$conversation_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --continue Recall beta <<'STDOUT' 3<<'STDERR'
Alpha and beta recalled
STDOUT
STDERR

mkdir -p "$TEST_WORKDIR/unused-directory" || exit 1
previous_case_cwd=$case_cwd
case_cwd=$TEST_WORKDIR/unused-directory
expect_process "T4.13: --continue needs a conversation of the directory" 1 \
    env CODEX_HOME="$conversation_home" PATH="$TEST_BIN_DIR:$PATH" microcodex --continue <<'STDOUT' 3<<'STDERR'
STDOUT
There is no conversation to continue in this directory
STDERR
case_cwd=$previous_case_cwd

# A turn that is killed keeps what it did up to its last request.
crash_home=$TEST_WORKDIR/crash-home
crash_project=$TEST_WORKDIR/crash-project
write_test_credentials "$crash_home" || exit 1
mkdir -p "$crash_project" || exit 1
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
case_cwd=$crash_project expect_process "T4.14: --continue resumes a first turn that was killed" 0 \
    run_with_mock crash env CODEX_HOME="$crash_home" PATH="$TEST_BIN_DIR:$PATH" sh -c '
        microcodex Create the requested file 2>/dev/null &
        while [ ! -e "$0/crash-ready" ] && kill -0 $!; do sleep 0.02; done
        ls "$CODEX_HOME"/conversations/*.turn | wc -l | tr -d " "
        microcodex --continue 2>&1
        # Some shells report the kill before wait runs, so both are silent.
        { kill -9 $!; wait $!; } 2>/dev/null
        microcodex --continue Go on
        ls "$CODEX_HOME"/conversations | wc -l | tr -d " "' "$TEST_WORKDIR/mock-$((tests_run + 2))" <<'STDOUT' 3<<'STDERR'
1
There is no conversation to continue in this directory
Resumed
1
STDOUT
STDERR

# shellcheck disable=SC2016 # Ruby evaluates the JSONL records.
expect_process "T4.15: the killed turn is saved as an interrupted one" 0 \
    "$RUBY" -rjson -e 'turns = ARGF.each_line.map { |line| JSON.parse(line) }.select { |r| r["type"] == "turn" }
        puts turns.map { |turn| [turn["number"], *turn["items"].map { |i| i["role"] || i["type"] }].join(" ") }' \
        "$crash_home"/conversations/*.jsonl <<'STDOUT' 3<<'STDERR'
1 user function_call function_call_output user
2 user assistant
STDOUT
STDERR

# The server asks for a command each time, and each answer leaves the context
# so full that the running turn has to be compacted.
turn_home=$TEST_WORKDIR/compaction-turn-home
write_test_credentials "$turn_home" || exit 1

expect_process "T4.16: a running turn is compacted at the limit, and before that in the background" 0 \
    run_with_mock compaction-turn env CODEX_HOME="$turn_home" \
        PATH="$TEST_BIN_DIR:$PATH" sh -c 'microcodex Long task 2>/dev/null' <<'STDOUT' 3<<'STDERR'
Done
STDOUT
STDERR

expect_process "T4.17: the compacted turn is saved whole, with its last checkpoint" 0 \
    "$RUBY" -rjson -e 'ARGF.each_line.map { |line| JSON.parse(line) }.drop(1).each do |record|
            items = record["items"].map { |item| item["encrypted_content"] || item["role"] || item["type"] }
            puts [record["type"], record["skip_items"], *items].compact.join(" ")
        end' "$turn_home"/conversations/*.jsonl <<'STDOUT' 3<<'STDERR'
turn user function_call function_call_output function_call function_call_output function_call function_call_output assistant
checkpoint 5 user B
STDOUT
STDERR

# Leaves the file as if the process was killed before it saved the turn.
"$RUBY" -e 'path = ARGV.first
    metadata, *turn = File.readlines(path)
    File.write(path, metadata)
    File.write("#{path}.turn", turn.join)' "$turn_home"/conversations/*.jsonl || exit 1
expect_process "T4.18: a killed turn that was compacted resumes from its checkpoint" 0 \
    run_with_mock compaction-recovered env CODEX_HOME="$turn_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --continue Go on <<'STDOUT' 3<<'STDERR'
Went on
STDOUT
STDERR

overflow_home=$TEST_WORKDIR/compaction-overflow-home
write_test_credentials "$overflow_home" || exit 1
expect_process "T4.19: a tool output that does not fit is left out of the compaction request" 0 \
    run_with_mock compaction-overflow env CODEX_HOME="$overflow_home" \
        PATH="$TEST_BIN_DIR:$PATH" sh -c 'microcodex Big output 2>/dev/null' <<'STDOUT' 3<<'STDERR'
It fits
STDOUT
STDERR

# Older versions saved only a summary.
"$RUBY" -rjson -e 'metadata, turn = File.readlines(ARGV.first)
    summary = {type: "checkpoint", generation: 1, through_turn: 1, keep_from_turn: 2, summary: "Old"}
    File.write(ARGV.first, metadata + turn + JSON.generate(summary) + "\n")' "$overflow_home"/conversations/*.jsonl || exit 1
expect_process "T4.20: a checkpoint with a summary still resumes" 0 \
    run_with_mock compaction-summary env CODEX_HOME="$overflow_home" \
        PATH="$TEST_BIN_DIR:$PATH" microcodex --continue Go on <<'STDOUT' 3<<'STDERR'
Resumed from the summary
STDOUT
STDERR

expect_process "T4.21: what the server has counted is not estimated again" 0 \
    run_with_mock compaction-count env CODEX_HOME="$overflow_home" MICROCODEX_COMPACT_AT_TOKENS=40000 \
        PATH="$TEST_BIN_DIR:$PATH" sh -c 'microcodex Count 2>/dev/null' <<'STDOUT' 3<<'STDERR'
Counted
STDOUT
STDERR
