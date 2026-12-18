// SPDX-License-Identifier: GPL-2.0-or-later
//
// Gates and rate limits for reconnecting to shadNet, and for reporting a request that keeps being
// refused, kept clock-free so they can be unit-tested without the emulator.
//
// Two things went wrong in the 2026-12-09 session: the reconnect worker started a new connection
// while teardown had already begun, and a title that kept calling into NP during the reconnect was
// answered with one error line per call (83 "invalid reqId 0" lines in one second, plus one per
// matching2 request). Both are ordinary events during a reconnect; neither deserves an error line
// per call.
#pragma once

#include <cstdint>

namespace Libraries::Np::RetryPolicy {

// A reconnect may only start while the session layer is running and shutdown has *not* begun. The
// worker's own loop condition is not enough: the stop and shutdown flags are set in a different
// order, so a pass that started before the stop can still reach the reconnect step.
constexpr bool MayReconnect(bool shadnet_enabled, bool worker_running, bool shutdown_started) {
    return shadnet_enabled && worker_running && !shutdown_started;
}

// At most one diagnostic line per `interval_ms`; every call inside the window only bumps the
// suppressed count, and the next report says how many calls were folded into it.
struct ReportWindow {
    std::int64_t last_ms = 0;
    std::uint32_t suppressed = 0;
};

struct ReportDecision {
    bool report = false;    // emit a line now
    std::uint32_t count = 0; // calls covered by this line (including itself)
};

constexpr ReportDecision Note(ReportWindow& window, std::int64_t now_ms,
                              std::int64_t interval_ms = 1'000) {
    // A clock that jumped backwards must not silence the diagnostic forever.
    if (window.last_ms == 0 || now_ms < window.last_ms || now_ms - window.last_ms >= interval_ms) {
        const ReportDecision decision{true, window.suppressed + 1};
        window.last_ms = now_ms;
        window.suppressed = 0;
        return decision;
    }
    ++window.suppressed;
    return ReportDecision{};
}

} // namespace Libraries::Np::RetryPolicy
