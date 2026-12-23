# Tests

The suite is a black-box contract test for the built `microcodex` executable.
It uses an isolated credentials directory and a pure-Ruby loopback HTTP server,
so it never reads the user's Codex credentials or contacts a remote API. The
fixture uses only Ruby's standard library and has no package dependencies.

Run all tests:

```sh
make test
```

Run one numbered test file:

```sh
sh tests/run.sh tests/003-tool-loop.sh
```

With more than one file, the files run in parallel, each in its own work
directory, and their output is printed in file order once all have finished.
Cases within a file still run in order, since they build on each other. By
default as many files run at once as there are processors;
`MICROCODEX_TEST_JOBS=1` runs them one at a time. Each run records how long
every file took in `build/test-durations`, and the next run starts the slowest
files first, and new files before those.

Keep the disposable work directory after a run:

```sh
MICROCODEX_TEST_KEEP=1 sh tests/run.sh
```

`MICROCODEX_TEST_WORKDIR=/path` selects a reusable parent directory. Each run
creates and keeps a new `run.XXXXXX` child beneath it.

## What the harness tests

`tests/run.sh` builds the production executable and starts
`tests/mock-server.rb` for API scenarios. Every case runs the real CLI and
compares all three observable process results:

- exit status;
- stdout, byte for byte;
- stderr, byte for byte.

The mock server also validates the authenticated model-catalog and Responses
requests before replying. Its scenarios cover dynamic context limits, streamed
text, an HTTP error, and a complete two-request tool loop in which the model
asks the real `write` tool to change the test working directory. This verifies
the CLI, credential loading, request construction, SSE handling, tool
execution, transcript replay, and final output together.
`tests/009-transient-errors.sh` exercises retry behavior. The fixture closes a
socket before sending headers or partway through a declared response body,
and can return HTTP 503 on selected attempts. The tests check the retry
delays, compare the requests sent after a tool call, and verify that recovery
leaves one clean saved turn. A rate limit is waited out for as long as the
server asks.
Login scenarios make the mock server refuse the saved token and play the login
server too, through `MICROCODEX_OAUTH_ISSUER`. They check that the login is
renewed at startup and during a turn, that two processes renew it once between
them, and that nothing else in `auth.json` changes.
The tool cases also verify that bash sees exports loaded from the user's shell
startup file. PTY-driven interruption cases exercise the real termbox UI and
prove that both partial assistant output and interrupted function calls are
replayed when the user sends `continue`.
Conversation scenarios also cover durable JSONL turns, listing and walking
saved history, exact replay after resume, which conversation `--continue`
picks, a turn whose process is killed, compaction checkpoints, and the
invariant that compaction never removes the durable transcript.
Workspace snapshot scenarios drive `/rewind` and `/fork` through the real UI
in a scratch git repository: a rewind that restores a file the edit tool
changed, and a chat-only fork into a new conversation file. Every other case
runs inside this repository, so `tests/run.sh` sets
`MICROCODEX_WORKSPACE_SNAPSHOTS=0` and only these cases turn it back on.
Serve scenarios drive `microcodex serve` through stdin and compare its JSON
event lines: a tool turn with edit display data, rejected commands, an
interrupt sent on stdin followed by a turn that continues the conversation, and
steering messages read after a tool call or sent as the next turn. One case
sends the requests of the terminal UI's slash command case through `serve`:
the mock server's `slash-commands` scenario checks both, so the two front ends
cannot drift apart.
Background command scenarios cover all three modes: a one-shot turn that hears
that a command ended, `serve` and the terminal UI starting a turn for one that
ends while they are idle, `/ps` stopping one, and no command or output file
left after MicroCodex exits, also when its terminal hangs up.
Sub-agent scenarios run the real `agent` tool: the mock server answers the
parent and the MicroCodex process it starts in turn, through a first task and
a follow-up that resumes the sub-agent. Another case sends `SIGTERM` to a
headless parent while its sub-agent runs a command, and checks that the
command is gone when the parent exits.

