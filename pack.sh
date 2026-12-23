#!/bin/sh
# Build the compact executable from the stripped release build. Called by
# make packed from the source directory. Never modify the release input.
set -eu

mkdir -p build/packed
work=$(mktemp -d build/packed/stage.XXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
output=$work/microcodex
platform=$(uname -s)
arch=$(uname -m)

case "$platform:$arch" in
    Linux:x86_64 | Linux:aarch64)
        input=build/static/microcodex
        # Build and undo the branch transform with the same code as the
        # launcher. Independent gzip members bound the decode workspace.
        export LC_ALL=C
        include=$(pkg-config --variable=includedir libdeflate)
        lib=$(pkg-config --variable=libdir libdeflate)
        block=131072
        before=$(wc -c < "$input")
        set -- "${ZIG:-zig}" cc -target "$arch-linux-musl" -mcpu=baseline -Os -static -s \
            -Wall -Wextra -Werror -DBLOCK_SIZE="$block"
        "$@" -DPACK_FILTER pack-linux.c -o "$work/filter"
        "$work/filter" < "$input" > "$work/filtered"
        split -b "$block" "$work/filtered" "$work/block-"
        zopfli --i5 --gzip "$work"/block-*
        sizes=
        for member in "$work"/block-*.gz; do
            sizes="$sizes$(wc -c < "$member"),"
        done
        cat "$work"/block-*.gz > "$work/archive.gz"
        archive=$(wc -c < "$work/archive.gz")
        "$@" -idirafter "$include" \
            -DMEMBER_SIZES="$sizes" -DARCHIVE_SIZE="$archive" -DORIGINAL_SIZE="$before" \
            pack-linux.c "$lib/libdeflate.a" -o "$work/launcher"
        cat "$work/launcher" "$work/archive.gz" > "$output"
        chmod +x "$output"
        tail -c "$archive" "$output" > "$work/check.gz"
        gzip -dc "$work/check.gz" > "$work/filtered"
        "$work/filter" --restore < "$work/filtered" > "$work/restored"
        cmp "$input" "$work/restored"
        after=$(wc -c < "$output")
        ;;
    Darwin:arm64)
        input=build/microcodex
        # APFS decompresses blocks on demand. The signed Mach-O must remain
        # byte-identical, so compare allocated storage instead of file length.
        ditto --hfsCompression "$input" "$output"
        cmp "$input" "$output"
        codesign --verify "$output"
        before=$(( $(stat -f %b "$input") * 512 ))
        after=$(( $(stat -f %b "$output") * 512 ))
        ;;
    *)
        echo "Unsupported compression target: $platform $arch" >&2
        exit 1
        ;;
esac

if [ "$after" -le 0 ] || [ "$after" -ge "$before" ]; then
    echo "Compression saved no space on $platform $arch" >&2
    exit 1
fi

# Exercise the actual startup path with the same argv[0] in both runs.
(cd "$(dirname "$input")" && ./microcodex --help) > "$work/expected"
(cd "$work" && ./microcodex --help) > "$work/actual"
cmp "$work/expected" "$work/actual"
mv "$output" build/packed/microcodex
printf 'build/packed/microcodex: %d bytes saved (%s %s)\n' "$((before - after))" "$platform" "$arch"
