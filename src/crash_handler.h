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

/* Writes `Crash: <kind> (thread <id>)` for `kind` (e.g. "std::terminate (uncaught exception)")
 * with write() only. A second reporter returns instead of waiting, so a stuck first reporter
 * cannot make the dying process hang. */
void exmbo_crash_report(const char *kind);

/* The pure formatting half, for the unit test. `frames` are already resolved strings. Returns
 * the number of bytes the full text needs (like snprintf), and NUL-terminates when size > 0.
 * Not used from the signal path. */
size_t exmbo_crash_write(char *out, size_t size, const char *kind, unsigned long thread,
                         const char *const *frames, unsigned count);

/* `in` with home-folder prefixes turned into `~`: the Linux home root plus `<name>`, `/Users/<name>` and
 * `C:\Users\<name>`. A truncated result ends in "...". Used on an exception's what() before it
 * can reach last_run.log / last_crash.log. */
size_t exmbo_crash_redact(char *out, size_t size, const char *in);

#ifdef __cplusplus
}
#endif
