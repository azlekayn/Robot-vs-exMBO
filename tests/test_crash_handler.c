// SPDX-License-Identifier: GPL-2.0-or-later
// The crash-report formatter and the SIGABRT handler, without the game or a GPU.
#include "crash_handler.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
}

int main(void) {
    exmbo_crash_set_thread_name(""); // no inherited name in the tester's process
    char text[512];
    const char *frames[] = {"exmbo.exe+0x1234", "libc.so+0x99"};
    size_t length = exmbo_crash_write(text, sizeof(text), "std::terminate (uncaught exception)",
                                      4242, frames, 2);
    if (strstr(text, "Crash: std::terminate (uncaught exception) (thread 4242)\n") == NULL)
        return fail(text);
    if (strstr(text, "  #0 exmbo.exe+0x1234\n") == NULL) return fail(text);
    if (strstr(text, "  #1 libc.so+0x99\n") == NULL) return fail(text);
    if (length != strlen(text)) return fail("length mismatch");

    // The fault path names the thread, and a caller-formatted header keeps its own wording.
    exmbo_crash_set_thread_name("GpuCommand");
    length = exmbo_crash_write(text, sizeof(text), "abort", 7, NULL, 0);
    if (strstr(text, "Crash: abort (thread 7 [GpuCommand])\n") == NULL) return fail(text);
    length = exmbo_crash_write_report(
        text, sizeof(text),
        "Fault: read access to 0x60 at amdvlk64.dll+0x2b5f3f0 (thread 7 [GpuCommand])\n",
        frames, 2);
    if (strstr(text, "Fault: read access to 0x60 at amdvlk64.dll+0x2b5f3f0") == NULL)
        return fail(text);
    if (strstr(text, "  #1 libc.so+0x99\n") == NULL) return fail(text);
    if (length != strlen(text)) return fail("report length mismatch");
    exmbo_crash_set_thread_name("");

    // More frames than the report stores: only the first CRASH_FRAMES are kept, in order.
    const char *many[20];
    char names[20][16];
    for (int i = 0; i < 20; ++i) {
        snprintf(names[i], sizeof(names[i]), "f%d", i);
        many[i] = names[i];
    }
    exmbo_crash_write(text, sizeof(text), "frames", 1, many, 20);
    if (strstr(text, "  #15 f15\n") == NULL) return fail("frame cap 16");
    if (strstr(text, "  #16 f16\n") != NULL) return fail("frame cap overflow");

    exmbo_crash_set_thread_name("");
    // Stored names are sanitized: an injected newline, a path, a user@host or non-ASCII cannot
    // reach the line. A separator/colon/'@' ends the name, so C:\Users\Alice keeps only "C".
    exmbo_crash_set_thread_name("Gpu\nCmd");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [Gpu_Cmd]") == NULL) return fail(text);
    exmbo_crash_set_thread_name("C:\\Users\\Alice\\secret");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [C]") == NULL) return fail(text);
    if (strstr(text, "Alice") != NULL) return fail("path survived name sanitizing");
    exmbo_crash_set_thread_name("worker@host");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [worker]") == NULL) return fail(text);
    // Role punctuation survives: only a drive/URI colon ends the name.
    exmbo_crash_set_thread_name("shadPS4:GpuSched");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [shadPS4_GpuSched]") == NULL) return fail(text);
    exmbo_crash_set_thread_name("https://host/x");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [https]") == NULL) return fail(text);
    exmbo_crash_set_thread_name("caf\xc3\xa9");
    exmbo_crash_write(text, sizeof(text), "abort", 1, NULL, 0);
    if (strstr(text, " [caf__]") == NULL) return fail(text);

    // A tiny buffer is NUL-terminated and never overrun.
    char tiny[8];
    exmbo_crash_write(tiny, sizeof(tiny), "abort", 1, NULL, 0);
    if (tiny[sizeof(tiny) - 1] != '\0') return fail("tiny buffer not terminated");

    // Exception text is redacted before it can be copied into last_crash.log.
    char redacted[128];
    exmbo_crash_redact(redacted, sizeof(redacted), "open /" "home/deck/Games/x.ini failed");
    if (strcmp(redacted, "open ~/Games/x.ini failed") != 0) return fail(redacted);
    exmbo_crash_redact(redacted, sizeof(redacted), "Settings: C:\\Users\\Ana\\port.ini");
    if (strcmp(redacted, "Settings: ~\\port.ini") != 0) return fail(redacted);
    exmbo_crash_redact(redacted, sizeof(redacted), "/Users/bob/Games");
    if (strcmp(redacted, "~/Games") != 0) return fail(redacted);
    char cut[12];
    exmbo_crash_redact(cut, sizeof(cut), "aaaaaaaaaaaaaaaaaaaa");
    if (strlen(cut) != sizeof(cut) - 1 || strcmp(cut + strlen(cut) - 3, "...") != 0)
        return fail("truncated redaction did not end in ...");

    // The real handler: a forked child aborts, the parent reads stderr and the status.
    int pipefd[2];
    if (pipe(pipefd) != 0) return fail("pipe");
    pid_t child = fork();
    if (child < 0) return fail("fork");
    if (child == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], 2);
        close(pipefd[1]);
        exmbo_crash_install();
        raise(SIGABRT);
        _exit(0); // not reached
    }
    close(pipefd[1]);
    char report[1024];
    // The handler writes the report in several write() calls: read to EOF, not once.
    ssize_t got = 0;
    for (;;) {
        ssize_t n = read(pipefd[0], report + got, sizeof(report) - 1 - (size_t)got);
        if (n <= 0 || (size_t)(got += n) >= sizeof(report) - 1) break;
    }
    close(pipefd[0]);
    int status = 0;
    waitpid(child, &status, 0);
    if (got <= 0) return fail("no crash report on stderr");
    report[got] = '\0';
    if (strstr(report, "Crash: abort (SIGABRT)") == NULL) return fail(report);
    if (strstr(report, "thread ") == NULL) return fail(report);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 128 + SIGABRT)
        return fail("abort exit status");
    printf("crash-handler-ok frames=2 abort=134\n");
    return 0;
}
