"""Offline payload experiments. Never load or execute the input binaries."""

import argparse
import ctypes
import ctypes.util
import lzma
from pathlib import Path
from statistics import median
from time import perf_counter_ns

import zstandard as zstd


def bcj_filters(arch):
    # liblzma 5.8 exposes the same reversible branch transforms used by xz.
    # Call them independently so Zstandard can use the same preprocessor.
    lib = ctypes.CDLL(ctypes.util.find_library("lzma"))

    def bind(direction):
        try:
            fn = getattr(lib, f"lzma_bcj_{arch}_{direction}")
        except AttributeError:
            raise SystemExit("Install liblzma >= 5.8 for standalone BCJ filters") from None
        fn.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t]
        fn.restype = ctypes.c_size_t

        def transform(data, offset):
            buf = ctypes.create_string_buffer(data, len(data))
            fn(offset, buf, len(data))
            return buf.raw

        return transform

    return bind("encode"), bind("decode")


def measure(name, data, encode, decode, filters=None, block_size=None):
    # Each independent frame is addressable with a 32-bit file offset.
    # Charge for this index, even though we hold frames in a list here.
    size = block_size or len(data)
    frames = []
    for pos in range(0, len(data), size):
        block = data[pos:pos + size]
        frames.append(encode(filters[0](block, pos) if filters else block))
    stored = sum(map(len, frames)) + (4 * len(frames) if block_size else 0)

    def restore(i):
        block = decode(frames[i])
        return filters[1](block, i * size) if filters else block

    timings = []
    for run in range(22):
        start = perf_counter_ns()
        restored = b"".join(restore(i) for i in range(len(frames)))
        elapsed = perf_counter_ns() - start
        if restored != data:
            raise RuntimeError(f"{name} round trip failed")
        if run:
            timings.append(elapsed)
    print(f"{name:24} {stored:8} bytes  {median(timings) / 1e6:7.3f} ms")


def compare(path, arch):
    data = path.read_bytes()
    if not data:
        raise SystemExit(f"Empty input: {path}")
    print(f"{path} ({arch}, {len(data)} bytes), median full decode, 21 runs")
    bcj = bcj_filters(arch)
    encode = zstd.ZstdCompressor(level=19).compress
    decode = zstd.ZstdDecompressor().decompress
    measure("Zstd 19", data, encode, decode)
    measure("BCJ + Zstd 19", data, encode, decode, bcj)
    measure("BCJ + Zstd 19 (64 KiB)", data, encode, decode, bcj, 65536)

    options = {"id": lzma.FILTER_LZMA2, "preset": 6 | lzma.PRESET_EXTREME}
    if arch == "arm64":
        # Four-byte instructions. Condition literals on the byte position.
        options.update(pb=2, lp=2, lc=2)

    def xz(block):
        return lzma.compress(block, filters=[options])

    measure("XZ", data, xz, lzma.decompress)
    measure("BCJ + XZ", data, xz, lzma.decompress, bcj)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=["x86", "arm64"])
    parser.add_argument("inputs", nargs="+", type=Path)
    args = parser.parse_args()
    for path in args.inputs:
        compare(path, args.arch)
