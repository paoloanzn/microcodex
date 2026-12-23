#!/bin/sh
# Compare two otherwise identical stripped, static Linux programs. One
# copies stdin and the other decompresses a Zstandard frame first. The
# 1 MiB buffers live in BSS. This estimates decoder size on disk only.
set -eu

if [ "$#" -ne 1 ] || [ ! -f "$1/zstddeclib.c" ]; then
    echo "usage: sh tests/zstd-size.sh DIR_CONTAINING_ZSTDDECLIB_C" >&2
    exit 2
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/probe.c" <<'C'
#include <unistd.h>
#ifdef DECODE
#include "zstddeclib.c"
#endif
static char input[1 << 20], output[1 << 20];
int main(void) {
    size_t n = 0;
    while (n < sizeof input) {
        ssize_t got = read(0, input + n, sizeof input - n);
        if (got < 0) return 1;
        if (!got) break;
        n += got;
    }
#ifdef DECODE
    n = ZSTD_decompress(output, sizeof output, input, n);
    if (ZSTD_isError(n)) return 1;
    char *buf = output;
#else
    char *buf = input;
#endif
    return write(1, buf, n) != n;
}
C

for arch in x86_64 aarch64; do
    for target in COPY DECODE; do
        "${ZIG:-zig}" cc -target "$arch-linux-musl" -mcpu=baseline -static -Oz -flto -s \
            -Wl,--gc-sections -I"$1" -D"$target" -DNDEBUG -DHUF_FORCE_DECOMPRESS_X1 \
            -DZSTD_FORCE_DECOMPRESS_SEQUENCES_SHORT -DZSTD_NO_INLINE -DDYNAMIC_BMI2=0 \
            -DZSTD_NO_UNUSED_FUNCTIONS "$work/probe.c" -o "$work/$target"
    done
    printf '%s added %d bytes\n' "$arch" "$(( $(wc -c < "$work/DECODE") - $(wc -c < "$work/COPY") ))"
done
