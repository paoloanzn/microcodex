#!/bin/sh

launcher_root=$TEST_WORKDIR/launcher
launcher_releases=$TEST_WORKDIR/launcher-releases
launcher_command=$launcher_root/microcodex
launcher_binary=$launcher_root/microcodex-bin
mkdir -p "$launcher_root" "$launcher_releases" || exit 1
cp "$ROOT_DIR/launcher.sh" "$launcher_command" || exit 1
chmod 755 "$launcher_command" || exit 1

cat > "$launcher_binary" <<'EOF'
#!/bin/sh
printf 'installed binary: %s\n' "$*"
EOF
chmod 755 "$launcher_binary" || exit 1

launcher_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1"
    else
        shasum -a 256 "$1"
    fi
}

case "$(uname -s):$(uname -m)" in
    Darwin:arm64 | Darwin:aarch64)
        launcher_target=aarch64-apple-darwin
        launcher_platform='macOS Apple Silicon'
        ;;
    Darwin:x86_64 | Darwin:amd64)
        launcher_target=x86_64-apple-darwin
        launcher_platform='macOS Intel'
        ;;
    Linux:arm64 | Linux:aarch64)
        launcher_target=aarch64-unknown-linux-gnu
        launcher_platform='Linux arm64'
        ;;
    Linux:x86_64 | Linux:amd64)
        launcher_target=x86_64-unknown-linux-gnu
        launcher_platform='Linux x86_64'
        ;;
    *) printf 'unsupported launcher test platform\n' >&2; exit 1 ;;
esac
launcher_checksum=$launcher_releases/microcodex-$launcher_target.sha256

launcher_sha256 "$launcher_binary" > "$launcher_checksum" || exit 1
expect_process "T6.1: launcher starts an up-to-date installed binary" 0 \
    env MICROCODEX_FORCE_UPDATE_CHECK=1 \
    MICROCODEX_RELEASES_URL="file://$launcher_releases" \
    "$launcher_command" alpha <<'STDOUT' 3<<'STDERR'
installed binary: alpha
STDOUT
STDERR

printf '%064d  microcodex-%s\n' 0 "$launcher_target" > "$launcher_checksum"
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T6.2: launcher can skip an available update" 0 \
    sh -c 'printf "2\n" | env MICROCODEX_FORCE_UPDATE_CHECK=1 MICROCODEX_RELEASES_URL="file://$2" "$1" beta' \
    launcher-test "$launcher_command" "$launcher_releases" <<'STDOUT' 3<<'STDERR'
installed binary: beta
STDOUT

✨ Update available for MicroCodex.

  1) Update now
  2) Skip

Choice [1]:
STDERR

installer_releases=$TEST_WORKDIR/installer-releases
installer_stage=$TEST_WORKDIR/installer-stage
installer_bin=$TEST_WORKDIR/installed/bin
mkdir -p "$installer_releases" "$installer_stage" "$installer_bin" || exit 1
installer_binary=microcodex-$launcher_target
installer_archive=$installer_binary.tar.gz

cat > "$installer_stage/$installer_binary" <<'EOF'
#!/bin/sh
printf 'released binary: %s\n' "$*"
EOF
chmod 755 "$installer_stage/$installer_binary" || exit 1
launcher_sha256 "$installer_stage/$installer_binary" > "$installer_releases/$installer_binary.sha256" || exit 1
tar -C "$installer_stage" -czf "$installer_releases/$installer_archive" "$installer_binary" || exit 1
launcher_sha256 "$installer_releases/$installer_archive" > "$installer_releases/$installer_archive.sha256" || exit 1
cp "$ROOT_DIR/launcher.sh" "$installer_releases/launcher.sh" || exit 1
launcher_sha256 "$installer_releases/launcher.sh" > "$installer_releases/launcher.sh.sha256" || exit 1

expect_process "T6.3: installer creates the launcher and native binary layout" 0 \
    env HOME="$TEST_WORKDIR/installed-home" \
    PATH="$installer_bin:$PATH" \
    MICROCODEX_INSTALL_DIR="$installer_bin" \
    MICROCODEX_RELEASES_URL="file://$installer_releases" \
    "$ROOT_DIR/install.sh" <<STDOUT 3<<'STDERR'
==> Installing MicroCodex
==> Detected platform: $launcher_platform
==> Resolved release: latest
==> Downloading $installer_archive
==> Installing launcher to $installer_bin/microcodex
==> $installer_bin is already on PATH
MicroCodex installed successfully. Run: microcodex login
STDOUT
STDERR

expect_process "T6.4: installed launcher executes the separate native binary" 0 \
    env PATH="$installer_bin:$PATH" MICROCODEX_NO_UPDATE_CHECK=1 \
    sh -c 'cd / && microcodex delta' <<'STDOUT' 3<<'STDERR'
released binary: delta
STDOUT
STDERR

cat > "$launcher_releases/install.sh" <<'EOF'
#!/bin/sh
cat > "$MICROCODEX_INSTALL_DIR/microcodex-bin" <<'BINARY'
#!/bin/sh
printf 'updated binary: %s\n' "$*"
BINARY
chmod 755 "$MICROCODEX_INSTALL_DIR/microcodex-bin"
EOF
launcher_sha256 "$launcher_releases/install.sh" > "$launcher_releases/install.sh.sha256" || exit 1

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T6.5: launcher installs an accepted update before starting" 0 \
    sh -c 'printf "\n" | env MICROCODEX_FORCE_UPDATE_CHECK=1 MICROCODEX_RELEASES_URL="file://$2" "$1" gamma' \
    launcher-test "$launcher_command" "$launcher_releases" <<'STDOUT' 3<<'STDERR'
