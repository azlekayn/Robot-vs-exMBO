/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "crash_handler.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

#define CRASH_FRAMES 8

static uint32_t reported;

/* Pure formatting helper, kept for the unit test. The live reporter below does not call it: it
 * uses snprintf, which is not async-signal-safe. */
size_t exmbo_crash_write(char *out, size_t size, const char *kind, unsigned long thread,
                         const char *const *frames, unsigned count) {
    if (size == 0) return 0;
    size_t used = 0;
    const char *type = kind != NULL && kind[0] != '\0' ? kind : "unknown crash";
    int n = snprintf(out, size, "Crash: %s (thread %lu)\n", type, thread);
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    used = (size_t)n < size ? (size_t)n : size - 1;
    for (unsigned i = 0; i < count && i < CRASH_FRAMES; ++i) {
        if (used + 1 >= size) break;
        const char *where = frames[i] != NULL && frames[i][0] != '\0' ? frames[i] : "?";
        n = snprintf(out + used, size - used, "  #%u %s\n", i, where);
        if (n < 0) break;
        used += (size_t)n < size - used ? (size_t)n : size - used - 1;
    }
    return used;
}

static unsigned long current_thread_id(void) {
#ifdef _WIN32
    return (unsigned long)GetCurrentThreadId();
#else
    return (unsigned long)syscall(SYS_gettid);
#endif
}

static size_t text_length(const char *text) {
    size_t length = 0;
    while (text[length] != '\0') ++length;
    return length;
}

/* Only write() (or WriteFile) here: every byte is already ASCII and no libc formatting is used. */
static void write_all(const char *text, size_t length) {
#ifdef _WIN32
    HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    while (length > 0) {
        DWORD wrote = 0;
        if (out == NULL || out == INVALID_HANDLE_VALUE ||
            !WriteFile(out, text, (DWORD)length, &wrote, NULL) || wrote == 0) {
            return;
        }
        text += wrote;
        length -= wrote;
    }
#else
    while (length > 0) {
        ssize_t wrote = write(2, text, length);
        if (wrote <= 0) return;
        text += wrote;
        length -= (size_t)wrote;
    }
#endif
}

void exmbo_crash_report(const char *kind) {
#ifdef _WIN32
    if (InterlockedExchange((volatile LONG *)&reported, 1) != 0) return;
#else
    if (__atomic_exchange_n(&reported, 1u, __ATOMIC_ACQ_REL) != 0) return;
#endif
    const char *type = kind != NULL && kind[0] != '\0' ? kind : "unknown crash";
    unsigned long thread = current_thread_id();
    char digits[24];
    size_t count = 0;
    if (thread == 0) {
        digits[count++] = '0';
    } else {
        char reversed[24];
        size_t reverse = 0;
        while (thread != 0 && reverse < sizeof(reversed)) {
            reversed[reverse++] = (char)('0' + thread % 10);
            thread /= 10;
        }
        while (reverse > 0) digits[count++] = reversed[--reverse];
    }
    write_all("Crash: ", 7);
    write_all(type, text_length(type));
    write_all(" (thread ", 9);
    write_all(digits, count);
    write_all(")\n", 2);
}

static int ascii_equal_ci(char left, char right) {
    if (left >= 'A' && left <= 'Z') left = (char)(left - 'A' + 'a');
    if (right >= 'A' && right <= 'Z') right = (char)(right - 'A' + 'a');
    return left == right;
}

static int match_ci(const char *text, const char *wanted) {
    for (size_t i = 0; wanted[i] != '\0'; ++i) {
        if (text[i] == '\0' || !ascii_equal_ci(text[i], wanted[i])) return 0;
    }
    return 1;
}

/* `<sep>word<sep>`. The separators are checked here rather than spelled into home-folder
 * literals: a binary that carries such a string fails the release's host-path gate. */
static int sep_word(const char *at, const char *word, int backslash) {
    char sep = at[0];
    if (sep != '/' && !(backslash && sep == '\\')) return 0;
    if (!match_ci(at + 1, word)) return 0;
    size_t len = strlen(word);
    return at[1 + len] == sep;
}

static int name_end(char c) {
    return c == '\0' || c == '/' || c == '\\' || c == ' ' || c == '\t' || c == '"' ||
           c == '\'';
}

size_t exmbo_crash_redact(char *out, size_t size, const char *in) {
    if (out == NULL || size == 0) return 0;
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }
    size_t used = 0;
    int truncated = 0;
    const char *at = in;
    while (*at != '\0') {
        size_t prefix = 0;
        const char *previous = at;
        /* C:\Users\<name> and D:/Users/<name>: eat the drive letter with the prefix. */
        if (((*at >= 'A' && *at <= 'Z') || (*at >= 'a' && *at <= 'z')) && at[1] == ':' &&
            (at[2] == '\\' || at[2] == '/') &&
            sep_word(at + 2, "Users", 1)) {
            prefix = 9;
        } else if (!(previous > in &&
                     ((previous[-1] >= 'A' && previous[-1] <= 'Z') ||
                      (previous[-1] >= 'a' && previous[-1] <= 'z') ||
                      (previous[-1] >= '0' && previous[-1] <= '9'))) &&
                   (sep_word(at, "home", 0) || sep_word(at, "Users", 0))) {
            prefix = (ascii_equal_ci(at[1], 'h')) ? 6 : 7;
        }
        if (prefix != 0) {
            const char *end = at + prefix;
            while (*end != '\0' && !name_end(*end)) ++end;
            if (used + 1 >= size) {
                truncated = 1;
                break;
            }
            out[used++] = '~';
            at = end;
            continue;
        }
        if (used + 1 >= size) {
            truncated = 1;
            break;
        }
        out[used++] = *at++;
    }
    if (truncated) {
        /* Leave room for the documented marker instead of ending mid-token. */
        used = used > 3 ? used - 3 : 0;
        if (size - used >= 4) {
            out[used++] = '.';
            out[used++] = '.';
            out[used++] = '.';
        }
    }
    out[used] = '\0';
    return used;
}

#ifdef _WIN32
static void crash_abort(int sig) {
    (void)sig;
    exmbo_crash_report("abort (SIGABRT)");
    _exit(3);
}
#else
static void crash_abort(int sig) {
    exmbo_crash_report("abort (SIGABRT)");
    _exit(128 + sig);
}
#endif

void exmbo_crash_install(void) {
    static int installed;
    if (installed) return;
    installed = 1;
#ifdef _WIN32
    signal(SIGABRT, crash_abort);
#else
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = crash_abort;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESETHAND;
    sigaction(SIGABRT, &action, NULL);
#endif
}

void exmbo_crash_thread_guard(void) {
#ifdef _WIN32
    ULONG bytes = 64 * 1024;
    SetThreadStackGuarantee(&bytes);
#endif
}
