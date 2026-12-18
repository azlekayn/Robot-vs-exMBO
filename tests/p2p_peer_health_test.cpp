// Unit test for the bounded relay-health table rules (net-5, N5-1/N5-3).
//
// The table is filled from relay headers, so an attacker can choose up to 64 dst_member values.
// Refusing new entries then silenced the real peers' stats for the whole session; the table must
// evict its least recently active entry instead. Emission must also fire for a peer whose input
// window advanced without any drop, which is exactly the "did peer X send frame N" case.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "p2p_peer_health.h"

namespace {

struct Entry {
    std::uint16_t member = 0;
    std::chrono::steady_clock::time_point last_activity;
};

int failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

} // namespace

int main() {
    using Clock = std::chrono::steady_clock;

    // Eviction order: the least recently active entry is reused, never a newer one.
    std::vector<Entry> entries(3);
    entries[0].member = 10;
    entries[0].last_activity = Clock::time_point{} + std::chrono::seconds(30);
    entries[1].member = 20;
    entries[1].last_activity = Clock::time_point{} + std::chrono::seconds(10); // oldest
    entries[2].member = 30;
    entries[2].last_activity = Clock::time_point{} + std::chrono::seconds(20);

    Check(P2PHealth::OldestIndex(entries) == 1, "the least recently active peer is evicted first");

    entries[1].last_activity = Clock::time_point{} + std::chrono::seconds(40);
    Check(P2PHealth::OldestIndex(entries) == 2, "a refreshed peer is no longer the victim");

    std::vector<Entry> single(1);
    Check(P2PHealth::OldestIndex(single) == 0, "a single entry is its own oldest");

    // Every kind of change is reportable; none of them leaves the peer silent.
    Check(P2PHealth::ShouldEmit(0, 0, 0, 0, false) == false,
          "an idle peer with no changes does not report");
    Check(P2PHealth::ShouldEmit(1, 0, 0, 0, false), "a drop reports");
    Check(P2PHealth::ShouldEmit(0, 1, 0, 0, false), "a queue refusal reports");
    Check(P2PHealth::ShouldEmit(0, 0, 1, 0, false), "a missing route reports");
    Check(P2PHealth::ShouldEmit(0, 0, 0, 1, false), "a non-input datagram reports");
    Check(P2PHealth::ShouldEmit(0, 0, 0, 0, true),
          "input-window progress reports without any drop");

    if (failures != 0) {
        std::printf("%d relay-health check(s) failed\n", failures);
        return 1;
    }
    std::printf("p2p peer-health test: ok\n");
    return 0;
}
