// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the per-seat wait attribution arithmetic (p2p_input_wait.h): episodes, closed and
// open time, and the per-report deltas net-diag emits. Header-only, no clock, no sockets.

#include <cstdint>
#include <cstdio>
#include <string>

#include "p2p_input_wait.h"

namespace {

using namespace P2PInputWait;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

} // namespace

int main() {
    // 1. a gap that opens and closes is one episode with its duration, and the first report
    //    carries it once.
    {
        Slot s;
        Update(s, true, 1000);
        Update(s, true, 1030);
        Update(s, false, 1050);
        Check(s.episodes == 1 && s.total_ms == 50, "one closed episode, 50 ms");
        Check(Pending(s), "a closed episode is pending a report");
        const Delta d = Take(s, 1100);
        Check(d.episodes == 1 && d.wait_ms == 50 && d.waiting_ms == 0 && !d.open,
              "the report carries the episode");
        const Delta again = Take(s, 1200);
        Check(again.episodes == 0 && again.wait_ms == 0, "a second report carries nothing");
    }

    // 2. a still-open gap is reported as waiting_ms, not as a finished episode, and its age grows.
    {
        Slot s;
        Update(s, true, 100);
        Check(Pending(s), "an open gap is pending");
        const Delta d1 = Take(s, 400);
        Check(d1.episodes == 0 && d1.wait_ms == 0 && d1.open && d1.waiting_ms == 300,
              "open gap: waiting, 300 ms");
        const Delta d2 = Take(s, 900);
        Check(d2.open && d2.waiting_ms == 800, "open gap keeps growing");
        Update(s, false, 1000);
        const Delta d3 = Take(s, 1000);
        Check(d3.episodes == 1 && d3.wait_ms == 900 && !d3.open,
              "when it closes the episode is counted once, 900 ms");
    }

    // 3. repeated same-state observations do not multiply episodes or time.
    {
        Slot s;
        for (int i = 0; i < 10; ++i) {
            Update(s, true, 0);
        }
        for (int i = 0; i < 10; ++i) {
            Update(s, false, 20);
        }
        Check(s.episodes == 1 && s.total_ms == 20, "idempotent within a state");
        const Delta d = Take(s, 20);
        Check(d.episodes == 1 && d.wait_ms == 20, "one report for ten observations");
    }

    // 4. a zero-length gap (open and closed at the same millisecond) still counts as an episode.
    {
        Slot s;
        Update(s, true, 5);
        Update(s, false, 5);
        Check(s.episodes == 1 && s.total_ms == 0, "zero-length episode counts, zero time");
    }

    // 5. a slot that was never waiting reports nothing.
    {
        Slot s;
        Update(s, false, 10);
        Check(!Pending(s), "never waiting: nothing pending");
        const Delta d = Take(s, 10);
        Check(d.episodes == 0 && d.wait_ms == 0 && !d.open, "never waiting: empty report");
    }

    // 6. many episodes accumulate, and each report carries only its own share.
    {
        Slot s;
        std::uint64_t t = 0;
        for (int i = 0; i < 5; ++i) {
            Update(s, true, t);
            Update(s, false, t + 10);
            t += 100;
        }
        Check(s.episodes == 5 && s.total_ms == 50, "five episodes, 50 ms total");
        const Delta first = Take(s, t);
        Check(first.episodes == 5 && first.wait_ms == 50, "first report carries all five");
        Update(s, true, t);
        Update(s, false, t + 7);
        const Delta second = Take(s, t + 10);
        Check(second.episodes == 1 && second.wait_ms == 7, "second report carries only the new one");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
