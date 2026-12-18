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

    // A port-0 (or address-0) endpoint is never usable: it is the matching server's "not known
    // yet", not a destination. Arming the game or the transport with it produced the 2026-12-07
    // sys_sendto 65 storm.
    check(!UsableEndpoint(0xC0000203, 0), "address with port 0 is not an endpoint");
    check(!UsableEndpoint(0, 3658), "port with no address is not an endpoint");
    check(!UsableEndpoint(0, 0), "0:0 is not an endpoint");
    check(UsableEndpoint(0xC0000203, 3658), "a complete endpoint is usable");

    // An endpoint is cached per room; one from another room/session is never reused on rejoin.
    check(EndpointFromThisRoom(7, 7), "an endpoint stamped with this room is reusable");
    check(!EndpointFromThisRoom(6, 7), "an endpoint from another room is not reused");
    check(!EndpointFromThisRoom(0, 7), "no stamp means no cached endpoint");
    check(!EndpointFromThisRoom(7, 0), "no room means no reusable endpoint");

    // A cached endpoint is usable for dialling only when complete and from this room. The resolve
    // path and its last-resort fallback use this, not UsableEndpoint alone (review finding 3).
    check(UsableCachedEndpoint(0xC0000203, 3658, 7, 7), "same-room complete endpoint is usable");
    check(!UsableCachedEndpoint(0xC0000203, 0, 7, 7), "port 0 is not a usable cached endpoint");
    check(!UsableCachedEndpoint(0xC0000203, 3658, 6, 7),
          "another room's cached endpoint is not usable");
    check(!UsableCachedEndpoint(0xC0000203, 3658, 0, 7), "an unstamped endpoint is not usable");

    // A resolved endpoint must not overwrite one learned from an inbound Offer while the server
    // request was in flight (review finding 6).
    check(ShouldAdoptResolvedEndpoint(false, 0xC0000204, 3658),
          "an unlearned peer takes the resolved endpoint");
    check(!ShouldAdoptResolvedEndpoint(true, 0xC0000204, 3658),
          "a learned endpoint wins over the resolved copy");
    check(!ShouldAdoptResolvedEndpoint(false, 0xC0000204, 0),
          "a port-0 resolve is not adopted");

    // A pushed endpoint change redirects both keys a game may hold: the observed endpoint and the
    // previously advertised one, including a previously advertised (addr, 0) key (review v2-5).
    {
        PeerRedirectKey keys[2]{};
        int n = PeerRedirectKeys(0xC0000203, 40000, 0xC0000203, 3658, 0xC0000203, 41000, keys);
        check(n == 2, "both old keys are redirected");
        check(keys[0].port == 40000 && keys[1].port == 3658, "observed and advertised keys kept");
        n = PeerRedirectKeys(0xC0000203, 41000, 0xC0000203, 3658, 0xC0000203, 41000, keys);
        check(n == 1 && keys[0].port == 3658, "a key equal to the new endpoint is skipped");
        n = PeerRedirectKeys(0xC0000203, 40000, 0xC0000203, 40000, 0xC0000203, 41000, keys);
        check(n == 1, "duplicate old keys are collapsed");
        n = PeerRedirectKeys(0xC0000203, 0, 0xC0000203, 3658, 0xC0000203, 41000, keys);
        check(n == 2, "an old (addr, 0) key is redirected together with the advertised port");
        check(keys[0].port == 0 && keys[1].port == 3658, "the port-0 key keeps its zero port");
        n = PeerRedirectKeys(0xC0000203, 0, 0, 0, 0xC0000203, 41000, keys);
        check(n == 1 && keys[0].port == 0, "a lone old (addr, 0) key is redirected");
        n = PeerRedirectKeys(0, 0, 0, 0, 0xC0000203, 41000, keys);
        check(n == 0, "an all-zero old key is not redirected");
    }

    // A complete member copy is a shortcut on a non-fresh attempt only; a fresh attempt must ask
    // the server first and use the copy only as the fallback (review v2-4).
    check(MemberEndpointShortcut(false, false, true),
          "a non-fresh attempt may use a complete member copy");
    check(!MemberEndpointShortcut(true, false, true),
          "a fresh attempt must not shortcut the member copy");
    check(!MemberEndpointShortcut(false, true, true),
          "a cached endpoint wins over the member copy");
    check(!MemberEndpointShortcut(false, false, false), "an incomplete member copy is not used");

    // A fresh attempt re-asks the server even when an endpoint is cached, but not faster than
    // the resolve back-off; a non-fresh attempt with a cached endpoint does not touch it.
    check(ShouldRefreshEndpoint(true, true, 5000, 0),
          "a fresh attempt refreshes a cached endpoint");
    check(!ShouldRefreshEndpoint(false, true, 5000, 0),
          "a retry does not re-ask for an endpoint it already has");
    check(!ShouldRefreshEndpoint(true, true, 5000 + 999, 5000),
          "refresh waits 1 s like any resolve");
    check(ShouldRefreshEndpoint(false, false, 5000 + 1000, 5000),
          "an unresolved member is retried on the normal back-off");
    check(!ShouldRefreshEndpoint(true, false, 5000 + 999, 5000),
          "an unresolved refresh also waits for the back-off");

    // A client member-cache endpoint is a server snapshot with a receipt time; a stale complete
    // copy is not dialled or handed to the game (review v3-2).
    check(MemberEndpointFresh(10'000, 10'000), "a just-received member endpoint is fresh");
    check(MemberEndpointFresh(10'000, 10'000 + kMemberEndpointFreshMs),
          "a member endpoint is fresh at the boundary");
    check(!MemberEndpointFresh(10'000, 10'000 + kMemberEndpointFreshMs + 1),
          "a stale member endpoint is not fresh");
    check(!MemberEndpointFresh(0, 10'000), "an unstamped member endpoint is not fresh");
    check(!MemberEndpointFresh(10'000, 9'999), "a future receipt stamp is not fresh");

    // A live link or recent peer traffic confirms a server-derived endpoint without a new
    // 0x1107; only a copy with no evidence at all is held out (review v4-2).
    {
        const std::int64_t now = 40'000;
        const std::int64_t stale = now - kMemberEndpointFreshMs - 10'000;
        check(PeerEndpointFresh(false, false, now, now, now),
              "a fresh member snapshot keeps a server-derived endpoint visible");
        check(PeerEndpointFresh(false, true, stale, 0, now),
              "a live relay link keeps a stale member snapshot visible after 30 s");
        check(PeerEndpointFresh(false, false, stale, now, now),
              "recent peer traffic keeps a stale member snapshot visible");
        check(PeerEndpointFresh(true, false, stale, 0, now),
              "a learned endpoint is always visible");
        check(!PeerEndpointFresh(false, false, stale, 0, now),
              "an unconfirmed stale endpoint is held out");
        check(!PeerEndpointFresh(false, false, 0, 0, now),
              "an unstamped server endpoint with no evidence is held out");
    }

    // A "not addressable" answer clears the server's copy, but an endpoint the peer itself sent
    // from while the request was in flight survives (review v4-2).
    check(ShouldClearPeerEndpointOnNotAddressable(false),
          "not-addressable clears a server-derived peer endpoint");
    check(!ShouldClearPeerEndpointOnNotAddressable(true),
          "not-addressable keeps a learned in-flight Offer endpoint");

    // A member that is still in the room but not linked re-resolves before the 20 s window
    // closes, at most once per refresh window (review v4-2).
    {
        const std::int64_t now = 100'000;
        check(!ShouldRefreshMemberEndpoint(now, now - 1'000, 0, false),
              "a fresh member stamp is not refreshed");
        check(ShouldRefreshMemberEndpoint(now, now - kMemberEndpointRefreshMs, 0, false),
              "a member stamp at the refresh point is re-resolved");
        check(!ShouldRefreshMemberEndpoint(now, now - kMemberEndpointRefreshMs, now - 5'000, false),
              "a recent refresh suppresses another resolve");
        check(ShouldRefreshMemberEndpoint(now, now - kMemberEndpointRefreshMs,
                                          now - kMemberEndpointRefreshMs, false),
              "the next refresh happens one window later");
        check(!ShouldRefreshMemberEndpoint(now, now - 60'000, 0, true),
              "a linked member is never refreshed");
        check(!ShouldRefreshMemberEndpoint(now, 0, 0, false),
              "a member with no endpoint is left to the handshake retry");
    }

    // The fresh server answer wins over the member copy; the fallback runs only after a failed
    // or skipped refresh and only with the post-refresh cache still empty (review v3-1).
    check(!ShouldUseMemberFallback(true, false, true),
          "a successful server answer suppresses the member fallback");
    check(!ShouldUseMemberFallback(true, false, true),
          "a not-addressable server answer also suppresses the fallback");
    check(ShouldUseMemberFallback(false, false, true),
          "a failed refresh falls back to a fresh member copy");
    check(!ShouldUseMemberFallback(false, true, true),
          "a post-refresh cached endpoint wins over the member copy");
    check(!ShouldUseMemberFallback(false, false, false),
          "an incomplete member copy is not a fallback");
    check(ShouldReturnResolvedEndpoint(true, false, false),
          "a successful server answer is returned");
    check(!ShouldReturnResolvedEndpoint(true, true, true),
          "a not-addressable answer is not overridden by a cached endpoint");
    check(ShouldReturnResolvedEndpoint(false, false, true),
          "a failed refresh may return the cached endpoint");
    check(!ShouldReturnResolvedEndpoint(false, false, false),
          "a failed refresh with no cache returns no endpoint");

    // The 0x1107 restart queue is throttled to one per member per second.
    check(ShouldQueueHandshakeRestart(10'000, 0), "the first restart is queued");
    check(!ShouldQueueHandshakeRestart(10'999, 10'000), "a restart inside 1 s is throttled");
    check(ShouldQueueHandshakeRestart(11'000, 10'000), "a restart at 1 s is queued");
    check(ShouldQueueHandshakeRestart(9'000, 10'000),
          "a backwards clock does not wedge the queue");

    // Our own UDP endpoint: nothing to do outside a room or once the server published one.
    check(!AdviseSelfEndpoint(false, false, 0, 5'000, 0).retry_ping,
          "no endpoint retry outside a room");
    check(!AdviseSelfEndpoint(true, true, 0, 5'000, 0).retry_ping,
          "no endpoint retry once the server published our endpoint");
    // Inside a room without a published endpoint: ping on the retry cadence at once, but do not
    // alarm the player before kSelfEndpointWarnMs (a slow first ping is not a blocked port).
    {
        const auto early = AdviseSelfEndpoint(true, false, 10'000, 10'000 + 1'000, 0);
        check(early.retry_ping, "unregistered endpoint retries the ping");
        check(!early.report, "no player notice before kSelfEndpointWarnMs");
        const auto at_warn = AdviseSelfEndpoint(true, false, 10'000, 10'000 + kSelfEndpointWarnMs, 0);
        check(at_warn.retry_ping && at_warn.report, "notice at kSelfEndpointWarnMs");
        // ... and not again until kSelfEndpointReportMs has passed.
        const std::int64_t last = 10'000 + kSelfEndpointWarnMs;
        check(!AdviseSelfEndpoint(true, false, 10'000, last + 1'000, last).report,
              "notice is rate-limited");
        check(AdviseSelfEndpoint(true, false, 10'000, last + kSelfEndpointReportMs, last).report,
              "notice repeats after kSelfEndpointReportMs");
    }

    // Room re-join churn: one join starts the window, joins inside it count, an expired window
    // starts over, and the report fires once per window at the third join.
    {
        check(AddRoomJoin(0, 0, 1'000) == 1, "first join opens the window");
        check(AddRoomJoin(1, 1'000, 2'000) == 2, "a second join counts");
        check(AddRoomJoin(2, 1'000, 3'000) == 3, "a third join counts");
        check(AddRoomJoin(3, 1'000, 1'000 + kRoomJoinLoopWindowMs + 1) == 1,
              "an expired window starts over");
        check(!ShouldReportRoomJoinLoop(2, 10'000, 0), "two joins are not a loop");
        check(ShouldReportRoomJoinLoop(3, 10'000, 0), "three joins are a loop");
        check(!ShouldReportRoomJoinLoop(9, 10'000, 10'000), "the loop report is rate-limited");
        check(ShouldReportRoomJoinLoop(9, 10'000 + kRoomJoinLoopReportMs, 10'000),
              "the loop report repeats after kRoomJoinLoopReportMs");
    }

    if (failures == 0) {
        std::printf("p2p handshake policy: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
