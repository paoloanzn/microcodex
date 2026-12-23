#!/bin/sh

set -u

script_dir=$(CDPATH='' cd "$(dirname "$0")" && pwd) || exit 1
ROOT_DIR=$(CDPATH='' cd "$script_dir/.." && pwd) || exit 1
TEST_DIR=$script_dir
# MICROCODEX_TEST_STATIC=1 (`make test-static`) tests the static release build.
if [ "${MICROCODEX_TEST_PAGED:-0}" = 1 ]; then
    # The caller mounts the image before testing. Never rebuild a live mount.
    APP=$ROOT_DIR/build/paged/root/microcodex
    [ -x "$APP" ] && [ "$(stat -f -c %T "$APP")" = squashfs ] || exit 1
    export MICROCODEX_TEST_STATIC=1
    build_goal=
elif [ "${MICROCODEX_TEST_PACKED:-0}" = 1 ]; then
    APP=$ROOT_DIR/build/packed/microcodex
    build_goal=packed
    # Keep the allocation failure test for the packed Linux static runtime.
    if [ "$(uname -s)" = Linux ]; then export MICROCODEX_TEST_STATIC=1; fi
elif [ "${MICROCODEX_TEST_STATIC:-0}" = 1 ]; then
    APP=$ROOT_DIR/build/static/microcodex
    build_goal=static
else
    APP=$ROOT_DIR/build/microcodex
    build_goal=all
fi
MOCK_SERVER=$ROOT_DIR/tests/mock-server.rb
RUBY=${RUBY:-ruby}

if ! command -v "$RUBY" >/dev/null 2>&1; then
    printf 'Ruby is required to run the test fixture: %s\n' "$RUBY" >&2
    exit 1
fi

# With more than one test file, each file runs in its own child of this script,
# in parallel with the others: cases in a file build on each other, but files
# do not. MICROCODEX_TEST_CHILD_DIR is set only for those children. It names
# the child's work directory, and the child skips the build its parent did.
child_dir=${MICROCODEX_TEST_CHILD_DIR:-}
started_at=$(date +%s)

if [ -z "$child_dir" ] && [ -n "$build_goal" ]; then
    printf '%s\n' "building microcodex"
    (cd "$ROOT_DIR" && make "$build_goal") || exit 1
fi

TEST_WORKDIR=${MICROCODEX_TEST_WORKDIR:-}
own_workdir=0
if [ -n "$child_dir" ]; then
    TEST_WORKDIR=$child_dir
elif [ -z "$TEST_WORKDIR" ]; then
    tmpbase=${TMPDIR:-/tmp}
    TEST_WORKDIR=$(mktemp -d "$tmpbase/microcodex-tests.XXXXXX") || exit 1
    own_workdir=1
else
    mkdir -p "$TEST_WORKDIR" || exit 1
    TEST_WORKDIR=$(mktemp -d "$TEST_WORKDIR/run.XXXXXX") || exit 1
fi

TEST_BIN_DIR=$TEST_WORKDIR/bin
TEST_HOME=$TEST_WORKDIR/codex-home
TEST_PROJECT=$TEST_WORKDIR/project
mkdir -p "$TEST_BIN_DIR" "$TEST_HOME" "$TEST_PROJECT" || exit 1
ln -s "$APP" "$TEST_BIN_DIR/microcodex" || exit 1

# Cases run inside this repository, so a workspace snapshot or a /rewind that
# restores files would write to it. Cases that test snapshots turn them back
# on in a scratch git repository.
MICROCODEX_WORKSPACE_SNAPSHOTS=0
export MICROCODEX_WORKSPACE_SNAPSHOTS

tests_run=0
tests_failed=0
case_cwd=$ROOT_DIR
active_mock_pid=

cleanup() {
    status=$?
    if [ -n "$active_mock_pid" ]; then
        kill "$active_mock_pid" 2>/dev/null || true
        wait "$active_mock_pid" 2>/dev/null || true
    fi
    # A child reports to its parent, which owns the work directory.
    if [ -n "$child_dir" ]; then
        printf '%s %s %s %s\n' "$tests_run" "$tests_failed" "$status" "$(($(date +%s) - started_at))" \
            > "$child_dir/result"
        exit "$status"
    fi
    if [ "${MICROCODEX_TEST_KEEP:-0}" = "1" ] || [ "$own_workdir" -ne 1 ]; then
        printf 'kept test workdir: %s\n' "$TEST_WORKDIR"
    else
        rm -rf "$TEST_WORKDIR"
    fi
    exit "$status"
}
trap cleanup 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