updated binary: gamma
STDOUT

✨ Update available for MicroCodex.

  1) Update now
  2) Skip

Choice [1]:
STDERR

nightly_bin=$TEST_WORKDIR/nightly/bin
mkdir -p "$nightly_bin" || exit 1
expect_process "T6.6: installer installs a nightly" 0 \
    env HOME="$TEST_WORKDIR/installed-home" \
    PATH="$nightly_bin:$PATH" \
    MICROCODEX_INSTALL_DIR="$nightly_bin" \
    MICROCODEX_RELEASES_URL="file://$installer_releases" \
    "$ROOT_DIR/install.sh" --release nightly <<STDOUT 3<<'STDERR'
==> Installing MicroCodex
==> Detected platform: $launcher_platform
==> Resolved release: nightly
==> Downloading $installer_archive
==> Installing launcher to $nightly_bin/microcodex
==> $nightly_bin is already on PATH
MicroCodex installed successfully. Run: microcodex login
STDOUT
STDERR

# This curl reports the URL it was asked for and downloads nothing.
launcher_curl=$TEST_WORKDIR/launcher-curl
mkdir -p "$launcher_curl" || exit 1
cat > "$launcher_curl/curl" <<'EOF'
#!/bin/sh
for argument in "$@"; do
    case "$argument" in
        https://*) printf '%s\n' "$argument" >> "$LAUNCHER_CURL_LOG" ;;
    esac
done
exit 22
EOF
chmod 755 "$launcher_curl/curl" || exit 1

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T6.7: a nightly looks for updates in the nightly release, a stable install in the latest one" 0 \
    env PATH="$launcher_curl:$PATH" MICROCODEX_FORCE_UPDATE_CHECK=1 \
    LAUNCHER_CURL_LOG="$TEST_WORKDIR/launcher-curl.log" \
    sh -c '"$1" nightly && "$2" stable && cat "$LAUNCHER_CURL_LOG"' \
    launcher-test "$nightly_bin/microcodex" "$installer_bin/microcodex" <<STDOUT 3<<'STDERR'
released binary: nightly
released binary: stable
https://github.com/paoloanzn/microcodex/releases/download/nightly/$installer_binary.sha256
https://github.com/paoloanzn/microcodex/releases/latest/download/$installer_binary.sha256
STDOUT
STDERR

cat > "$launcher_releases/install.sh" <<'EOF'
#!/bin/sh
printf 'installing release: %s\n' "$MICROCODEX_RELEASE"
EOF
launcher_sha256 "$launcher_releases/install.sh" > "$launcher_releases/install.sh.sha256" || exit 1

# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T6.8: a nightly's update installs a nightly again" 0 \
    sh -c 'printf "\n" | env MICROCODEX_FORCE_UPDATE_CHECK=1 MICROCODEX_RELEASES_URL="file://$2" "$1" epsilon' \
    launcher-test "$nightly_bin/microcodex" "$launcher_releases" <<'STDOUT' 3<<'STDERR'
installing release: nightly
released binary: epsilon
STDOUT

✨ Update available for MicroCodex.

  1) Update now
  2) Skip

Choice [1]:
STDERR

# A second checksum changes without the CLI changing. A launcher installed
# alongside the app must still offer the new version.
sed 's/^APP_DIGEST=.*/APP_DIGEST="old"/' "$ROOT_DIR/launcher.sh" > "$launcher_command" || exit 1
launcher_sha256 "$launcher_binary" > "$launcher_checksum" || exit 1
printf '%064d  MicroCodex.zip\n' 0 >> "$launcher_checksum"
# shellcheck disable=SC2016 # The inner sh -c expands its own arguments.
expect_process "T6.9: launcher detects an app-only update" 0 \
    sh -c 'printf "2\n" | env MICROCODEX_FORCE_UPDATE_CHECK=1 MICROCODEX_RELEASES_URL="file://$2" "$1" delta' \
    launcher-test "$launcher_command" "$launcher_releases" <<'STDOUT' 3<<'STDERR'
updated binary: delta
STDOUT

✨ Update available for MicroCodex.

  1) Update now
  2) Skip

Choice [1]:
STDERR

if [ "$(uname -s)" = Darwin ] && [ "$(sw_vers -productVersion | cut -d. -f1)" -ge 15 ]; then
    printf '%064d  MicroCodex.zip\n' 0 >> "$installer_releases/$installer_binary.sha256"
    printf 'corrupt' > "$installer_releases/MicroCodex.zip"
    expect_process "T6.10: a corrupt app cancels installation before replacing the CLI" 1 \
        env MICROCODEX_INSTALL_DIR="$installer_bin" MICROCODEX_APP_DIR="$TEST_WORKDIR/Applications" \
        MICROCODEX_RELEASES_URL="file://$installer_releases" "$ROOT_DIR/install.sh" --release nightly <<STDOUT 3<<'STDERR'
==> Installing MicroCodex
==> Detected platform: $launcher_platform
==> Resolved release: nightly
==> Downloading $installer_archive
==> Downloading MicroCodex.zip
STDOUT
Downloaded MicroCodex app checksum did not match.
STDERR
    cmp "$installer_bin/microcodex" "$installer_releases/launcher.sh" || exit 1
fi
