// SPDX-License-Identifier: GPL-2.0-or-later
// Gates for reconnecting to shadNet and for repeating a refusal diagnostic, without the emulator.
//
// 2026-12-09: the reconnect worker started a connection while teardown had begun, and a title
// that kept calling into NP during the reconnect turned one session drop into 83 error lines in
// one second. These pin the two rules that fix it, including the clock edges.
#include <cstdint>
#include <cstdio>

#include "np_retry_policy.h"

int main() {
    using namespace Libraries::Np::RetryPolicy;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // A reconnect needs shadNet enabled, the worker running, and shutdown not started.
    check(MayReconnect(true, true, false), "reconnect while running");
    check(!MayReconnect(false, true, false), "no reconnect with shadNet disabled");
    check(!MayReconnect(true, false, false), "no reconnect after the worker stopped");
    check(!MayReconnect(true, true, true), "no reconnect once shutdown has begun");
    check(!MayReconnect(true, false, true), "no reconnect after both flags are set");

    // One report per window; every folded call is counted and reported with the next line.
    {
        ReportWindow window;
        const auto first = Note(window, 10'000);
        check(first.report && first.count == 1, "first refusal is reported");
        check(!Note(window, 10'100).report, "a second refusal inside 1 s is folded");
        check(!Note(window, 10'200).report, "a third refusal inside 1 s is folded");
        const auto next = Note(window, 11'000);
        check(next.report && next.count == 3, "the next window reports the folded count");
        check(!Note(window, 11'999).report, "the new window starts over");
        check(Note(window, 12'000).report, "a full second reports again");
    }

    // A storm of 83 calls in one second becomes two lines (the first and the one after it), and
    // the suppressed count is folded into the first line of the next second.
    {
        ReportWindow window;
        int reported = 0;
        std::uint32_t covered = 0;
        for (int i = 0; i < 83; ++i) {
            const auto decision = Note(window, 20'000 + i);
            if (decision.report) {
                ++reported;
                covered += decision.count;
            }
        }
        check(reported == 1, "83 calls inside one second produce one line");
        const auto after = Note(window, 21'000);
        check(after.report && after.count == 83, "the folded count is reported once");
        covered += after.count;
        check(covered == 84, "every call is accounted for");
    }

    // A clock that jumps backwards must not silence the diagnostic.
    {
        ReportWindow window;
        check(Note(window, 30'000).report, "reports before the clock jump");
        check(Note(window, 1'000).report, "a backwards clock reports instead of wedging");
        check(!Note(window, 1'500).report, "and then rate-limits normally");
    }

    // The signaling-resolve timeout uses a 30 s window: 49 timeouts in one session (2026-12-09)
    // become two lines, one of them with the folded count.
    {
        ReportWindow window;
        int lines = 0;
        std::uint32_t covered = 0;
        for (int i = 0; i < 49; ++i) {
            const auto decision = Note(window, 40'000 + i * 100, 30'000);
            if (decision.report) {
                ++lines;
                covered += decision.count;
            }
        }
        check(lines == 1, "49 timeouts inside 30 s produce one line");
        const auto after = Note(window, 70'000, 30'000);
        check(after.report && covered + after.count == 50, "every timeout is accounted for");
    }

    if (failures == 0) {
        std::printf("np retry policy: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
