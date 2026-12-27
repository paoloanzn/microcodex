#!/bin/sh

paste_home=$TEST_WORKDIR/paste-home
write_test_credentials "$paste_home" || exit 1

expect_process "T7.1: multiline pastes stay in the composer and large pastes render compactly" 0 \
    run_with_mock paste env CODEX_HOME="$paste_home" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/paste-ui.rb" microcodex <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

# Stand-ins for the programs that read an image from the clipboard, on Linux and
# on macOS.
image_bin=$TEST_WORKDIR/image-bin
image_project=$TEST_WORKDIR/image-project
mkdir -p "$image_bin" "$image_project/docs" || exit 1
printf 'GIF89a dropped' > "$image_project/a dropped.gif"
printf 'GIF89a found' > "$image_project/docs/found.gif"
printf 'text' > "$image_project/docs/with space.txt"
if [ "$(uname -s)" = Darwin ]; then
    cat > "$image_bin/osascript" <<'SCRIPT'
#!/bin/sh
file=$(printf '%s\n' "$@" | sed -n 's/.*POSIX file "\(.*\)" with.*/\1/p')
printf '\211PNG\r\n\032\nclipboard' > "$file"
SCRIPT
else
    cat > "$image_bin/xclip" <<'SCRIPT'
#!/bin/sh
printf '\211PNG\r\n\032\nclipboard'
SCRIPT
fi
chmod +x "$image_bin"/*
# shellcheck disable=SC2034 # run.sh runs each case from case_cwd.
case_cwd=$image_project
expect_process "T7.2: images are attached by dropping, finding and pasting them" 0 \
    run_with_mock image-paste env -u WAYLAND_DISPLAY CODEX_HOME="$paste_home" TMPDIR="$TEST_WORKDIR" \
        PATH="$image_bin:$TEST_BIN_DIR:$PATH" "$RUBY" "$TEST_DIR/paste-ui.rb" microcodex images <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
