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
        # NRV2E keeps the decoder small and fast. On x86-64, UPX normalizes
        # relative branches before compression. The ARM64 filter in UPX
        # 5.3.1 breaks exception handling (T13.20) despite a clean round trip.
        unset UPX
        set -- --best --nrv2e
        if [ "$arch" = aarch64 ]; then set -- "$@" --no-filter; fi
        "${UPX_BIN:-upx}" "$@" -o "$output" "$input"
        "${UPX_BIN:-upx}" -qqq -d -o "$work/restored" "$output"
        cmp "$input" "$work/restored"
        before=$(wc -c < "$input")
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
