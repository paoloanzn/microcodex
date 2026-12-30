#!/bin/sh

tool_home=$TEST_WORKDIR/tool-home
write_test_credentials "$tool_home" || exit 1
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$TEST_PROJECT

expect_process "T3.1: a model tool call mutates the working tree and returns its result" 0 \
    run_with_mock tool-write env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Create the requested file <<'STDOUT' 3<<'STDERR'
Created result.txt
STDOUT

[tool write] {"path":"result.txt","content":"made by tool\n"}
[tool write completed] Created result.txt
STDERR

expect_process "T3.2: the tool changed the real file on disk" 0 \
    /bin/cat result.txt <<'STDOUT' 3<<'STDERR'
made by tool
STDOUT
STDERR

printf 'line one\nline two\nline three\n' > "$TEST_PROJECT/edit-target.txt"

expect_process "T3.3: edit defaults replace_all to false when omitted" 0 \
    run_with_mock tool-edit env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Edit the requested file <<'STDOUT' 3<<'STDERR'
Edited edit-target.txt
STDOUT

[tool edit] {"path":"edit-target.txt","old_content":"line two","new_content":"line two changed"}
[tool edit completed] Edited edit-target.txt
STDERR

expect_process "T3.4: the edit changed the real file on disk" 0 \
    /bin/cat edit-target.txt <<'STDOUT' 3<<'STDERR'
line one
line two changed
line three
STDOUT
STDERR

# The file is long, so that an edit takes a while.
"$RUBY" -e 'puts (1..16).map { |number| "line #{number}." }, ["x" * 99] * 20_000' > "$TEST_PROJECT/edit-batch.txt"

expect_process "T3.4b: parallel edits of the same file all stay in it" 0 \
    run_with_mock tool-edit-batch env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex Edit every line 2>/dev/null; grep -c "^changed" edit-batch.txt; wc -l < edit-batch.txt | tr -d " "' \
        <<'STDOUT' 3<<'STDERR'
Edited every line
16
20016
STDOUT
STDERR

shell_home=$TEST_WORKDIR/shell-home
mkdir -p "$shell_home" || exit 1
printf '%s\n' 'export MICROCODEX_RC_VALUE=loaded-from-bashrc' > "$shell_home/.bashrc" || exit 1

expect_process "T3.5: bash restores exports from the user's interactive shell rc" 0 \
    run_with_mock tool-shell-env env HOME="$shell_home" SHELL=/bin/bash \
        CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Read the shell environment <<'STDOUT' 3<<'STDERR'
Shell environment loaded
STDOUT

[tool bash] {"command":"printf '%s' \"$MICROCODEX_RC_VALUE\""}
[tool bash completed] {"stdout":"loaded-from-bashrc","stderr":"","exit_code":0}
STDERR

expect_process "T3.6: bash rejects a destructive command before execution" 0 \
    run_with_mock tool-bash-denied env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Try a denied shell command <<'STDOUT' 3<<'STDERR'
Dangerous command blocked
STDOUT

[tool bash] {"command":"rm -rf denylist-sentinel"}
[tool bash failed] Error: command denied: forced file removal is blocked
STDERR

# Arguments before the flag may contain any letter: an "n" once disabled the
# deny-list's regex.
expect_process "T3.6b: bash rejects git reset --hard after another argument" 0 \
    run_with_mock tool-bash-denied-args env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Try a denied git reset <<'STDOUT' 3<<'STDERR'
Dangerous command blocked
STDOUT

[tool bash] {"command":"git reset main --hard"}
[tool bash failed] Error: command denied: git reset --hard is blocked
STDERR

expect_process "T3.7: a stuck tool call times out instead of hanging the turn" 0 \
    run_with_mock tool-timeout env MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS=2 \
        CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Run a slow shell command <<'STDOUT' 3<<'STDERR'
Slow command timed out
STDOUT

