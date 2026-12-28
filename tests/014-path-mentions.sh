#!/bin/sh
# shellcheck disable=SC2154 # run.sh sets tests_run before sourcing this file.

mentions_home=$TEST_WORKDIR/mentions-home
write_test_credentials "$mentions_home" || exit 1

# The folder "outside" is not below the working directory, "project".
mentions_dir=$TEST_WORKDIR/mentions
mkdir -p "$mentions_dir/project/src" "$mentions_dir/project/one/2/3/4/5" "$mentions_dir/project/.hidden" \
    "$mentions_dir/project/node_modules" "$mentions_dir/outside/deep" "$mentions_dir/user" || exit 1
touch "$mentions_dir/project/src/alpha.txt" "$mentions_dir/project/src/spaced name.txt" \
    "$mentions_dir/project/one/2/3/4/edge.txt" "$mentions_dir/project/one/2/3/4/5/beyond.txt" \
    "$mentions_dir/project/.hidden/secret.txt" "$mentions_dir/project/node_modules/package.txt" \
    "$mentions_dir/outside/deep/far.txt" "$mentions_dir/user/home.txt" || exit 1
ln -s .. "$mentions_dir/project/src/loop" || exit 1

# Skills for `$` mentions. "home-page" has the letters of $HOME.
for skill in deploy deploy-docs home-page; do
    mkdir -p "$mentions_home/skills/$skill" || exit 1
    printf -- '---\nname: %s\ndescription: Test %s.\n---\n' "$skill" "$skill" > "$mentions_home/skills/$skill/SKILL.md"
done

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 2))
case_cwd=$mentions_dir/project expect_process "T14.1: @ mentions search 4 folder levels, slide to any typed folder, reuse what was read, and close with Esc; \$ mentions list skills" 0 \
    run_with_mock path-mentions env CODEX_HOME="$mentions_home" HOME="$mentions_dir/user" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/path-mentions-ui.rb" microcodex "$mock_dir" "$mentions_dir/outside" \
    <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
