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
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#define CRASH_FRAMES 16
#define CRASH_THREAD_NAME 64
/* A full report (header, registers and the frames) fits; it is a stack buffer so the signal and
 * vectored-exception paths never allocate. */
#define CRASH_REPORT_BYTES 8192

static uint32_t reported;

/* The thread name, kept where the fault path can read it without a lock: a small thread-local
 * buffer filled by exmbo_crash_set_thread_name (probe.c and Common::SetCurrentThreadName) and,
 * on Linux, by prctl(PR_GET_NAME), which is a plain syscall. It is never read with
 * GetThreadDescription: that allocates, and a fault can happen while the heap lock is held. A
 * DLL/driver thread that only called SetThreadDescription stays unnamed in the report. */
/* The Windows build is clang (MinGW target), which rejects `__declspec(thread)` under
 * -Wunknown-attributes; keep MSVC's spelling only for a real MSVC compile. */
#if defined(_MSC_VER) && !defined(__clang__)
#define EXMBO_CRASH_TLS __declspec(thread)
#else
#define EXMBO_CRASH_TLS __thread
#endif
static EXMBO_CRASH_TLS char crash_thread_name[CRASH_THREAD_NAME];
static EXMBO_CRASH_TLS int crash_thread_name_set;

/* ---- Formatting for the fault paths -------------------------------------------------------
 * Every byte is produced with copies and integer arithmetic, never snprintf: the signal and the
 * vectored handlers can run while the faulting thread holds the stdio, locale or heap lock. */

typedef struct {
    char *out;
    size_t size;
    size_t used;
} Text;

static void text_char(Text *text, char value) {
    if (text->used + 1 >= text->size) return;
    text->out[text->used++] = value;
}

static void text_string(Text *text, const char *value) {
    if (value == NULL) value = "?";
    while (*value != '\0') text_char(text, *value++);
}

static void text_decimal(Text *text, uint64_t value) {
    char digits[24];
    size_t count = 0;
    if (value == 0) {
        text_char(text, '0');
        return;
    }
    while (value != 0 && count < sizeof(digits)) {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (count > 0) text_char(text, digits[--count]);
}

static void text_finish(Text *text) {
    if (text->size == 0) return;
    text->out[text->used < text->size ? text->used : text->size - 1] = '\0';
}

/* The frame half of a report, appended after an already-written header. */
static void append_frames(Text *text, const char *const *frames, unsigned count) {
    for (unsigned i = 0; i < count && i < CRASH_FRAMES; ++i) {
        const char *where = frames != NULL && frames[i] != NULL && frames[i][0] != '\0'
                                ? frames[i]
                                : "?";
        text_string(text, "  #");
        text_decimal(text, i);
        text_char(text, ' ');
        text_string(text, where);
        text_char(text, '\n');
    }
}

/* `header` is written as it is; it is expected to end in '\n'. */
static size_t write_frames(char *out, size_t size, const char *header, const char *const *frames,
                           unsigned count) {
    Text text = {out, size, 0};
    text_string(&text, header != NULL ? header : "");
    if (text.used > 0 && text.out[text.used - 1] != '\n') text_char(&text, '\n');
    append_frames(&text, frames, count);
    text_finish(&text);
    return text.used;
}

/* The pure formatting helper, kept public for the unit test. `frames` are already resolved
 * strings. Returns the number of bytes written before the terminator. */
size_t exmbo_crash_write(char *out, size_t size, const char *kind, unsigned long thread,
                         const char *const *frames, unsigned count) {
    if (size == 0) return 0;
    Text text = {out, size, 0};
    const char *type = kind != NULL && kind[0] != '\0' ? kind : "unknown crash";
    text_string(&text, "Crash: ");
    text_string(&text, type);
    text_string(&text, " (thread ");
    text_decimal(&text, thread);
    const char *name = exmbo_crash_get_thread_name();
    if (name != NULL && name[0] != '\0') {
        text_string(&text, " [");
        text_string(&text, name);
        text_char(&text, ']');
    }
    text_string(&text, ")\n");
    append_frames(&text, frames, count);
    text_finish(&text);
    return text.used;
}

/* Same, but the caller already formatted the first line (signal/exception and location). */
size_t exmbo_crash_write_report(char *out, size_t size, const char *header,
                                const char *const *frames, unsigned count) {
    return write_frames(out, size, header, frames, count);
}

/* A stored name must be one printable ASCII token: a newline would inject a fake log line, and a
 * path, URI or user@host must not reach the crash log in any form. Control and non-ASCII bytes
 * become '_'. A backslash, '/' or '@' ends the name. A colon ends it only in a drive/URI form
 * (`[A-Za-z]:[\\/]` or `://`, so C:\Users\Alice becomes "C" and https://host becomes "https");
 * any other colon is role punctuation and becomes '_' (shadPS4:GpuSched stays "shadPS4_GpuSched"). */
static int ascii_alpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static void sanitize_thread_name(char *text) {
    for (size_t i = 0; text[i] != '\0'; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '/' || c == '@') {
            text[i] = '\0';
            return;
        }
        if (c == ':') {
            const int drive = i > 0 && ascii_alpha(text[i - 1]) &&
                              (text[i + 1] == '\\' || text[i + 1] == '/');
            const int uri = text[i + 1] == '/' && text[i + 2] == '/';
            if (drive || uri) {
                text[i] = '\0';
                return;
            }
            text[i] = '_';
            continue;
        }
        if (c < 0x20 || c > 0x7e) text[i] = '_';
    }
}

