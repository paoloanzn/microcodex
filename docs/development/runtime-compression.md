# Runtime compression on Linux

`make packed` builds the usual stripped static executable and runs
[UPX](https://github.com/upx/upx/releases) on it. The result is a single
executable with a small decompressor. Each launch restores the code and data
in memory before entering MicroCodex. This also happens when the agent tool
starts a child through `/proc/self/exe`. Running the result requires no UPX
installation or separate launcher.

The experiment leaves `build/static/microcodex`, release packaging and the
installer unchanged. Before replacing `build/packed/microcodex`, the build
unpacks a temporary copy and compares it byte for byte with the static input.
This checks losslessness. The test suite checks the running decompressor and
the application together.

## Reproduce the experiment

Start with the submodules initialized, Zig 0.14.1 and UPX on `PATH`. You can
also pass `ZIG=/path/to/zig UPX_BIN=/path/to/upx` to make. Tests and benchmarks
need Ruby. The Linux memory measurement needs permission to trace child
processes.

```sh
make -j4 packed
upx --fileinfo build/packed/microcodex
build/packed/microcodex --help
make test-packed
make bench-packed
```

Each target repacks the same static input. To isolate the instruction filter
or try a denser encoding, run the following commands. Pass the same
`UPX_FLAGS` to `make test-packed` to test that variant.

```sh
make bench-packed UPX_FLAGS='-9 --no-lzma --no-filter'
make bench-packed UPX_FLAGS='--best --lzma'
```

## Results on Linux x86-64

With MicroCodex `d320920`, Zig 0.14.1 and UPX 5.3.1, the default experiment
saved **405,224 bytes (52.7%)**. All 126 tests passed on each of the three
builds below, including sub-agent execution, cancellation and terminal UI tests.

| Build | Bytes on disk | Median warm `--help` | Peak RSS, simple prompt | Peak RSS, two tools |
|---|---:|---:|---:|---:|
| Static input | 768,400 | 0.5 ms | 0.67 MiB | 0.99 MiB |
| UPX NRV (default `-9 --no-lzma`) | 363,176 | 8.8 ms | 1.11 MiB | 1.11 MiB |
| UPX LZMA (`--best --lzma`) | 331,632 | 28.4 ms | 1.09 MiB | 1.09 MiB |

UPX selected x86 filter `0x49` for both packed builds. It rewrites relative
branch operands so instructions targeting the same location compress better.
Disabling the filter with the same NRV settings yielded 384,800 bytes. The
filter accounted for 21,624 bytes of the savings. The rest came from general
compression of the executable.

The timing includes process creation through exit for 101 warm launches per
build after five warmups. The benchmark alternates launch order. Timings vary
by host and load. Peak resident memory is the largest of three runs per
mock-server scenario, including decompression.

NRV leaves 636,824 bytes below 1,000,000 bytes and starts faster than LZMA.
The cost is higher peak memory and less opportunity to share code pages across
processes. Both packed builds fit the absolute 1 MiB file and 16 MiB memory
budgets. Their memory increases exceed the 5% growth limit that
`make footprint FOOTPRINT_BASE=origin/main` enforces between revisions.
Keep packing opt-in while evaluating that cost. The benchmark warns about
growth against the static input and enforces the absolute budgets. Release checks
continue to measure the ordinary build.

Only Linux x86-64 was tested. Verify arm64 and hosts with restrictions on
executable memory before distributing a packed build. This experiment does
not cover macOS.
