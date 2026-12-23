#!/bin/sh
# Build the compact executable from the stripped release build. Called by
# make packed from the source directory. Never modify the release input.
set -eu

case ${1:-} in
    '') directory=build/packed ;;
    --paged) directory=build/paged ;;
    *) echo "usage: sh pack.sh [--paged]" >&2; exit 2 ;;
esac
mkdir -p "$directory"
work=$(mktemp -d "$directory/stage.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
output=$work/microcodex
platform=$(uname -s)
arch=$(uname -m)

if [ "${1:-}" = --paged ]; then
    # SquashFS decodes independent blocks. Keep them one page long and
    # leave the small inode table uncompressed (4 KiB XZ dictionary).
    case "$platform:$arch" in
        Linux:x86_64) set -- -Xbcj x86 ;;
        Linux:aarch64) set -- ;;
        *) echo "Unsupported image target: $platform $arch" >&2; exit 1 ;;
    esac
    if [ "$(getconf PAGESIZE)" != 4096 ]; then
        echo "The paged image requires 4 KiB kernel pages" >&2
        exit 1
    fi
    input=build/static/microcodex
    image=$work/microcodex.squashfs
    unset SOURCE_DATE_EPOCH
    mksquashfs "$input" "$image" -noappend -noI -comp xz "$@" -b 4096 -all-root \
        -root-mode 0555 -action 'chmod(0555)@type(f)' -no-xattrs -mkfs-time 0 -all-time 0 -quiet -no-progress
    # Stream verification through cmp without extracting a second executable.
    unsquashfs -cat "$image" microcodex | cmp "$input" -
    before=$(wc -c < "$input")
    after=$(wc -c < "$image")
    if [ "$after" -le 0 ] || [ "$after" -ge "$before" ]; then
        echo "Image saved no space on $platform $arch" >&2
        exit 1
    fi
    mv "$image" "$directory/microcodex.squashfs"
    printf '%s/microcodex.squashfs: %d bytes saved (%s %s)\n' "$directory" "$((before - after))" "$platform" "$arch"
    exit 0
fi

case "$platform:$arch" in
    Linux:x86_64 | Linux:aarch64)
        input=build/static/microcodex
        # Build and undo the branch transform with the same code as the
        # launcher. Independent gzip members bound the decode workspace.
        export LC_ALL=C
        # Distro archives may depend on glibc (e.g. __read_chk on Ubuntu
        # ARM64). Build the decoder with the same musl toolchain as the app.
        package=libdeflate-1.27
        source_tar=build/packed/$package.tar.gz
        checksum=ba2050017be82bac2b18b0bb0e27f1991fc2365cbe5ad5582e05371c617ab1cb
        if [ ! -f "$source_tar" ]; then
            curl -fsSL --retry 3 "https://codeload.github.com/ebiggers/libdeflate/tar.gz/refs/tags/v1.27" \
                -o "$work/source.tar.gz"
            printf '%s  %s\n' "$checksum" "$work/source.tar.gz" | sha256sum -c --quiet
            mv "$work/source.tar.gz" "$source_tar"
        fi
        printf '%s  %s\n' "$checksum" "$source_tar" | sha256sum -c --quiet
        tar -xzf "$source_tar" -C "$work"
        lib=$work/$package/lib
        block=131072
        before=$(wc -c < "$input")
        set -- "${ZIG:-zig}" cc -target "$arch-linux-musl" -mcpu=baseline -Os -static -s \
            -Wall -DBLOCK_SIZE="$block"
        "$@" -Wextra -Werror -DPACK_FILTER pack-linux.c -o "$work/filter"
        "$work/filter" < "$input" > "$work/filtered"
        split -b "$block" "$work/filtered" "$work/block-"
        zopfli --i5 --gzip "$work"/block-*
        sizes=
        for member in "$work"/block-*.gz; do
            sizes="$sizes$(wc -c < "$member"),"
        done
        cat "$work"/block-*.gz > "$work/archive.gz"
        archive=$(wc -c < "$work/archive.gz")
        "$@" -Wextra -Werror -I"$work/$package" \
            -DMEMBER_SIZES="$sizes" -DARCHIVE_SIZE="$archive" -DORIGINAL_SIZE="$before" \
            -c pack-linux.c -o "$work/launcher.o"
        # Zig 0.14.1 cannot compile the AVX-512 CRC path on baseline x86.
        "$@" -DLIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_VPCLMULQDQ "$work/launcher.o" \
            "$lib/utils.c" "$lib/deflate_decompress.c" "$lib/gzip_decompress.c" "$lib/crc32.c" \
            "$lib/x86/cpu_features.c" "$lib/arm/cpu_features.c" -o "$work/launcher"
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
