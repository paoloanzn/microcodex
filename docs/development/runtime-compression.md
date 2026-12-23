# Runtime compression and startup

The experimental `make packed` target creates `build/packed/microcodex`.
It leaves the release build, installer and update policy unchanged. For Linux,
UPX NRV saves nearly half the file with a few milliseconds of extra startup.
On Apple Silicon, APFS saves disk space with little change in warm launch time.
In both cases, the launcher’s network check can take much longer.

## Native results

[GitHub Actions run 51299307828](https://github.com/paoloanzn/microcodex/actions/runs/51299307828)
tested commit `781bd6b` on native Ubuntu 24.04 x86-64 and ARM64 runners and a
macOS 26 Apple Silicon runner. Linux used Zig 0.14.1 and UPX 5.3.1. Compare
each row with its own baseline because hardware and OS differ.

| Platform and method | Original → compressed | Saved | Warm launch, original → compressed | Simple prompt peak RSS | Tests passed |
|---|---:|---:|---:|---:|---:|
| Linux x86-64, NRV | 768,400 → 363,176 B | 52.7% | 0.24 → 5.58 ms | 0.68 → 1.10 MiB | 126/126 |
| Linux x86-64, LZMA | 768,400 → 331,632 B | 56.8% | 0.27 → 20.58 ms | 0.68 → 1.09 MiB | 126/126 |
| Linux ARM64, NRV | 727,008 → 393,864 B | 45.8% | 0.38 → 3.75 ms | 0.68 → 1.10 MiB | 126/126 |
| Linux ARM64, LZMA | 727,008 → 331,940 B | 54.3% | 0.41 → 15.51 ms | 0.69 → 1.06 MiB | 126/126 |
| Apple Silicon, APFS | 540 → 336 KiB allocated | 37.8% | 2.78 → 2.87 ms | 1.95 → 1.95 MiB | 130/130 |

**Linux** measures bytes in a standalone ELF file including its decoder.
Each invocation, including a sub-agent started through `/proc/self/exe`,
unpacks in memory. Running it needs no external UPX installation. Packing
raises simple-session peak memory beyond the project's 5% growth threshold,
though all builds stay under the 16 MiB absolute budget. The experiment warns
on growth. The release comparison still enforces the threshold.

**Apple Silicon** measures allocated blocks. UPX 5.3.1 does not support this
Mach-O target. [ditto --hfsCompression](https://keith.github.io/xcode-man-pages/ditto.1.html#hfsCompression)
lets the filesystem decompress blocks on demand. The signed file is still
**552,040 logical bytes** and counts at that size against the executable budget.
An ordinary byte copy or extraction can lose this benefit. Apply compression at
installation on a supporting volume. The build compares bytes, verifies the
signature and requires fewer allocated blocks. The benchmark runs the file
in place so copying cannot silently remove compression.

Warm launch is the median time from process creation through `--help` exit
over 101 alternating launches per executable after five warmups. This avoids
the launcher, credentials and network. Peak RSS is the largest of three runs
per mock-server scenario. The two-tool scenario peaked at 2.34 MiB on x86-64
NRV, 2.00 MiB on ARM64 NRV and 2.08 MiB on APFS. It includes child processes.

### Why ARM64 disables the UPX instruction filter

On x86-64, UPX filter `0x49` saved 21,624 bytes compared with NRV without
filtering. Linux ARM64 filter `0x52` produced a 377,960-byte NRV file that
unpacked byte for byte but [crashed test T13.20](https://github.com/paoloanzn/microcodex/actions/runs/51298579297/job/158467517093).
Under memory pressure the read tool must report a caught allocation failure.
The filtered program instead received SIGSEGV. We reproduced the failure
with NRV and LZMA under QEMU. Disabling the filter restored recovery in both,
then both passed the native suite. The Makefile applies `--no-filter` on
Linux ARM64 even when changing codecs. Keep the exception test alongside
the offline round trip.

## What delays the first session?

1. [launcher.sh](../../launcher.sh) normally checks for updates when stdin
   and stderr are terminals with a usable controlling terminal. It fetches
   the platform checksum from the latest GitHub release and compares it
   before executing the application. An available update can prompt the
   user. `MICROCODEX_NO_UPDATE_CHECK=1` skips this step.
2. On Linux the packed executable restores itself before entering application
   code. On macOS APFS can service reads as pages are needed.
3. [main.cpp](../../main.cpp) loads credentials and fetches the
   [model catalog](../../model-catalog.cpp) before opening the interactive
   UI, starting a one-shot prompt or serving a session. The default request
   goes to `chatgpt.com/backend-api/codex/models`, with a five-second timeout
   per attempt. A 401 can trigger token renewal and a retry. On failure the
   app warns and falls back to built-in context limits. Direct `--help`
   bypasses this path.

The current Linux model request starts after decompression. The GitHub
checksum request is independent and can overlap both decompression and
the model request **if the update decision can wait**. A background result
could inform a later prompt. Installing an update before this invocation
requires a decision before starting it.

### Controlled network experiment

[tests/startup-network.rb](../../tests/startup-network.rb) times the first
`serve` status after the session opens, a proxy for readiness that excludes
terminal drawing. Each endpoint adds 100 ms of loopback delay. The benchmark
uses isolated test credentials and a matching checksum, forces the launcher
check for the serial case, and reports medians of seven runs. The parallel
case runs a separate curl and digest comparison alongside the launcher with
its own check disabled. It joins that work and also prints time through exit.
This is a prototype. It never prompts for or installs an update.

| Compressed build | Update disabled | Current serial check | Parallel check | Time saved vs serial |
|---|---:|---:|---:|---:|
| Linux x86-64 NRV | 110.4 ms | 223.2 ms | 109.1 ms | 114.1 ms |
| Linux ARM64 NRV | 107.9 ms | 222.3 ms | 107.6 ms | 114.7 ms |
| Apple Silicon APFS | 127.2 ms | 372.5 ms | 181.9 ms | 190.6 ms |

Timing includes shell and hashing overhead. The parallel version uses a Ruby
digest while the launcher uses system tools, so the difference also includes
those costs. Small differences between parallel and disabled are noisy.
Separately, five live downloads of the Linux x86-64 checksum from the cloud
development machine took 280–552 ms, median 425 ms, with two redirects each.
That sample is network-specific. No live model API credentials were used.

## Reproduce the native benchmarks

Initialize the submodules. Linux needs Zig 0.14.1 and UPX on `PATH`, or
`ZIG=/path/to/zig UPX_BIN=/path/to/upx`. Apple Silicon needs Xcode command
line tools and APFS compression support. Tests and measurements use Ruby,
curl and the ability to trace child processes on Linux.

```sh
make -j4 packed
build/packed/microcodex --help
make test-packed
make bench-packed
```

Each target repacks the original. For the denser Linux variant run both
`make bench-packed UPX_FLAGS='--best --lzma'` and
`make test-packed UPX_FLAGS='--best --lzma'`. The
[experimental workflow](../../.github/workflows/compression.yml) runs both
variants on Linux and the filesystem experiment on Apple Silicon.

## Research and offline codec trials

[Multanen et al. (2024)](https://doi.org/10.1007/s10617-024-09290-2)
study programmable instruction dictionaries in embedded processors.
[Wallentowitz et al. (2026)](https://doi.org/10.1145/3801488.3807976)
cover RISC-V instruction compression. Hardware-specific results do not
establish a gain for an ordinary ARM64 or x86-64 user-space executable.
We tested two software approaches on the actual release files.

* **Branch conversion (BCJ).** Encode relative destinations in a form that
  repeats across instructions. The [XZ ARM64 filter](https://github.com/tukaani-project/xz/blob/v5.8.1/src/liblzma/simple/arm64.c)
  targets BL and ADRP. We used XZ's standalone reversible transforms with
  Zstandard and LZMA2, including four-byte literal alignment on ARM64.
* **Independent blocks.** [Gao et al., USENIX ATC 2019](https://www.usenix.org/conference/atc19/presentation/gao)
  studied I/O amplification and memory use with compressed filesystems.
  To estimate the cost of random access, we tested independent 64 KiB input
  blocks with a four-byte offset per frame. EROFS itself uses a different,
  fixed-output design.

These are **compressed payload bytes**, excluding any executable loader and
decoder. All inputs came from [CI for d320920](https://github.com/paoloanzn/microcodex/actions/runs/51071057611).
All trials ran on the same x86-64 host and checked every decoded byte.

| Input | Zstd 19 | BCJ + Zstd | BCJ + Zstd, 64 KiB | XZ | BCJ + XZ |
|---|---:|---:|---:|---:|---:|
| Linux x86-64 | 370,051 | 351,066 | 375,219 | 348,132 | 329,452 |
| Linux ARM64 | 374,104 | 358,782 | 382,058 | 321,952 | 307,888 |
| macOS ARM64 | 276,471 | 260,146 | 279,327 | 240,200 | 225,564 |

BCJ + Zstd decoded in 1.4–3.4 ms on this host, including Python overhead.
BCJ + XZ took 11.6–19.0 ms. Independent blocks cost 6–8% more space than a
single BCJ + Zstd frame. A separate static link probe using Zig and the
[minimized Zstandard decoder](https://github.com/facebook/zstd/blob/v1.5.7/lib/README.md)
added 33,064 bytes on x86-64 and 29,920 bytes on ARM64. These are estimates
from a small test program. The Python timings use the full library.

On x86-64 the decoder already outweighs the 12,110-byte advantage of the
BCJ + Zstd payload over UPX NRV. On ARM64 only 5,162 bytes would remain for
the branch conversion and loader before losing that advantage. NRV remains
the better tested choice. For perceived startup speed, prioritize reducing
synchronous network waits.

### Reproduce the offline tests

Use Python 3, `zstandard` 0.25.0 and liblzma 5.8 or later. The probe takes
a local [Zstandard v1.5.7 checkout](https://github.com/facebook/zstd/tree/v1.5.7/build/single_file_libs)
and Zig 0.14.1. It compiles both Linux architectures without executing them.

```sh
python3 tests/codec-bench.py x86 microcodex-x86_64-unknown-linux-gnu
python3 tests/codec-bench.py arm64 microcodex-aarch64-unknown-linux-gnu microcodex-aarch64-apple-darwin
decoder=/path/to/zstd/build/single_file_libs
(cd "$decoder" && sh create_single_file_decoder.sh)
sh tests/zstd-size.sh "$decoder"
```
