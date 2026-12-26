#!/bin/sh

keybindings_home=$TEST_WORKDIR/keybindings-home
write_test_credentials "$keybindings_home" || exit 1

# Stand in for the recorders of Linux and macOS. The first recording fails.
cat > "$TEST_BIN_DIR/parec" <<'RECORDER' || exit 1
#!/bin/sh
echo started >> "${0%/*}/recordings"
[ "$(wc -l < "${0%/*}/recordings")" -gt 1 ] || exit 1
printf 'spoken audio'
exec sleep 60
RECORDER
cat > "$TEST_BIN_DIR/osascript" <<'RECORDER' || exit 1
#!/bin/sh
echo started >> "${0%/*}/recordings"
[ "$(wc -l < "${0%/*}/recordings")" -gt 1 ] || exit 1
for file; do :; done
read -r _
printf 'spoken audio' > "$file"
RECORDER
chmod +x "$TEST_BIN_DIR/parec" "$TEST_BIN_DIR/osascript" || exit 1

expect_process "T8.1: composer keybindings navigate lines and delete words, Up and Down recall messages, a mouse drag copies the transcript, Ctrl-G dictates, and split characters and resizes are handled" 0 \
    run_with_mock keybindings env CODEX_HOME="$keybindings_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/keybindings-ui.rb" microcodex <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
