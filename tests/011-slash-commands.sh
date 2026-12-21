#!/bin/sh
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.

slash_home=$TEST_WORKDIR/slash-home
write_test_credentials "$slash_home" || exit 1

# expect_process increments tests_run before run_with_mock allocates its fixture.
mock_number=$((tests_run + 2))
mock_dir=$TEST_WORKDIR/mock-$mock_number
expect_process "T11.1: slash commands change effort and model, reset, compact, rewind, resume, refuse during a turn and quit; ask_user_question answers go out as the next message" 0 \
    run_with_mock slash-commands env CODEX_HOME="$slash_home" PATH="$TEST_BIN_DIR:$PATH" MICROCODEX_COMPACT_AT_TOKENS=0 \
        "$RUBY" "$TEST_DIR/slash-commands-ui.rb" microcodex "$mock_dir" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

# /model gpt-6.2-sol ran after the first conversation's two turns, so only that
# file has a record of it. The conversation /new started was created with the
# new model. Two matching files would give two lines, which is not a file.
switched_file=$(grep -l '"type":"model","model":"gpt-6.2-sol"' "$slash_home"/conversations/*.jsonl)
[ -f "$switched_file" ] || exit 1
switched_id=$(basename "$switched_file" .jsonl)

expect_process "T11.2: resume continues with the model chosen with /model" 0 \
    run_with_mock model-resume env CODEX_HOME="$slash_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex resume "$switched_id" After the switch <<'STDOUT' 3<<'STDERR'
Resumed with the new model
STDOUT
STDERR

expect_process "T11.3: resuming with the saved model, here and with /resume, adds no model record" 0 \
    grep -c '"type":"model"' "$switched_file" <<'STDOUT' 3<<'STDERR'
1
STDOUT
STDERR

compacted_file=$(grep -l '"type":"checkpoint"' "$slash_home"/conversations/*.jsonl)
[ -f "$compacted_file" ] || exit 1
expect_process "T11.4: compaction saves one checkpoint, and rewind appends a marker instead of removing turns" 0 \
    "$RUBY" -rjson -e 'puts File.readlines(ARGV.first).map { |line| JSON.parse(line).fetch("type") }' \
        "$compacted_file" <<'STDOUT' 3<<'STDERR'
conversation
turn
checkpoint
turn
rewind
turn
STDOUT
STDERR

compacted_id=$(basename "$compacted_file" .jsonl)
expect_process "T11.5: show skips the turns a rewind dropped" 0 \
    env CODEX_HOME="$slash_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$compacted_id" <<'STDOUT' 3<<'STDERR'
user: third again
assistant: Command test reply
STDOUT
STDERR

# Workspace snapshots, in a scratch git repository so the files that /rewind
# restores are not this repository's.
snapshot_home=$TEST_WORKDIR/snapshot-home
snapshot_repo=$TEST_WORKDIR/snapshot-repo
write_test_credentials "$snapshot_home" || exit 1
mkdir -p "$snapshot_repo" || exit 1
(
    cd "$snapshot_repo" &&
        git init -q &&
        printf 'original\n' > notes.txt &&
        git add notes.txt &&
        git -c user.name=test -c user.email=test@example.com commit -q -m initial
) || exit 1
previous_case_cwd=$case_cwd
case_cwd=$snapshot_repo

mock_number=$((tests_run + 2))
mock_dir=$TEST_WORKDIR/mock-$mock_number
expect_process "T11.6: /rewind restores files from the turn's snapshot, and /fork chat-only starts a new conversation" 0 \
    run_with_mock workspace-snapshots env CODEX_HOME="$snapshot_home" PATH="$TEST_BIN_DIR:$PATH" \
        MICROCODEX_WORKSPACE_SNAPSHOTS=1 "$RUBY" "$TEST_DIR/snapshots-ui.rb" microcodex "$mock_dir" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

# The fork is the file with two rewind records: its copy of the original's
# records, then the rewind to turn 1.
fork_file=$(grep -c '"type":"rewind"' "$snapshot_home"/conversations/*.jsonl | sed -n 's/:2$//p')
[ -f "$fork_file" ] || exit 1
for original_file in "$snapshot_home"/conversations/*.jsonl; do
    [ "$original_file" != "$fork_file" ] && break
done
[ -f "$original_file" ] && [ "$original_file" != "$fork_file" ] || exit 1

expect_process "T11.7: every turn records a snapshot, and the fork copies the original's records" 0 \
    "$RUBY" -rjson -e 'ARGV.each { |path| puts File.readlines(path).map { |line| record = JSON.parse(line); record.fetch("type") + (record.key?("snapshot") ? "+snapshot" : "") }.join(" ") }' \
        "$original_file" "$fork_file" <<'STDOUT' 3<<'STDERR'
conversation turn+snapshot rewind turn+snapshot turn+snapshot
conversation turn+snapshot rewind turn+snapshot turn+snapshot rewind turn+snapshot
STDOUT
STDERR

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T11.8: show prints the fork, and the original keeps its last turn" 0 \
    env CODEX_HOME="$snapshot_home" PATH="$TEST_BIN_DIR:$PATH" sh -c 'microcodex show "$1" && microcodex show "$2"' sh \
        "$(basename "$fork_file" .jsonl)" "$(basename "$original_file" .jsonl)" <<'STDOUT' 3<<'STDERR'
user: Change the notes
assistant: Left alone
user: Write second
assistant: Forked reply
user: Change the notes
assistant: Left alone
user: Write second
tool edit: {"path":"notes.txt","old_content":"original","new_content":"second"}
tool output call_notes: Edited notes.txt
assistant: Second written
STDOUT
STDERR

expect_process "T11.9: snapshots keep a ref each and leave the index, HEAD and git status alone" 0 \
    sh -c 'git for-each-ref --format="%(objecttype)" refs/microcodex | sort | uniq -c | sed "s/^ *//" && git status --short && ! ls .git | grep microcodex-index' <<'STDOUT' 3<<'STDERR'
4 tree
 M notes.txt
STDOUT
STDERR

case_cwd=$previous_case_cwd
