// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// Runs a command and writes its peak resident set size, in KiB, to
// RESULT_FILE: the largest of any process in it, such as the shells the bash
// tool starts. It exits with the command's status.
//
// Linux keeps ru_maxrss from counters that lag by up to 32 pages per processor,
// so it can differ by 128 KiB between two runs of one executable. That is a
// fifth of what a small session uses. This helper instead stops every process
// at each system call and lets the kernel count its pages (smaps_rollup). A
// process only gives memory back through a system call, so none of its peaks is
// missed.
//
// macOS has the exact number in ru_maxrss.
//
// Usage: peak-rss RESULT_FILE COMMAND [ARG...]

#define _GNU_SOURCE  // wait4() and __WALL on glibc

#include <errno.h>
#include <stdio.h>

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <stdbool.h>
#include <stdint.h>

#include <sys/ptrace.h>

// Returns the resident set size in KiB, or 0 for a process that is gone.
static long resident_kib(const pid_t pid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/smaps_rollup", (long)pid);
    FILE* file = fopen(path, "r");
    if (file == NULL) return 0;
    char line[256];
    long kib = 0;
    while (fgets(line, sizeof line, file) != NULL && sscanf(line, "Rss: %ld", &kib) != 1) {}
    fclose(file);
    return kib;
}

// Runs the traced command to its end. Returns its peak, or -1 on an error.
static long run(const pid_t command, int* status) {
    long peak = 0;
    // Until exec() the process is still a copy of this helper.
    bool started = false;
    for (;;) {
        const pid_t pid = waitpid(-1, status, __WALL);
        if (pid == -1) {
            if (errno == EINTR) continue;
            perror("peak-rss: waitpid");
            return -1;
        }
        if (!WIFSTOPPED(*status)) {
            if (pid == command) return peak;
            continue;
        }
        const int event = *status >> 16;
        if (event == PTRACE_EVENT_EXEC) started = true;
        if (started) {
            const long kib = resident_kib(pid);
            if (kib > peak) peak = kib;
        }
        // Pass on signals, but not the stops that tracing itself causes.
        const int stop = WSTOPSIG(*status);
        const int signal = event != 0 || stop == (SIGTRAP | 0x80) ? 0 : stop;
        // This fails only for a process that was killed meanwhile.
        ptrace(started ? PTRACE_SYSCALL : PTRACE_CONT, pid, NULL, (void*)(intptr_t)signal);
    }
}
#else
static long run(const pid_t command, int* status) {
    struct rusage usage;
    while (wait4(command, status, 0, &usage) == -1) {
        if (errno != EINTR) {
            perror("peak-rss: wait4");
            return -1;
        }
    }
    return usage.ru_maxrss / 1024;  // bytes on macOS
}
#endif

int main(int argc, char* argv[]) {
    if (argc < 3) {
        fputs("usage: peak-rss RESULT_FILE COMMAND [ARG...]\n", stderr);
        return 2;
    }

    // The command starts when this pipe closes.
    int ready[2];
    if (pipe(ready) == -1) {
        perror("peak-rss: pipe");
        return 2;
    }
    const pid_t pid = fork();
    if (pid == -1) {
        perror("peak-rss: fork");
        return 2;
    }
    if (pid == 0) {
        char byte;
        close(ready[1]);
        if (read(ready[0], &byte, 1) != 0) _exit(127);
        close(ready[0]);
        execvp(argv[2], &argv[2]);
        perror("peak-rss: exec");
        _exit(127);
    }
    close(ready[0]);
#ifdef __linux__
    const long options =
        PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE;
    if (ptrace(PTRACE_SEIZE, pid, NULL, (void*)options) == -1) {
        perror("peak-rss: cannot trace the command");
        kill(pid, SIGKILL);
        return 2;
    }
#endif
    close(ready[1]);

    int status = 0;
    const long peak_kib = run(pid, &status);
    if (peak_kib == -1) return 2;
    if (peak_kib == 0) {
        fputs("peak-rss: could not measure the command\n", stderr);
        return 2;
    }
    FILE* result = fopen(argv[1], "w");
    if (result == NULL || fprintf(result, "%ld\n", peak_kib) < 0 || fclose(result) != 0) {
        perror("peak-rss: cannot write the result");
        return 2;
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + WTERMSIG(status);
}
