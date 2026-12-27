# CI and releases

This page describes what CI checks, how a release is published, and how the
installer and launcher use the release assets. The workflows are in
`.github/workflows/`. The local versions of the checks are listed in
[CONTRIBUTING.md](../../CONTRIBUTING.md#making-changes).

## CI

`ci.yml` runs on pushes to main and on every pull request, and can be started by hand. The
release and nightly workflows also call it for the commit being released. A
new push cancels the older run for the same branch or pull request, except when
the release workflow started the run.

CI runs these checks:

| Job | Runner | Checks |
|---|---|---|
| Format | Ubuntu 24.04 | `make format-check` with clang-format 18. |
| Lint (clang-tidy, -Werror) | Ubuntu 24.04 | `make lint` with clang-tidy 19. Every finding is an error. |
| Lint scripts | Ubuntu 24.04 | `shellcheck` on `install.sh`, `launcher.sh`, `macos/build-app.sh` and `tests/*.sh`. `ruby -wc` on every Ruby test file, failing on any warning. |
| Verify x86_64-unknown-linux-gnu | Debian 12 container on x86_64 | Installer syntax, build with `WERROR=1`, also of the [library](../concepts/architecture.md#libmicrocodex-in-other-applications), and `make test`, then the static release executable: `make static WERROR=1`, `make test-static`, a check that it loads no shared library, and the release archive. |
| Verify aarch64-unknown-linux-gnu | Debian 12 container on arm64 | The same, on arm64. |
| Verify aarch64-apple-darwin | macOS 26, Apple Silicon | Installer syntax, build with `WERROR=1`, `make test`, Swift integration tests and the release archive. |
| Verify x86_64-apple-darwin | macOS 26, Intel | The same, on Intel. |
| Build MicroCodex.app | macOS 26, Apple Silicon | Universal SwiftUI build after both Mac jobs pass. Signed and notarized for releases. |
| Footprint (size and memory budgets) | Debian 12 container on x86_64 | `make footprint`: the executable's size and a session's peak memory against fixed budgets and, on a pull request, against the base branch. See [footprint budgets](#footprint-budgets). |

clang-format is pinned to version 18 because different versions format the
same code differently. clang-tidy needs version 19 or newer, because older
versions cannot parse libstdc++'s `<expected>`.

### Linux release executables

The Linux release binaries come from `make static`: one static executable on
musl and LLVM's libc++, built with the clang that ships with zig. CI pins the
zig version and the SHA-256 of its download at the top of `ci.yml`. A static
executable maps no shared library, which keeps a session's resident memory
around 1 MiB instead of the 5 MiB or more that glibc, libstdc++ and their
neighbours take, and it runs on any Linux distribution, whatever its C
library. The build job fails if `readelf` finds a program interpreter or a
needed shared library in it.

The release archives keep their `-unknown-linux-gnu` names, because installed
launchers download by those names.

The default `make` build, which CI also builds and tests, still links glibc
and libstdc++ dynamically. It is built in a Debian 12 container, which must
report glibc 2.36.

### Footprint budgets

Being small is MicroCodex's main promise, so CI checks it like a test. The
Footprint job runs `tests/footprint.sh` through `make footprint`, which
measures:

- the size of the stripped release executable: `build/static/microcodex` on
  Linux, `build/microcodex` on macOS, where releases ship the default build;
- the peak resident memory of a session, for each scenario listed in the
  script, against the mock server. Each scenario runs three times and the
  largest peak counts. `tests/peak-rss.c` measures it. On Linux it counts the
  memory pages of every process in the session at each system call, because
  the peak the kernel reports by itself can be off by 128 KiB, a fifth of what
  a small session uses. Linux also loads up to 128 KiB more or less of
  the same executable depending on how the file was written, so every run
  measures a copy that was written one page at a time.

The job fails when a number is over its budget. On a pull request it also
builds the base commit and fails when a number grew by more than the allowed
percentage. A scenario the base commit does not have yet shows `n/a`, and a
base commit from before `make static` is measured with its default build.

The budgets and the growth limit are three variables at the top of
`tests/footprint.sh`, the only place they are set:

| Variable | Value | Limits |
|---|---|---|
| `max_binary_bytes` | 1048576 (1 MiB) | The stripped executable. |
| `max_peak_rss_kib` | 16384 (16 MiB) | The peak memory of a session against the mock server. A real session also sets up TLS, which adds about 0.2 MiB. |
| `max_growth_percent` | 5 | The growth of each number over the base commit. Identical builds differ by about 1% in peak memory. |

Changing one is a product decision: change it in the pull request that needs
it, and explain why there. The numbers are measured on x86_64 Linux in the
Debian 12 container, the environment that builds the release binary.

The job writes its report to the run summary. On a pull request it also
uploads it as the `footprint-report` artifact, and the **Footprint report**
workflow (`footprint-comment.yml`) posts it as a comment, updating the same
comment on every run. That workflow is separate because the release workflow
calls `ci.yml` with read-only permissions and pull requests from forks get a
read-only token. It runs after CI completes, from the default branch, and
only comments when the pull request's head is still the commit CI measured.

Because the release workflow publishes assets only when every CI job passes,
a release cannot ship a binary over budget.

### Nightly fuzzing

`fuzz.yml` runs the [session fuzzer](fuzzing.md) on the default branch every
night for 25 minutes, and can be started by hand with a seed and a duration. It
is not part of CI, so it never blocks a pull request or a release. When a
session fails, the run fails and uploads the saved failures as the
`fuzz-failures` artifact.

### Build artifacts

Each verify job packages its binary and uploads it as the artifact
`release-<target>`, kept for 7 days:

| File | Contents |
|---|---|
| `microcodex-<target>.tar.gz` | An archive with a single entry, the binary `microcodex-<target>`. |
| `microcodex-<target>.tar.gz.sha256` | The archive's SHA-256. |
| `microcodex-<target>.sha256` | The binary's SHA-256. The launcher uses it to detect updates. |

### Signing the Mac app

Set these [Actions secrets](https://github.com/paoloanzn/microcodex/settings/secrets/actions)
in the MicroCodex repository before the first nightly or stable build:

- `DEVELOPER_ID_P12_BASE64`: a base64-encoded Developer ID Application certificate and private key.
- `DEVELOPER_ID_P12_PASSWORD`: the password for the exported certificate.
- `APPLE_TEAM_ID`, `APPLE_ID` and `APPLE_APP_SPECIFIC_PASSWORD`: the signing team and notarization credentials.

Run **CI** manually on the default branch with **Check Developer ID and Apple
notarization credentials** enabled to test signing and read-only access to
Apple's notarization history. This does not submit or publish a build.

Ordinary CI builds use ad-hoc signing. Nightly and stable builds import the
certificate into a temporary keychain, sign the universal app with the hardened
runtime and a timestamp, and verify the team. CI submits a ZIP to Apple,
staples the ticket to the app, checks Gatekeeper and creates the final ZIP. It
installs that ZIP twice with the tested CLI before publishing. Failed signing,
notarization or verification blocks publication.

## Cutting a release

Start **Release** (`release.yml`) on the default branch with a tag such as
`v0.2.0` or `v0.2.0-beta.1` and an optional title. The workflow checks the tag
is unused, selects the branch's current commit and calls CI on that commit.
Only after all checks pass does it create the release with the five build
artifacts, installer and launcher, marking it as latest. A failed CI run leaves
the previous release in place and the tag available to retry.

A release has these assets:

| Asset | Used by |
|---|---|
| `microcodex-<target>.tar.gz` and `.tar.gz.sha256`, for 4 targets | The installer, and manual downloads. |
| `microcodex-<target>.sha256`, for 4 targets | The installer, and the launcher's update check. |
| `MicroCodex.zip`, `MicroCodex.zip.sha256` | Signed and notarized app for Apple Silicon and Intel. |
| `install.sh`, `install.sh.sha256` | The install command in the README, and launcher updates. |
| `launcher.sh`, `launcher.sh.sha256` | The installer. |

## Nightly releases

The **Nightly** workflow (`nightly.yml`) publishes the newest commit of the
default branch as the pre-release `nightly`. It runs every night at 02:17 UTC
and does nothing when that commit is already the published nightly. Started by
hand from the default branch, it always builds. It runs three jobs in order:

1. **check** compares the default branch's newest commit with the target commit
   of the published nightly.
2. **ci** runs the full CI workflow on that commit.
3. **publish** runs only if every CI job passed. It uploads the same assets as
   a stable release to a draft named `nightly-next`, moves the `nightly` tag,
   deletes the old nightly and publishes the draft in its place.

So when a build, a test or an upload fails, the last good nightly stays up. If
the job stops between deleting the old nightly and publishing the new one,
there is no nightly until the next run: start the workflow by hand.

There is only one nightly at a time, so older ones cannot be installed. As a
pre-release it is never the "latest" release, which stable installs follow.
Stable release notes start at the previous stable release, not at the nightly.

## Installer and launcher

`install.sh` installs two files into `~/.local/bin`:

- `microcodex-bin`, the real binary;
- `microcodex`, a copy of `launcher.sh`, which checks for updates and then
  runs `microcodex-bin` with the same arguments.

The installer picks the target from `uname`, downloads the archive, its
checksums and the launcher, and verifies every SHA-256. It also checks that
the archive contains only the expected binary. It then moves both files into
place and, if the directory is not on `PATH`, appends an `export PATH` line to
the shell's profile (`~/.zprofile` or `~/.bash_profile` on macOS, `~/.zshrc` or
`~/.bashrc` on Linux, `~/.profile` otherwise).

On macOS 15 or later the installer also installs `~/Applications/MicroCodex.app`.
The Darwin binary checksum file has a second line with the SHA-256 of
`MicroCodex.zip`. Older releases lack that line and install just the CLI. The
installer verifies the checksum, Developer ID signature and Gatekeeper approval
before replacing the bundle. `microcodex --ui` opens the app with this CLI;
Finder uses the app's saved executable or searches the standard CLI locations.

Each time the launcher starts, it checks for an update when both stdin and
stderr are terminals. It downloads the latest `microcodex-<target>.sha256`
(10 seconds per attempt, with up to two retries) and compares it with the
SHA-256 of the installed binary and, on Mac, the installed app archive digest
recorded by the installer. If either differs, it asks whether to update.
On yes, it downloads the latest `install.sh`, verifies it against
`install.sh.sha256`, and runs it.

"Latest" is the latest stable release, except for a nightly install. When the
installer runs with the release `nightly`, it sets `RELEASE_CHANNEL="nightly"`
in the launcher it installs, and that launcher takes its updates from the
nightly release. Installing any other release puts the default back.

A check that fails before the question, for example without network access,
is silent. A failed update prints a warning. Either way the installed version
then starts. Without a terminal there is no check at all.

| Variable | Used by | Effect |
|---|---|---|
| `MICROCODEX_RELEASE` | installer | Release tag to install, such as `v0.1.0`, or `nightly`. Default `latest`. Same as `--release TAG`. |
| `MICROCODEX_INSTALL_DIR` | installer | Install directory. Default `~/.local/bin`. |
| `MICROCODEX_APP_DIR` | installer and `--ui` | Directory containing `MicroCodex.app`. Default `~/Applications`. Export it for custom locations so updates use the same path. |
| `MICROCODEX_NO_UPDATE_CHECK` | launcher | `1`, `true` or `yes` skips the update check. |
| `MICROCODEX_RELEASES_URL` | both | Base URL for release assets, instead of GitHub. Used by the tests. |
| `MICROCODEX_FORCE_UPDATE_CHECK` | launcher | `1` checks and prompts even without a terminal, reading the answer from stdin. Used by the tests. |