void exmbo_crash_set_thread_name(const char *name) {
    size_t count = 0;
    if (name != NULL) {
        while (name[count] != '\0' && count + 1 < sizeof(crash_thread_name)) {
            crash_thread_name[count] = name[count];
            ++count;
        }
    }
    crash_thread_name[count] = '\0';
    sanitize_thread_name(crash_thread_name);
    crash_thread_name_set = 1;
}

const char *exmbo_crash_get_thread_name(void) {
    if (crash_thread_name_set) return crash_thread_name;
#ifndef _WIN32
    /* PR_GET_NAME is a syscall: safe in a signal handler, and it names threads the runtime did
     * not create through its own helper (SDL, the driver). */
    if (prctl(PR_GET_NAME, crash_thread_name) == 0) {
        sanitize_thread_name(crash_thread_name);
        crash_thread_name_set = 1;
        return crash_thread_name;
    }
#endif
    return "";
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

/* Only write() (or WriteFile) here: every byte is already formatted and no libc formatting or
 * allocation is used. */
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

void exmbo_crash_write_text(const char *text) {
    if (text != NULL) write_all(text, text_length(text));
}

static void emit(const char *header, const char *const *frames, unsigned count) {
    char report[CRASH_REPORT_BYTES];
    size_t length = exmbo_crash_write_report(report, sizeof(report), header, frames, count);
    write_all(report, length);
}

void exmbo_crash_report_frames(const char *header, const char *const *frames, unsigned count) {
    emit(header, frames, count);
}

void exmbo_crash_report(const char *kind) {
#ifdef _WIN32
    if (InterlockedExchange((volatile LONG *)&reported, 1) != 0) return;
#else
    if (__atomic_exchange_n(&reported, 1u, __ATOMIC_ACQ_REL) != 0) return;
#endif
    const char *type = kind != NULL && kind[0] != '\0' ? kind : "unknown crash";
    char header[CRASH_REPORT_BYTES];
    Text text = {header, sizeof(header), 0};
    text_string(&text, "Crash: ");
    text_string(&text, type);
    text_string(&text, " (thread ");
    text_decimal(&text, current_thread_id());
    const char *name = exmbo_crash_get_thread_name();
    if (name != NULL && name[0] != '\0') {
        text_string(&text, " [");
        text_string(&text, name);
        text_char(&text, ']');
    }
    text_string(&text, ")\n");
    text_finish(&text);
    emit(header, NULL, 0);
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
