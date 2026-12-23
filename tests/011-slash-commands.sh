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
echo 'PR #7 checks passed' > "$TEST_WORKDIR/pull-request" || exit 1
previous_case_cwd=$case_cwd
case_cwd=$snapshot_repo

mock_number=$((tests_run + 2))
mock_dir=$TEST_WORKDIR/mock-$mock_number
expect_process "T11.6: /rewind restores files from the turn's snapshot, and /fork chat-only starts a new conversation" 0 \
    run_with_mock workspace-snapshots env CODEX_HOME="$snapshot_home" PATH="$TEST_BIN_DIR:$PATH" \
        TEST_PULL_REQUEST_FILE="$TEST_WORKDIR/pull-request" MICROCODEX_WORKSPACE_SNAPSHOTS=1 \
        "$RUBY" "$TEST_DIR/snapshots-ui.rb" microcodex "$mock_dir" <<'STDOUT' 3<<'STDERR'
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

# Drives background commands through the terminal UI. The mock server checks
# each message the model gets about them.
background_driver=$(cat <<'RUBY'
require "io/console"
require "pty"
require "timeout"

mock_dir = ARGV.first
ENV["TERM"] = "xterm-256color"
PTY.spawn("microcodex") do |reader, writer, pid|
  writer.winsize = [40, 160]
  output = "".b
  drain = Thread.new do
    loop { output << reader.readpartial(4096).b }
  rescue EOFError, Errno::EIO
    nil
  end
  wait = lambda do |what, &ready|
    Timeout.timeout(10) { sleep 0.02 until ready.call }
  rescue Timeout::Error
    abort "timed out waiting for #{what}"
  end
  shows = ->(text) { wait.call(text) { output.include?(text) } }
  request = ->(number) { wait.call("request #{number}") { File.exist?(File.join(mock_dir, "request-#{number}.txt")) } }
  type = lambda do |text|
    writer.write(text)
    sleep 0.1
  end

  shows.call("\e[?2004h")
  type.call("/ps\r")
  shows.call("No background command is running")
  type.call("Start them\r")
  shows.call("All started")
  # Only changed cells are redrawn, so a count that grew one by one is never
  # whole in the output. Ctrl-L draws every cell again.
  writer.write("\x0c")
  shows.call("3 running")
  # The end of a command must not start a turn under an open picker.
  type.call("/ps\r")
  shows.call("sleep 61")
  File.write("go", "")
  sleep 0.6
  abort "a turn started under an open picker" if File.exist?(File.join(mock_dir, "request-3.txt"))
  type.call("\x03")
  request.call(3)
  shows.call("It went")
  type.call("/ps stop 1\r")
  shows.call("No background command 1 is running")
  type.call("/ps stop #{File.read("plain.pid").to_i}\r")
  request.call(4)
  shows.call("was stopped by the user")
  # The command that is left ignores SIGTERM, so it stays in the picker. A
  # hangup, as from a closed terminal window, must still stop it.
  wait.call("the stubborn command") { File.size?("stubborn.pid") }
  type.call("/ps\r\r")
  type.call("/ps\r")
  shows.call("stopping")
  Process.kill("HUP", pid)
  _, status = Timeout.timeout(10) { Process.wait2(pid) }
  drain.join
  stubborn = File.read("stubborn.pid").to_i
  alive = begin
    Process.kill(0, stubborn)
  rescue Errno::ESRCH
    false
  end
  abort "a background command outlived MicroCodex" if alive
  exit(status.exitstatus || 1)
end
RUBY
)
background_home=$TEST_WORKDIR/background-home
write_test_credentials "$background_home" || exit 1
mkdir -p "$TEST_WORKDIR/background-project" || exit 1
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$TEST_WORKDIR/background-project
mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
expect_process "T11.10: a background command's end starts a turn, /ps stops one, and leaving stops the rest" 0 \
    run_with_mock background env CODEX_HOME="$background_home" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" -e "$background_driver" "$mock_dir" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
