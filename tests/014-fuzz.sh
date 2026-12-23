#!/bin/sh

# Tests the session fuzzer (tests/fuzz.rb) itself, not random sessions. A
# fuzzer that misses bugs looks the same as a program without bugs, so each case
# wraps microcodex in a script with one planted bug that the fuzzer must report.

fuzz_dir=$TEST_WORKDIR/fuzz
mkdir -p "$fuzz_dir" || exit 1
cat > "$fuzz_dir/scenario.json" <<'JSON'
{"seed": null,
"actions": [
  {"type": "chat", "text": "Say hello"},
  {"type": "command", "text": "/compact", "patient": true, "choose": 0},
  {"type": "restart", "how": "quit", "continue": true},
  {"type": "chat", "text": "Say it again"}
],
"replies": [
  {"type": "tools", "calls": [["bash", "{\"command\":\"printf ok\"}"]], "tokens": 10, "chunked": true, "piece": 7},
  {"type": "text", "text": "Hello", "tokens": 10, "piece": 1}
]}
JSON

# plant NAME: writes a microcodex stand-in. It runs the script on standard input
# after the real program has ended, but leaves `show` alone.
plant() {
    planted=$fuzz_dir/$1
    # shellcheck disable=SC2016 # The stand-in expands these, not this script.
    {
        printf '#!/bin/sh\n"%s" "$@"\nstatus=$?\n[ "$1" = show ] && exit "$status"\n' "$APP"
        cat
        printf 'exit "$status"\n'
    } > "$planted"
    chmod +x "$planted"
}

# Prints the kinds of problems that the fuzzer reports, without the details.
replay_kinds() {
    "$RUBY" "$TEST_DIR/fuzz.rb" --app "$1" --limit "$2" --replay "$fuzz_dir/scenario.json" > "$fuzz_dir/output"
    fuzz_status=$?
    cut -d: -f1,2 "$fuzz_dir/output" | sort -u
    return "$fuzz_status"
}

expect_process "T14.1: a session without a bug passes" 0 replay_kinds "$APP" 20 <<'STDOUT' 3<<'STDERR'
failed in 0 of 1 runs
STDOUT
STDERR

plant crash <<'BUG'
kill -SEGV $$
BUG
expect_process "T14.2: a crash is reported" 1 replay_kinds "$fuzz_dir/crash" 20 <<'STDOUT' 3<<'STDERR'
exit: SIGSEGV
failed in 1 of 1 runs
STDOUT
STDERR

plant hang <<'BUG'
sleep 60
BUG
expect_process "T14.3: a program that does not end is reported" 1 replay_kinds "$fuzz_dir/hang" 6 <<'STDOUT' 3<<'STDERR'
failed in 1 of 1 runs
hang: did not start, react or exit in time
STDOUT
STDERR

plant terminal <<'BUG'
printf '\033[?1049h'
BUG
expect_process "T14.4: a terminal that is not restored is reported" 1 \
    replay_kinds "$fuzz_dir/terminal" 20 <<'STDOUT' 3<<'STDERR'
failed in 1 of 1 runs
terminal: terminal mode left on
STDOUT
STDERR

plant history <<'BUG'
for file in "$CODEX_HOME"/conversations/*.jsonl; do
    sed 's/Hello/Goodbye/' "$file" > "$file.new" && cat "$file.new" > "$file" && rm "$file.new"
done
BUG
expect_process "T14.5: a changed conversation file is reported" 1 \
    replay_kinds "$fuzz_dir/history" 20 <<'STDOUT' 3<<'STDERR'
append-only: a saved record was changed or removed
failed in 1 of 1 runs
STDOUT
STDERR

# Drops the first line after the metadata, so the turn numbers have a gap.
plant damage <<'BUG'
for file in "$CODEX_HOME"/conversations/*.jsonl; do
    sed '2d' "$file" > "$file.new" && cat "$file.new" > "$file" && rm "$file.new"
done
BUG
expect_process "T14.6: a damaged conversation file is reported" 1 \
    replay_kinds "$fuzz_dir/damage" 20 <<'STDOUT' 3<<'STDERR'
append-only: a saved record was changed or removed
conversation: show fails
conversation: turn out of order
failed in 1 of 1 runs
STDOUT
STDERR

# These two checks need Linux: see record_exit and Sandbox#processes.
if [ -d /proc/self ]; then
    plant settings <<'BUG'
stty -echo
BUG
    expect_process "T14.7: terminal settings that are not restored are reported" 1 \
        replay_kinds "$fuzz_dir/settings" 20 <<'STDOUT' 3<<'STDERR'
failed in 1 of 1 runs
terminal: terminal settings not restored
STDOUT
STDERR

    plant leftovers <<'BUG'
trap '' HUP
sleep 60 > /dev/null 2>&1 &
BUG
    expect_process "T14.8: a process that is left running is reported" 1 \
        replay_kinds "$fuzz_dir/leftovers" 20 <<'STDOUT' 3<<'STDERR'
failed in 1 of 1 runs
leftovers: process left running
STDOUT
STDERR
fi

print_twice() {
    "$RUBY" "$TEST_DIR/fuzz.rb" --seed 7 --print > "$fuzz_dir/first" &&
        "$RUBY" "$TEST_DIR/fuzz.rb" --seed 7 --print > "$fuzz_dir/second" &&
        cmp "$fuzz_dir/first" "$fuzz_dir/second"
}
expect_process "T14.9: a seed always gives the same session" 0 print_twice <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
