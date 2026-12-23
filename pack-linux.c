// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// Linux compact build. pack.sh appends independent gzip members to this
// executable. Keep just one member and its output in memory at a time.
#define _GNU_SOURCE

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Normalize PC-relative branch targets before compression. The scan is
// reversible even in data: it tests only bits that the transform preserves.
// Never read across a block boundary or require a disassembler.
static void branches(unsigned char* data, size_t length, uint32_t base, int restore) {
#if defined(__x86_64__)
    for (size_t i = 0; i + 5 <= length; ++i) {
        // CALL/JMP with a signed 25-bit displacement. Keep the high byte
        // either 00 or ff so both scans advance over the same operands.
        if ((data[i] & 0xfe) != 0xe8 || (data[i + 4] != 0 && data[i + 4] != 0xff)) continue;
        uint32_t value;
        memcpy(&value, data + i + 1, sizeof value);
        const uint32_t pc = base + (uint32_t)i + 5;
        value = (restore ? value - pc : value + pc) & 0x1ffffff;
        if (value & 0x1000000) value |= 0xfe000000;
        memcpy(data + i + 1, &value, sizeof value);
        i += 4;
    }
#elif defined(__aarch64__)
    // BL has a signed 26-bit immediate in units of four bytes.
    for (size_t i = 0; i + 4 <= length; i += 4) {
        uint32_t value;
        memcpy(&value, data + i, sizeof value);
        if ((value >> 26) != 0x25) continue;
        const uint32_t pc = (base + (uint32_t)i) / 4;
        value = 0x94000000 | ((restore ? value - pc : value + pc) & 0x3ffffff);
        memcpy(data + i, &value, sizeof value);
    }
#else
#error Unsupported compact build architecture
#endif
}

#ifdef PACK_FILTER
// Build-time filter. Verify the inverse on the final archive before publishing.
int main(int argc, char** argv) {
    const int restore = argc == 2 && strcmp(argv[1], "--restore") == 0;
    if (argc != 1 && !restore) return 2;
    static unsigned char block[BLOCK_SIZE];
    uint32_t base = 0;
    size_t n;
    while ((n = fread(block, 1, sizeof block, stdin)) != 0) {
        branches(block, n, base, restore);
        if (fwrite(block, 1, n, stdout) != n) return 1;
        base += (uint32_t)n;
    }
    return ferror(stdin) || fflush(stdout) != 0;
}
#else
#include <libdeflate.h>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int unpack(int output) {
    static const size_t sizes[] = {MEMBER_SIZES};
    static unsigned char compressed[BLOCK_SIZE + 4096];
    static unsigned char decoded[BLOCK_SIZE];
    FILE* archive = fopen("/proc/self/exe", "re");
    if (!archive || fseek(archive, -ARCHIVE_SIZE, SEEK_END) != 0) return -1;

    struct libdeflate_decompressor* decoder = libdeflate_alloc_decompressor();
    if (!decoder) {
        errno = ENOMEM;
        return -1;
    }
    size_t remaining = ORIGINAL_SIZE;
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        const size_t size = sizes[i];
        const size_t length = remaining < BLOCK_SIZE ? remaining : BLOCK_SIZE;
        size_t used;
        // A null output count requests the exact decoded length. Verify the
        // gzip checksum and reject trailing bytes in the member as well.
        if (length == 0 || size > sizeof compressed || fread(compressed, 1, size, archive) != size ||
            libdeflate_gzip_decompress_ex(decoder, compressed, size, decoded, length, &used, NULL) !=
                LIBDEFLATE_SUCCESS ||
            used != size) {
            errno = EBADMSG;
            return -1;
        }
        branches(decoded, length, (uint32_t)(ORIGINAL_SIZE - remaining), 1);
        // Large writes can make Linux fault in entire multi-page folios.
        // Write in 4 KiB units to keep cold code off the resident set.
        for (size_t offset = 0; offset < length;) {
            const size_t left = length - offset;
            const ssize_t n = write(output, decoded + offset, left < 4096 ? left : 4096);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            offset += (size_t)n;
        }
        remaining -= length;
    }
    if (remaining != 0) {
        errno = EBADMSG;
        return -1;
    }
    libdeflate_free_decompressor(decoder);
    return fclose(archive);
}

static int launch(char** argv, char** envp) {
    const char* dir = getenv("TMPDIR");
    // O_EXCL prevents linking the temporary inode into the filesystem. The
    // kernel reclaims it on the last close, even after an error or SIGKILL.
    const int fd = open(dir && *dir ? dir : "/tmp", O_WRONLY | O_TMPFILE | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 || unpack(fd) != 0 || fchmod(fd, 0500) != 0) return -1;

    // Linux rejects execution while a writer is open. Reopen the same inode
    // read-only, then replace this process so the kernel demand-pages the ELF.
    char path[40];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    const int executable = open(path, O_RDONLY | O_CLOEXEC);
    if (executable < 0 || close(fd) != 0) return -1;
    return fexecve(executable, argv, envp);
}

int main(int argc, char** argv, char** envp) {
    (void)argc;
    launch(argv, envp);
    if (errno == EBADMSG) {
        fputs("microcodex: corrupt compact executable\n", stderr);
    } else {
        perror("microcodex: cannot start compact build (check TMPDIR and /proc)");
    }
    return 126;
}
#endif