The production servers are unchanged by default. The runner sets
`MICROCODEX_API_ENDPOINT` and `MICROCODEX_OAUTH_ISSUER` only for child
processes that use fake credentials. Do not point them at an untrusted server
while using real credentials: it receives the access or refresh token.

## Writing a case

Numbered test files are sourced by `tests/run.sh`. A case supplies expected
stdout on standard input and expected stderr on file descriptor 3:

```sh
expect_process "T4.1: example" 0 command arg <<'STDOUT' 3<<'STDERR'
normal output
STDOUT
diagnostic output
STDERR
```

Use `run_with_mock SCENARIO ...` when the command should talk to the local API
fixture. Add the scenario to `tests/mock-server.rb`, validate stable request
properties there, and avoid matching UUIDs or other per-run values.

## Footprint check

`make footprint` checks the size of the executable and the peak memory of a
session against the budgets at the top of `tests/footprint.sh`. It reuses the
mock server's scenarios, and `tests/peak-rss.c` measures the memory.
`make footprint FOOTPRINT_BASE=origin/main` also builds that commit in a
temporary worktree and fails on too much growth over it. CI runs the check on
every push and pull request; see
[footprint budgets](../docs/development/ci-and-releases.md#footprint-budgets).

## Demand-paged Linux image

`make paged` builds an experimental read-only SquashFS image of the static
Linux release. It uses a 4 KiB XZ block per executable page and an x86 branch
filter on x86-64. The kernel can serve a page fault without decoding the rest
of the file. The mounted executable is byte-identical to the release.

Use a 4 KiB page kernel with loop, SquashFS and XZ support, a disk-backed
filesystem supporting direct I/O, Zig 0.14.1, `squashfs-tools` and `fincore`
(in `util-linux-extra` on Ubuntu 24.04). Only mount an image you built and
trust. This test needs administrator privileges for loop setup, mounting and
residency checks. MicroCodex itself runs as the current user. The test removes
the mount on exit and leaves the host disk's read-ahead setting alone.

```sh
(
    set -eu
    image=build/paged/microcodex.squashfs
    root=build/paged/root
    if mountpoint -q "$root"; then
        echo "Unmount $root before rebuilding" >&2
        exit 1
    fi
    make paged build/peak-rss
    mkdir -p "$root"
    sync -d "$image"
    dd if="$image" iflag=nocache count=0 status=none
    device=$(sudo losetup --find --show --read-only --direct-io=on "$image")
    cleanup() {
        if mountpoint -q "$root"; then sudo umount "$root"; fi
        sudo losetup --detach "$device"
    }
    trap cleanup EXIT
    sudo losetup --list --output NAME,DIO,LOG-SEC,RO "$device"
    test "$(cat "/sys/block/${device##*/}/loop/dio")" -eq 1
    sudo blockdev --setra 0 "$device"
    sudo mount -t squashfs -o ro,nosuid,nodev "$device" "$root"
    sudo fincore "$root/microcodex"
    "$root/microcodex" --help >/dev/null
    sudo fincore "$root/microcodex"
    sh tests/footprint.sh --paged --base HEAD
    sudo fincore "$root/microcodex" "$image"
    cmp build/static/microcodex "$root/microcodex"
    MICROCODEX_TEST_PAGED=1 sh tests/run.sh
)
```

For normal use, keep the mount in place and run `build/paged/root/microcodex`.
Unmount before rebuilding or cleaning. On kernels built with
`CONFIG_SQUASHFS_CHOICE_DECOMP_BY_MOUNT`, the
[`threads=single` mount option](https://docs.kernel.org/filesystems/squashfs.html)
limits decoder memory. The ARM64 test kernel lacked this option.

A manual CI run checks that the executable starts cold and stays partially
resident through help and the two footprint scenarios. Check residency
before `cmp`, which deliberately reads every byte. Run `fincore` as the
inode owner or root because Linux can mask residency for other users.
These counts show pages still cached at the time of the check. They can miss
evictions and include speculative reads. The footprint check retains the
5% peak RSS limit and the logical size check. It reports image size separately.

### Native Linux results

[CI run 51313920145](https://github.com/paoloanzn/microcodex/actions/runs/51313920145)
passed all 126 application tests on both mounted images. After help and both
sessions, 97 of 188 executable pages were cached on x86-64 and 94 of 178
on ARM64. Each backing image had one cached page. Compared with the static
release, peak process RSS for the prompt changed by −27.2% and −27.8%
respectively. The tool scenario changed by +1.0% and 0.0%.

Median direct `--help` launch times in milliseconds include process creation.
The image was already mounted. The updater, network and tracing were excluded.

| Linux runner | Cache condition | Release | Standalone compact | Mounted image |
| --- | --- | ---: | ---: | ---: |
| x86-64 | After eviction request | 1.351 | 3.620 | 9.010 |
| x86-64 | Warm | 0.179 | 3.116 | 0.170 |
| ARM64 | After eviction request | 2.104 | 19.679 | 9.749 |
| ARM64 | Warm | 0.336 | 3.085 | 0.324 |

CI issued `POSIX_FADV_DONTNEED` on the executable before each of 11 launches
and then timed 31 warm launches. Eviction is advisory. Filesystem metadata
and disk caches can stay warm. These timings depend on runner storage.

### Whole-system memory measurements

These measurements compare the ordinary release with the mounted image
built from the same source at `ea70ddb`. Each memory figure is the largest
sampled increase over five fresh boots per workload and build. The loop
and SquashFS modules were already loaded. The measurement includes setting up
the loop device and mounting the image. Each run started with cold file caches.

| Linux guest | Workload | Cached executable pages after exit | Release (KiB) | Image (KiB) | Change |
| --- | --- | ---: | ---: | ---: | ---: |
| x86-64 | Help | 29 / 188 | 632 | 288 | −54.4% |
| x86-64 | Default prompt | 93 / 188 | 1,096 | 792 | −27.7% |
| x86-64 | Tool calls | 97 / 188 | 1,424 | 1,152 | −19.1% |
| ARM64 | Help | 34 / 178 | 672 | 416 | −38.1% |
| ARM64 | Default prompt | 93 / 178 | 1,064 | 852 | −19.9% |
| ARM64 | Tool calls | 94 / 178 | 1,464 | 1,268 | −13.4% |

The x86-64 image took 438,272 bytes, down from 768,400. The ARM64 image took
434,176 bytes, down from 727,008. The standalone compact builds took 437,971
and 450,313 bytes respectively. In the x86-64 default prompt test the
standalone build reached 1,552 KiB because it populated a complete temporary
file. Process RSS alone misses that cost.

The estimates come from single-CPU guests running User-Mode Linux 6.12.113
(x86-64, 256 MiB) and Linux 6.12.117 under QEMU (ARM64, 384 MiB). Each used an ext4
disk, 512-byte logical sectors, direct loop I/O and zero loop read-ahead.
A local fixture replayed the responses for `default-model` and
`tool-finish-order`. An instrumented copy of `tests/peak-rss.c` sampled
`/proc/vmstat` before and after setup and at traced system calls through
exit. The change in the sum of `pgalloc_*` minus `pgfree`, multiplied by the
page size, counts guest allocations across processes, file cache and kernel
without adding mapped pages twice. This can miss brief peaks and include
other guest activity. Use an isolated guest for this measurement. The CI
RSS comparison alone cannot establish a whole-system limit.

### When the 5% limit fails

- **Read-ahead explains most of the savings.** The release used the normal
  128 KiB disk read-ahead. With that setting in a separate SquashFS test,
  the x86-64 prompt populated all 188 pages. With read-ahead disabled
  even for the release disk in a separate guest, the plain prompt used only
  720 KiB on both architectures. Relative to that tuned baseline the image
  cost **10% more on x86-64 and 18.3% more on ARM64**. Leave shared disks
  alone. The mount instructions tune only the private loop device.
- **Loading modules costs memory.** Including first-time insertion of
  `loop` and `squashfs` raised the default prompt from 1,092 to 1,672 KiB
  on x86-64 and from 1,064 to 2,016 KiB on ARM64. Count this cost on
  machines that need the modules exclusively for MicroCodex.
- **CPU count and device sectors matter.** On a four-CPU ARM64 guest with a
  decoder per CPU and 512-byte logical sectors, the prompt went from 1,192
  to 1,220 KiB (+2.3%) and tool calls from 1,656 to 1,636 KiB (−1.2%).
  With eight CPUs and the same sectors the prompt went from 1,552 to
  1,688 KiB (+8.8%). Back on four CPUs, changing the loop sectors to 4 KiB
  raised the prompt from 1,244 to 1,476 KiB (+18.6%)
  and tool calls from 1,656 to 1,816 KiB (+9.7%). Linux 6.12 can
  [cache compressed blocks](https://github.com/torvalds/linux/blob/v6.12/fs/squashfs/super.c#L332-L343)
  when the device block equals the page size, even with direct loop I/O.
  An empty file cache for the backing image alone does not rule this out.

The choice of 4 KiB XZ blocks trades compression ratio for independent page
reads. On x86-64, SquashFS with gzip and Zstandard used 458,752 and 446,464
bytes respectively. [EROFS](https://www.usenix.org/conference/atc19/presentation/gao)
with LZ4HC used 561,152 bytes and populated 100 pages for the default prompt.
In the Btrfs compression trials, the same prompt populated all 188 pages.

## Standalone demand paging

### Apple Silicon on APFS

`make packed` uses `ditto --hfsCompression`. The regular signed Mach-O runs
directly. The [XNU page-in path](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/kern/decmpfs.c#L1280)
handles compressed file data. The filesystem controls block size and
read-ahead, so a fault can decompress more than one VM page.

In [CI run 51333307020](https://github.com/paoloanzn/microcodex/actions/runs/51333307020)
on Apple Silicon, both builds passed all 130 tests. The compressed file
and a byte-only copy passed `cmp` and `codesign --verify`. Each ran as a
regular user with `TMPDIR=/dev/null` for direct `--help` launches.

| Measurement | Release | APFS compressed | Byte-only copy |
| --- | ---: | ---: | ---: |
| Logical bytes | 552,040 | 552,040 | 552,040 |
| Allocated storage | 540 KiB | 336 KiB | 540 KiB |
| Help peak physical footprint, five runs | 951,104 B | 951,104 B | 951,104 B |
| Prompt peak RSS | 1.97 MiB | 1.97 MiB | — |
| Tool calls peak RSS | 2.09 MiB | 2.09 MiB | — |

The storage saving is 37.8% on the destination volume. It does not reduce
the file's byte-stream length. CI compares the sessions against the same
revision with the regular 5% RSS check. The physical footprint reported by
`/usr/bin/time -l` is also process-specific. Neither measurement establishes
a 5% bound on total system memory including APFS caches.

### Linux on an existing Btrfs filesystem

Linux [loads ordinary ELF segments](https://github.com/torvalds/linux/blob/v6.12/fs/binfmt_elf.c#L400)
from their file offsets. There is no standard ELF flag to decompress a
loadable segment on a fault. A filesystem can supply decompressed bytes
transparently. We tested this on an existing Btrfs volume with an ordinary
file owner (UID 1000), with no mount or extraction step at application
startup. Normal application data such as session history still needs storage.

The owner set the [Btrfs compression property](https://btrfs.readthedocs.io/en/latest/Compression.html)
to Zstandard before writing the release. Both copies were checked byte for
byte after measurement. The table uses 128 KiB writes with `fdatasync` after
each write and the same five-boot guest peak methodology as above. Disk
usage is the sum of the data extent lengths from `btrfs inspect-internal
dump-tree`. File block counts alone obscured the compression.

| Linux guest | Data extents, plain → compressed | Help peak, KiB | Prompt peak, KiB | Tool calls peak, KiB |
| --- | ---: | ---: | ---: | ---: |
| x86-64 | 752 → 536 KiB | 856 → 1,128 | 1,116 → 1,384 | 1,372 → 1,748 |
| ARM64 | 712 → 572 KiB | 836 → 1,024 | 1,068 → 1,236 | 1,476 → 1,636 |

The compressed prompt grew by 24.0% on x86-64 and 15.7% on ARM64.
After even `--help`, every executable page was resident on both guests.
Additional trials with smaller writes and a startup `MADV_RANDOM` hint
on read-only segments still populated every page. These findings apply to
the tested kernels and layout. Copying an ELF to a different filesystem
also loses the Btrfs storage policy.

### Linux memory estimate for user-space paging

We also estimated the cost of serving 4 KiB requests in user space. This
was a **data-only replay**. It did not run instructions from decompressed
pages or produce a standalone compressed ELF.

- The control ran the ordinary static release from a cold ext4 disk. In
  the replay, the original program was already in the guest's boot image,
  so its file storage was charged before sampling. The trace reader held
  the decoded working set in memory throughout the real application run.
- For each workload, the request set was the union of executable pages
  resident after five plain runs with disk read-ahead disabled. The prompt
  requested 93 pages on each architecture. The replay used byte-transformed
  data with the release's page layout, independent DEFLATE records and
  checksums. The indexed datasets took 452 KiB on x86-64 and 448 KiB on
  ARM64. These sizes exclude the decoder and test harness.
- For each request, a separate thread handled a synthetic zero-fill fault
  on an unrelated data region via
  [userfaultfd](https://docs.kernel.org/admin-guide/mm/userfaultfd.html).
  The reader separately decoded and checked each requested record. The
  tests included the thread, fault handling, decode buffers, output pages
  and file cache. The test code itself was preloaded. This does not model
  the full costs of a loader, executable mappings, instruction faults,
  simultaneous launches or startup time.
- Both replay variants read the same records. The buffered variant requested
  random access to limit read-ahead. Direct I/O bypassed the compressed
  file cache on the test disks. It can require specific alignment and
  [depends on filesystem support](https://man7.org/linux/man-pages/man2/open.2.html).

The largest sampled guest memory increases over five boots per workload
were as follows, in KiB. Only the release column represents a conventional
executable loaded from disk.

| Guest | Workload | Release | Buffered replay | Direct I/O replay |
| --- | --- | ---: | ---: | ---: |
| x86-64 | Help | 624 | 392 | 280 |
| x86-64 | Prompt | 1,072 | 1,056 | 784 |
| x86-64 | Tool calls | 1,412 | 1,416 | 1,164 |
| ARM64 | Help | 664 | 496 | 352 |
| ARM64 | Prompt | 1,064 | 1,088 | 812 |
| ARM64 | Tool calls | 1,440 | 1,476 | 1,192 |

The direct-read prompt estimate was 26.9% below the x86-64 control and
23.7% below the ARM64 control. The buffered estimates were within 3% of
their respective controls across these workloads.

The default prompt left 67 compressed file pages cached on x86-64 and 71
on ARM64 with buffered random reads. Direct I/O left zero on both. In a
separate single-run control without the fault thread, default buffered
read-ahead populated all 113 and 112 pages respectively. Larger 16 KiB
records reduced the dataset to 424 KiB on both architectures but raised
the direct-read prompt estimate from 760 to 896 KiB on x86-64 and 772 to
868 KiB on ARM64 in that control.

There are two other limits to portability.

- The guests allowed `UFFD_USER_MODE_ONLY` at UID 1000. The cloud workspace
  returned `EPERM` for the same feature probe. A binary cannot assume that
  a kernel or sandbox permits this API.
- [User-only fault handling](https://man7.org/linux/man-pages/man2/userfaultfd.2.html)
  does not service kernel-originated faults. In the ARM64 guest a one-byte
  `write` to a pipe returned `EFAULT` when its source was a missing test
  page. The same probe succeeded under User-Mode Linux. Passing unpopulated
  data directly to system calls would need separate correctness tests.

The direct-read replay suggests room for further work. It does not certify
a working compressed standalone Linux binary against the 5% budget.