print_indented_file() {
    file=$1
    while IFS= read -r line || [ -n "$line" ]; do
        printf '  %s\n' "$line"
    done < "$file"
}

report_difference() {
    label=$1
    expected=$2
    actual=$3
    printf '%s differs:\n' "$label"
    if command -v diff >/dev/null 2>&1; then
        diff -u "$expected" "$actual" || true
    else
        printf 'expected:\n'
        print_indented_file "$expected"
        printf 'actual:\n'
        print_indented_file "$actual"
    fi
}

# Expected stdout is read from stdin and expected stderr from fd 3. Keeping the
# streams separate catches accidental diagnostics on stdout and missing output
# that a merged transcript would hide.
expect_process() {
    desc=$1
    expected_status=$2
    shift 2
    tests_run=$((tests_run + 1))
    case_id=$(printf '%03d' "$tests_run")
    expected_stdout=$TEST_WORKDIR/expected-stdout.$case_id
    expected_stderr=$TEST_WORKDIR/expected-stderr.$case_id
    actual_stdout=$TEST_WORKDIR/actual-stdout.$case_id
    actual_stderr=$TEST_WORKDIR/actual-stderr.$case_id

    cat > "$expected_stdout"
    cat <&3 > "$expected_stderr"

    printf '# %s\n' "$desc"
    (cd "$case_cwd" && "$@") > "$actual_stdout" 2> "$actual_stderr"
    actual_status=$?

    failed=0
    if [ "$actual_status" -ne "$expected_status" ]; then
        printf 'exit status differs: expected %s, actual %s\n' "$expected_status" "$actual_status"
        failed=1
    fi
    if ! cmp -s "$expected_stdout" "$actual_stdout"; then
        report_difference stdout "$expected_stdout" "$actual_stdout"
        failed=1
    fi
    if ! cmp -s "$expected_stderr" "$actual_stderr"; then
        report_difference stderr "$expected_stderr" "$actual_stderr"
        failed=1
    fi

    if [ "$failed" -eq 0 ]; then
        printf 'ok %s - %s\n' "$case_id" "$desc"
    else
        tests_failed=$((tests_failed + 1))
        printf 'not ok %s - %s\n' "$case_id" "$desc"
    fi
}

write_test_credentials() {
    credentials_home=$1
    mkdir -p "$credentials_home" || return 1
    cat > "$credentials_home/auth.json" <<'EOF'
{
  "auth_mode": "chatgpt",
  "tokens": {
    "id_token": "test-id-token",
    "access_token": "test-access-token",
    "refresh_token": "test-refresh-token",
    "account_id": "test-account"
  }
}
EOF
    chmod 600 "$credentials_home/auth.json"
}

# Run the real CLI while a scenario-specific loopback server validates every
# request. Server failures override the CLI status and include the server log.
run_with_mock() {
    scenario=$1
    shift
    mock_number=$((tests_run + 1))
    mock_dir=$TEST_WORKDIR/mock-$mock_number
    port_file=$mock_dir/port
    mkdir -p "$mock_dir" || return 1
    "$RUBY" "$MOCK_SERVER" "$scenario" "$port_file" "$mock_dir" \
        > "$mock_dir/server.stdout" 2> "$mock_dir/server.stderr" &
    active_mock_pid=$!

    attempt=0
    while [ ! -s "$port_file" ]; do
        if ! kill -0 "$active_mock_pid" 2>/dev/null; then
            wait "$active_mock_pid" || true
            active_mock_pid=
            print_indented_file "$mock_dir/server.stderr" >&2
            return 98
        fi
        attempt=$((attempt + 1))
        if [ "$attempt" -ge 200 ]; then
            kill "$active_mock_pid" 2>/dev/null || true
            wait "$active_mock_pid" 2>/dev/null || true
            active_mock_pid=
            printf '%s\n' "mock server did not publish its port" >&2
            return 98
        fi
        sleep 0.01
    done

    endpoint=http://$(sed -n '2p' "$port_file"):$(sed -n '1p' "$port_file")/responses
    MICROCODEX_API_ENDPOINT=$endpoint MICROCODEX_OAUTH_ISSUER=${endpoint%/responses} "$@"
    app_status=$?
    wait "$active_mock_pid"
    server_status=$?
    active_mock_pid=
    if [ "$server_status" -ne 0 ]; then
        print_indented_file "$mock_dir/server.stderr" >&2
        return 98
    fi
    return "$app_status"
}

