// SPDX-License-Identifier: GPL-2.0-or-later
// std::terminate is a crash without a fault: no signal, no exception record, just an exit. The
// handler names the uncaught exception and hands the type to crash_handler.c, which the launcher
// copies into last_crash.log on the next crash dialog. The exception text is redacted first: it
// often contains a home folder, and last_crash.log may be attached to a public bug report.

#include "crash_handler.h"

#include <cstdio>
#include <cstdlib>
#include <exception>

namespace {

void on_terminate() {
    const char *what = nullptr;
    if (std::current_exception()) {
        try {
            std::rethrow_exception(std::current_exception());
        } catch (const std::exception &error) {
            what = error.what();
        } catch (...) {
            what = "non-standard exception";
        }
    }
    char redacted[512];
    exmbo_crash_redact(redacted, sizeof(redacted), what != nullptr ? what : "");
    char kind[640];
    if (redacted[0] != '\0') {
        std::snprintf(kind, sizeof(kind), "std::terminate (uncaught exception: %s)", redacted);
    } else {
        std::snprintf(kind, sizeof(kind), "std::terminate (uncaught exception)");
    }
    exmbo_crash_report(kind);
    // _Exit, not abort: abort would raise SIGABRT and the abort handler would report a second
    // time.
    std::_Exit(3);
}

} // namespace

extern "C" void exmbo_install_terminate_handler(void) {
    std::set_terminate(on_terminate);
}
