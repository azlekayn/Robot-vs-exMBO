/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Short reports for exits that are crashes but not faults: std::terminate, abort and (on
 * Windows) stack overflow. The format is the one the launcher keeps in last_crash.log: the type
 * and the thread. The SIGABRT path only writes preformatted ASCII with write(); it never calls
 * backtrace, dladdr or stdio, because those are not async-signal-safe. */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the abort/SIGABRT handler. Idempotent; called once from main(). */
void exmbo_crash_install(void);

/* Installs a std::set_terminate handler (implemented in crash_handler_cpp.cpp). */
void exmbo_install_terminate_handler(void);

/* Windows: commits a small stack guarantee for this thread so the vectored handler can run on a
 * stack overflow. A no-op elsewhere; call it on every thread the runtime creates. */
void exmbo_crash_thread_guard(void);

/* Writes `Crash: <kind> (thread <id> [<name>])` for `kind` (e.g. "std::terminate (uncaught
 * exception)") with write() only. A second reporter returns instead of waiting, so a stuck first
 * reporter cannot make the dying process hang. */
void exmbo_crash_report(const char *kind);

/* A fault report whose first line the caller already formatted (signal or exception code, the
 * faulting address and the host module+offset; `header` should end in '\n'). The frames are
 * resolved strings. Only copies and write(): safe in a signal handler and in a Windows vectored
 * exception handler (no allocation, no stdio lock). */
void exmbo_crash_report_frames(const char *header, const char *const *frames, unsigned count);

/* Raw write for the extra lines of a fault report (registers, guest writes). */
void exmbo_crash_write_text(const char *text);

/* The name of the calling thread for a report. `exmbo_crash_set_thread_name` fills a thread-local
 * buffer at naming time (the runtime, the GPU threads and `Common::SetCurrentThreadName` call
 * it); on Linux the getter falls back to prctl(PR_GET_NAME), a syscall. The getter only reads the
 * pre-filled buffer (or that syscall): no allocation, safe in a signal handler. Names are stored
 * sanitized (one printable ASCII token; a path separator/colon/'@' ends the name). */
void exmbo_crash_set_thread_name(const char *name);
const char *exmbo_crash_get_thread_name(void);

/* The pure formatting half, for the unit test. `frames` are already resolved strings. Returns
 * the number of bytes written before the terminator, and NUL-terminates when size > 0.
 * Not used from the signal path. */
size_t exmbo_crash_write(char *out, size_t size, const char *kind, unsigned long thread,
                         const char *const *frames, unsigned count);

/* `exmbo_crash_write` for a caller-formatted header (see `exmbo_crash_report_frames`). */
size_t exmbo_crash_write_report(char *out, size_t size, const char *header,
                                const char *const *frames, unsigned count);

/* `in` with home-folder prefixes turned into `~`: the Linux home root plus `<name>`, `/Users/<name>` and
 * `C:\Users\<name>`. A truncated result ends in "...". Used on an exception's what() before it
 * can reach last_run.log / last_crash.log. */
size_t exmbo_crash_redact(char *out, size_t size, const char *in);

#ifdef __cplusplus
}
#endif
