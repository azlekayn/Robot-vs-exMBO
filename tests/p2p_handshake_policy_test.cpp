// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for the matching2 handshake pacing rule. The playtest of 2026-12-06 showed a pair
// that never completes keeping the game in "synchronizing" forever (the expiry compared the last
// send, which every retry refreshed) and an "unresolved endpoint" warning repeating 4x faster
// than the 350 ms retry cadence.
#include <cstdint>
#include <cstdio>

#include "p2p_handshake_policy.h"

int main() {
    using namespace P2PHandshakePolicy;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // Not in a handshake: never retry, never expire, whatever the clocks say.
    check(Decide(PeerState::kInactive, true, 60'000, 0, 0) == Action::kIdle, "inactive is idle");
    check(Decide(PeerState::kActive, true, 60'000, 0, 0) == Action::kIdle, "active is idle");
    check(Decide(PeerState::kPending, false, 60'000, 0, 0) == Action::kIdle,
          "pending but never started is idle");

    // The first attempt happens immediately, then on the 350 ms cadence.
    check(Decide(PeerState::kPending, true, 1000, 1000, 0) == Action::kRetry, "first attempt");
    check(Decide(PeerState::kPending, true, 1000 + 349, 1000, 1000) == Action::kIdle,
          "retry waits 350 ms");
    check(Decide(PeerState::kPending, true, 1000 + 350, 1000, 1000) == Action::kRetry,
          "retry at 350 ms");
    // A retry at loop speed (5 ms) must not happen even when the resolve never succeeds.
    check(Decide(PeerState::kPending, true, 1000 + 5, 1000, 1000) == Action::kIdle,
          "no loop-speed retry");

    // The expiry is anchored on the fixed start, not on the last attempt: even if the retries
    // keep succeeding (a one-way pair we can send to), the pair still dies at 10 s. Walk the
    // retry cadence with a fresh last_attempt at every step and confirm nothing expires early.
    const std::int64_t started = 5'000;
    bool expired_early = false;
    for (std::int64_t now = started; now < started + kTimeoutMs; now += kRetryMs) {
        if (Decide(PeerState::kPending, true, now, started, now) == Action::kExpire) {
            expired_early = true;
            break;
        }
    }
    check(!expired_early, "one-way pair does not expire before the budget");
    check(Decide(PeerState::kPending, true, started + kTimeoutMs, started,
                 started + kTimeoutMs - 1) == Action::kExpire,
          "one-way pair expires at the budget despite a fresh attempt");
    check(Decide(PeerState::kPending, true, started + kTimeoutMs - 1, started, started) ==
              Action::kRetry,
          "no expiry one millisecond early");
    check(Decide(PeerState::kPending, true, started + kTimeoutMs, started, started) ==
              Action::kExpire,
          "expiry exactly at the budget");

    // A peer that is not actually in a handshake (started_ms unset) must not expire.
    check(Decide(PeerState::kPending, true, 10'000'000, 0, 0) == Action::kRetry,
          "unset start never expires");

    // The blocking resolve request is attempted at most once a second.
    check(MayResolve(1000, 0), "first resolve allowed");
    check(!MayResolve(1000 + 999, 1000), "resolve waits 1 s");
    check(MayResolve(1000 + 1000, 1000), "resolve at 1 s");
    check(!MayResolve(1000 + 350, 1000), "a 350 ms retry does not re-ask the server");

    // An advertised IP with no port still gives one safe candidate: the standard P2P port.
    check(UseStandardPortCandidate(0xC0A80105, 0), "IPv4 address with port 0 gets a candidate");
    check(!UseStandardPortCandidate(0xC0A80105, 3658), "a known port is not a candidate");
    check(!UseStandardPortCandidate(0, 0), "no IP, no candidate");
    check(!UseStandardPortCandidate(0, 3658), "no IP, no candidate (port set)");

    // The warning is reported once, then at most every 5 s.
    check(ShouldLogUnresolved(1000, 0, false), "first unresolved warning logged");
    check(!ShouldLogUnresolved(1000 + 4'999, 1000, true), "second warning throttled");
    check(ShouldLogUnresolved(1000 + 5'000, 1000, true), "warning at 5 s");
    check(!ShouldLogUnresolved(1000 + 350, 1000, true), "a 350 ms retry does not log");

    // A same-room re-sync keeps an endpoint learned from the peer's own handshake; a new room,
    // or a peer that never learned one, takes the server's endpoint.
    check(KeepLearnedPeer(true, true), "same room keeps a learned endpoint");
    check(!KeepLearnedPeer(true, false), "same room refreshes an unlearned peer");
    check(!KeepLearnedPeer(false, true), "a different room replaces a learned endpoint");

    struct SimPeer {
        unsigned addr;
        unsigned short port;
        bool learned;
    };
    const auto apply_server = [](bool same_room, SimPeer& peer, unsigned int server_addr,
                                 unsigned short server_port) {
        if (!KeepLearnedPeer(same_room, peer.learned)) {
            peer.addr = server_addr;
            peer.port = server_port;
        }
    };
    {
        SimPeer learned{0xC0000203, 41000, true};
        apply_server(true, learned, 0xC0000203, 3658);
        check(learned.port == 41000, "re-sync does not overwrite the learned port");
        SimPeer unlearned{0xC0000203, 3658, false};
        apply_server(true, unlearned, 0xC0000203, 41000);
        check(unlearned.port == 41000, "unlearned peer takes the server port");
        SimPeer new_room{0xC0000203, 41000, true};
        apply_server(false, new_room, 0xC0000204, 3658);
        check(new_room.addr == 0xC0000204 && new_room.port == 3658,
              "a different room replaces the endpoint");
    }

    if (failures == 0) {
        std::printf("p2p handshake policy: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
