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
    char text[512];
    const char *frames[] = {"exmbo.exe+0x1234", "libc.so+0x99"};
    size_t length = exmbo_crash_write(text, sizeof(text), "std::terminate (uncaught exception)",
                                      4242, frames, 2);
    if (strstr(text, "Crash: std::terminate (uncaught exception) (thread 4242)\n") == NULL)
        return fail(text);
    if (strstr(text, "  #0 exmbo.exe+0x1234\n") == NULL) return fail(text);
    if (strstr(text, "  #1 libc.so+0x99\n") == NULL) return fail(text);
    if (length != strlen(text)) return fail("length mismatch");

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