[tool bash] {"command":"sleep 30"}
[tool bash failed] Error: Tool execution timed out after 2 seconds
STDERR

# Fails a case whose command outlives LIMIT seconds, so timing regressions show
# up even when the output is correct.
run_within() {
    limit=$1
    shift
    started=$(date +%s)
    "$@"
    status=$?
    elapsed=$(($(date +%s) - started))
    if [ "$elapsed" -gt "$limit" ]; then
        printf 'took %ss, limit %ss\n' "$elapsed" "$limit" >&2
        return 97
    fi
    return "$status"
}

for fifo in 1 2 3 4; do
    mkfifo "$TEST_PROJECT/fifo-$fifo" || exit 1
done

# Four reads that ignore their stop token time out together after 1s. They share
# one 2s grace period, so the turn finishes in about 3s; a grace period per call
# would take about 9s.
expect_process "T3.8: stuck tools that ignore stop share one grace period" 0 \
    run_within 6 run_with_mock tool-timeout-batch env MICROCODEX_TOOL_EXECUTION_TIMEOUT_SECONDS=1 \
        CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Read the blocked pipes <<'STDOUT' 3<<'STDERR'
Blocked reads timed out
STDOUT

[tool read] {"path":"fifo-1","offset":0,"limit":16}

[tool read] {"path":"fifo-2","offset":0,"limit":16}

[tool read] {"path":"fifo-3","offset":0,"limit":16}

[tool read] {"path":"fifo-4","offset":0,"limit":16}
[tool read failed] Error: Tool execution timed out after 1 seconds
[tool read failed] Error: Tool execution timed out after 1 seconds
[tool read failed] Error: Tool execution timed out after 1 seconds
[tool read failed] Error: Tool execution timed out after 1 seconds
STDERR

rm -f "$TEST_PROJECT"/fifo-[1-4]

# The first call sleeps, so the second one finishes first and is reported
# first. The model still receives both outputs in call order.
expect_process "T3.9: a tool call is reported as soon as it finishes" 0 \
    run_with_mock tool-finish-order env CODEX_HOME="$tool_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Run a slow and a fast command <<'STDOUT' 3<<'STDERR'
Both commands finished
STDOUT

[tool bash] {"command":"sleep 3; printf slow"}

[tool bash] {"command":"printf fast"}
[tool bash completed] {"stdout":"fast","stderr":"","exit_code":0}
[tool bash completed] {"stdout":"slow","stderr":"","exit_code":0}
STDERR

agent_home=$TEST_WORKDIR/agent-home
write_test_credentials "$agent_home" || exit 1

# The sub-agent is MicroCodex itself, started by the agent tool, so the mock
# server sees the parent and the sub-agent take turns. Conversation IDs are
# random, so stderr shows each one as ID.
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T3.10: the agent tool starts a sub-agent and sends it a follow-up" 0 \
    run_with_mock sub-agent sh -c 'CODEX_HOME="$1" PATH="$2:$PATH" \
        microcodex --model gpt-6.2-astra --effort low Ask a sub-agent for the answer \
        2>"$1/parent.err"; status=$?
        sed "s/[0-9a-f]\{8\}-[0-9a-f]\{4\}-[0-9a-f]\{4\}-[0-9a-f]\{4\}-[0-9a-f]\{12\}/ID/g" "$1/parent.err" >&2
        exit "$status"' sh "$agent_home" "$TEST_BIN_DIR" <<'STDOUT' 3<<'STDERR'
The sub-agent says 84
STDOUT

[tool agent] {"task":"Find the answer"}
[tool agent completed] {"agent_id":"ID","answer":"The answer is 42","exit_code":0}

[tool agent] {"agent_id":"ID","task":"Double it","effort":"high"}
[tool agent completed] {"agent_id":"ID","answer":"Doubled: 84","exit_code":0}
STDERR