if [ "$#" -eq 0 ]; then
    set -- "$TEST_DIR"/[0-9][0-9][0-9]-*.sh
fi

for test_file in "$@"; do
    if [ ! -f "$test_file" ]; then
        printf 'missing test file: %s\n' "$test_file" >&2
        exit 1
    fi
done

if [ -n "$child_dir" ] || [ "$#" -eq 1 ]; then
    for test_file in "$@"; do
        # shellcheck source=/dev/null # Each test file is checked on its own.
        . "$test_file"
    done
    if [ -z "$child_dir" ]; then
        printf '%s tests, %s failures\n' "$tests_run" "$tests_failed"
    fi
    [ "$tests_failed" -eq 0 ]
    exit
fi

# By default as many files run at once as there are processors. More load
# slows the UI cases on small CI machines past their mock server's deadline.
# MICROCODEX_TEST_JOBS=N sets how many.
jobs=${MICROCODEX_TEST_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}

# Each run records how long every file took. The next run starts the slowest
# files first, and files with no record before them, so the run ends about
# when its slowest file does.
durations=$ROOT_DIR/build/test-durations
file_number=0
for test_file in "$@"; do
    file_number=$((file_number + 1))
    file_dir=$TEST_WORKDIR/file-$file_number
    mkdir -p "$file_dir" || exit 1
    printf '%s\n' "$test_file" > "$file_dir/test-file"
    printf '%s %s\n' "$file_number" "$(basename "$test_file")"
done > "$TEST_WORKDIR/files"
[ -f "$durations" ] || : > "$durations"
# xargs only passes numbers, so paths with blanks reach the children intact.
MICROCODEX_TEST_PARENT_DIR=$TEST_WORKDIR
export MICROCODEX_TEST_PARENT_DIR
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
awk 'FILENAME == ARGV[1] { seconds[$1] = $2; next }
     { print ($2 in seconds ? seconds[$2] : 1000000), $1 }' "$durations" "$TEST_WORKDIR/files" |
    sort -k1,1nr -k2,2n | cut -d' ' -f2 |
    xargs -n 1 -P "$jobs" sh -c '
    file_dir=$MICROCODEX_TEST_PARENT_DIR/file-$1
    MICROCODEX_TEST_CHILD_DIR=$file_dir exec sh "$0" "$(cat "$file_dir/test-file")" \
        > "$file_dir/output" 2>&1
' "$script_dir/run.sh"

# Prints each file's output in order, with case numbers counted across files
# as if the files had run one after another.
file_number=0
for test_file in "$@"; do
    file_number=$((file_number + 1))
    file_dir=$TEST_WORKDIR/file-$file_number
    awk -v offset="$tests_run" '
        /^(not )?ok [0-9]+ - / {
            prefix = /^not / ? "not ok " : "ok "
            rest = substr($0, length(prefix) + 1)
            number = rest + 0
            printf "%s%03d%s\n", prefix, number + offset, substr(rest, index(rest, " "))
            next
        }
        { print }
    ' "$file_dir/output"
    if ! read -r file_run file_failed file_status file_seconds < "$file_dir/result" 2>/dev/null; then
        file_run=0
        file_failed=0
        file_status=missing
        file_seconds=
    fi
    if [ -n "$file_seconds" ]; then
        printf '%s %s\n' "$(basename "$test_file")" "$file_seconds" >> "$TEST_WORKDIR/durations"
    fi
    tests_run=$((tests_run + file_run))
    tests_failed=$((tests_failed + file_failed))
    # A file that stops early, for example on `|| exit 1`, fails the run.
    if [ "$file_status" != 0 ] && [ "$file_failed" -eq 0 ]; then
        printf '%s stopped with exit status %s\n' "$test_file" "$file_status"
        tests_failed=$((tests_failed + 1))
    fi
done

# Durations of files that did not run this time are kept.
if [ -f "$TEST_WORKDIR/durations" ]; then
    awk 'FILENAME == ARGV[1] { seconds[$1] = $2; next } !($1 in seconds) { print }
         END { for (file in seconds) print file, seconds[file] }' \
        "$TEST_WORKDIR/durations" "$durations" > "$durations.tmp" && mv "$durations.tmp" "$durations"
fi

printf '%s tests, %s failures\n' "$tests_run" "$tests_failed"
[ "$tests_failed" -eq 0 ]
