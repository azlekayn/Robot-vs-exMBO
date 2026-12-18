// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the connection-class arithmetic (p2p_connection_class.h): the summary the
// smart-delay controller reads before a battle. Header-only, no clock, no sockets.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "p2p_connection_class.h"

namespace {

using namespace P2PConnectionClass;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

std::vector<std::uint32_t> Repeat(std::uint32_t value, std::size_t n) {
    return std::vector<std::uint32_t>(n, value);
}

} // namespace

int main() {
    // 1. no samples: not usable, the controller keeps its floor.
    {
        const Result r = Compute({}, 0, 0, false);
        Check(!r.valid, "empty: invalid");
        Check(r.suggested_frames == 4, "empty: floor 4");
    }

    // 2. a LAN: 1 ms RTT, no jitter, no loss -> 4 frames and the LAN flag.
    {
        const Result r = Compute(Repeat(1000, 16), 0, 0, false);
        Check(r.valid && r.lan, "lan: valid and LAN-class");
        Check(r.rtt_p95_us == 1000 && r.lateness_p95_us == 0, "lan: p95 1 ms, lateness 0");
        Check(r.suggested_frames == 4, "lan: never raises");
    }

    // 3. a WAN with jitter: 60..80 ms around a 200 ms p95 link -> one-way ~100 ms + lateness.
    {
        std::vector<std::uint32_t> s;
        for (int i = 0; i < 20; ++i) {
            s.push_back(static_cast<std::uint32_t>(180000 + (i % 5) * 5000)); // 180..200 ms
        }
        const Result r = Compute(s, 0, 0, false);
        Check(r.valid && !r.lan, "wan: valid, not LAN");
        Check(r.rtt_p95_us == 200000, "wan: p95 is the top of the sample set");
        Check(r.lateness_p95_us == 20000, "wan: lateness is p95(rtt - min)");
        // ceil((200/2 + 20) ms / 16.667 ms) = ceil(7.2) = 8
        Check(r.suggested_frames == 8, "wan: 8 frames for 200 ms + 20 ms jitter");
    }

    // 4. loss in the last 5 s adds the margin.
    {
        // 200 ms link: 6 frames; the loss margin is added before the floor/clamp.
        const Result plain = Compute(Repeat(200000, 16), 0, 0, false);
        const Result lossy = Compute(Repeat(200000, 16), 10000, 500, true); // 5 %
        Check(lossy.loss_known && lossy.loss_permille_5s == 50, "loss: 5 % is 50 permille");
        Check(!lossy.lan, "loss: a lossy link is not LAN-class");
        Check(lossy.suggested_frames == plain.suggested_frames + 2, "loss: +2 frames of margin");
    }

    // 5. loss_known = false must not invent a loss figure.
    {
        const Result r = Compute(Repeat(100000, 16), 10000, 500, false);
        Check(!r.loss_known && r.loss_permille_5s == 0, "loss unknown: reported as unknown");
    }

    // 6. an outage sample is capped, and it does set the percentile bound.
    {
        std::vector<std::uint32_t> s = Repeat(10000, 19);
        s.push_back(500000); // one 500 ms outage
        const Result r = Compute(s, 0, 0, false);
        // One outlier in twenty is not the 95th percentile: p95 stays at the quiet value, which
        // is the point (a lone outage must not drag the class); the sample itself is capped.
        Check(r.rtt_p95_us == 10000, "outage: p95 ignores a lone outlier");
        Check(r.suggested_frames == 4, "outage: a lone outage does not raise the target");
    }

    // 7. percentile ranks are nearest-rank, not interpolated.
    {
        std::vector<std::uint32_t> s;
        for (int i = 0; i < 20; ++i) {
            s.push_back(static_cast<std::uint32_t>(i + 1));
        }
        std::sort(s.begin(), s.end());
        Check(Percentile(s, 50) == 10, "p50 of 1..20 is 10");
        Check(Percentile(s, 95) == 19, "p95 of 1..20 is 19");
        Check(Percentile(s, 100) == 20, "p100 is the maximum");
        Check(Percentile({}, 95) == 0, "empty percentile is 0");
    }

    // 8. the floor and the ceiling always hold.
    {
        const Result tiny = Compute(Repeat(1, 16), 0, 0, false);
        Check(tiny.suggested_frames >= 4, "clamp: never below the floor");
        const Result huge = Compute(Repeat(900000, 16), 100, 100, true);
        Check(huge.suggested_frames <= 20, "clamp: never above the ceiling");
        Check(huge.rtt_p95_us == 300000, "clamp: an RTT sample above the outage bound is capped");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