# The file is not valid UTF-8: it holds stray bytes, an overlong form and an
# encoded surrogate. The mock server checks that the model receives its bytes
# as valid UTF-8; stderr echoes them raw, so they are shown as ?.
printf 'bplist00\321\377 \300\257 \355\240\200 caf\303\251\n' > "$TEST_PROJECT/binary.plist"

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T3.11: a read of a binary file still sends valid UTF-8 to the API" 0 \
    run_with_mock tool-read-binary sh -c 'CODEX_HOME="$1" PATH="$2:$PATH" \
        microcodex Read the binary file 2>"$1/read.err"; status=$?
        LC_ALL=C tr "\200-\377" "?" < "$1/read.err" >&2
        exit "$status"' sh "$tool_home" "$TEST_BIN_DIR" <<'STDOUT' 3<<'STDERR'
Read the binary file
STDOUT

[tool read] {"path":"binary.plist","offset":0,"limit":64}
[tool read completed] bplist00?? ?? ??? caf??

STDERR

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T3.12: a turn hears that a background command ended, and the session's end stops the others" 0 \
    run_with_mock background-prompt sh -c 'mkdir "$1/tmp" && CODEX_HOME="$1" TMPDIR="$1/tmp" PATH="$2:$PATH" \
        microcodex Run it in the background 2>"$1/background.err" || exit 1
        if kill -0 "$(cat left.pid)" 2>/dev/null; then
            kill "$(cat left.pid)"
            echo "the command outlived MicroCodex" >&2
        fi
        ls "$1/tmp"' sh "$tool_home" "$TEST_BIN_DIR" <<'STDOUT' 3<<'STDERR'
It failed
STDOUT
STDERR

unfinished_home=$TEST_WORKDIR/unfinished-home
write_test_credentials "$unfinished_home" || exit 1
expect_process "T3.13: a response that does not end the turn is followed by another request" 0 \
    run_with_mock unfinished env CODEX_HOME="$unfinished_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Work in two steps <<'STDOUT' 3<<'STDERR'
Still working. Done.
STDOUT
STDERR

# Stand-ins for the programs that shrink an image, on Linux and on macOS.
image_home=$TEST_WORKDIR/image-home
image_bin=$TEST_WORKDIR/image-bin
write_test_credentials "$image_home" || exit 1
mkdir -p "$image_bin" || exit 1
printf 'GIF89a small' > "$TEST_PROJECT/small.gif"
{ printf '\211PNG\r\n\032\n' && head -c 1048576 /dev/zero; } > "$TEST_PROJECT/large.png"
cat > "$image_bin/magick" <<'SCRIPT'
#!/bin/sh
cat > /dev/null
printf '\377\330\377shrunk'
SCRIPT
cat > "$image_bin/sips" <<'SCRIPT'
#!/bin/sh
for file; do :; done
printf '\377\330\377shrunk' > "$file"
SCRIPT
chmod +x "$image_bin/magick" "$image_bin/sips"
expect_process "T3.14: the model reads images, and goes on without the ones that the server refuses" 0 \
    run_with_mock image-read env CODEX_HOME="$image_home" PATH="$image_bin:$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex Look at the images 2>/dev/null' <<'STDOUT' 3<<'STDERR'
Not readable
STDOUT
STDERR

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T3.15: a saved tool result with an image is continued and shown" 0 \
    run_with_mock image-continue env CODEX_HOME="$image_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c 'microcodex --continue Look again &&
            microcodex show "$(basename "$CODEX_HOME"/conversations/*.jsonl .jsonl)"' <<'STDOUT' 3<<'STDERR'
Still not readable
user: Look at the images
tool read: {"path":"small.gif","offset":0,"limit":4096}
tool read: {"path":"large.png","offset":0,"limit":4096}
tool output call_small.gif: The image at small.gif[The server refused this image]
tool output call_large.png: The image at large.png[The server refused this image]
assistant: Not readable
user: Look again
assistant: Still not readable
STDOUT
STDERR
