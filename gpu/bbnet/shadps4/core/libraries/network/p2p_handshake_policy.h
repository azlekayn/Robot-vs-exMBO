// SPDX-License-Identifier: GPL-2.0-or-later
//
// How the matching2 handshake thread paces itself. Kept header-only and clock-free so the
// retry/expiry rule can be unit-tested without the network module: the playtest of 2026-12-06
// showed a pair that never completes parking the game in "synchronizing" forever, because the
// expiry check used the last *send* time (refreshed by every retry) instead of a fixed start.
#pragma once

#include <cstdint>

namespace P2PHandshakePolicy {

// The three states matching2 signaling keeps per room member (kMatching2Conn* in
// np_matching2_signaling.cpp). Numeric so this header has no dependency on the module.
enum class PeerState : std::uint8_t {
    kInactive = 0, // not connecting (never started, or torn down)
    kPending = 1,  // Offer/Accept/Check exchange in progress
    kActive = 2,   // an established connection
};

// 350 ms is the retry cadence the handshake always intended; the log flood in the playtest came
// from retrying at loop speed whenever the endpoint could not be resolved.
constexpr std::int64_t kRetryMs = 350;
// A pair that has not completed within this budget is dead. Ten seconds is roughly the game's
// own patience: it keeps pumping one sync packet per frame and then shows its network error.
constexpr std::int64_t kTimeoutMs = 10'000;
// Asking the matching server for a member's endpoint is a blocking request with its own 5 s
// timeout, so a stuck member must not trigger one per retry.
constexpr std::int64_t kResolveRetryMs = 1'000;
// A member that cannot be resolved is retried for kTimeoutMs; say so at most this often.
constexpr std::int64_t kUnresolvedLogMs = 5'000;

enum class Action : std::uint8_t {
    kIdle = 0,   // nothing to do this pass
    kRetry = 1,  // send the next Offer/Check now
    kExpire = 2, // the pair is dead: report timeout and stop retrying
};

// `started_ms` is fixed when the peer first enters pending and must never be refreshed by a retry;
// `last_attempt_ms` is set by every attempt, successful or not, and paces the retries. Both are
// milliseconds from a monotonic clock, 0 meaning "unset".
constexpr Action Decide(PeerState state, bool handshake_started, std::int64_t now_ms,
                        std::int64_t started_ms, std::int64_t last_attempt_ms) {
    if (state != PeerState::kPending || !handshake_started) {
        return Action::kIdle;
    }
    if (started_ms > 0 && now_ms - started_ms >= kTimeoutMs) {
        return Action::kExpire;
    }
    if (last_attempt_ms <= 0 || now_ms - last_attempt_ms >= kRetryMs) {
        return Action::kRetry;
    }
    return Action::kIdle;
}

// Whether a resolve attempt may ask the matching server now. A failed resolve is retried, but no
// faster than kResolveRetryMs: with the 350 ms handshake retry it would otherwise block the
// handshake thread on a 5 s request for every frame.
constexpr bool MayResolve(std::int64_t now_ms, std::int64_t last_resolve_ms) {
    return last_resolve_ms <= 0 || now_ms - last_resolve_ms >= kResolveRetryMs;
}

// A member whose advertisement has an IP but no port cannot be dialled. The only candidate left
// is the standard P2P port at that IP: it is what the game self-checks and what a host maps, so a
// peer with address-only NAT filtering can still be reached and then teaches us its real port.
constexpr bool UseStandardPortCandidate(std::uint32_t advertised_addr_nbo,
                                        std::uint16_t advertised_port) {
    return advertised_addr_nbo != 0 && advertised_port == 0;
}

// A same-room re-sync (create/join reply for the room already joined) arrives with the matching
// server's member table. A peer whose endpoint this client learned from its own Offer/Accept must
// keep it: overwriting it with the server's older copy discards a symmetric-NAT redirect and
// forces a full re-handshake in the middle of a room. A different room always replaces it.
constexpr bool KeepLearnedPeer(bool same_room, bool endpoint_learned) {
    return same_room && endpoint_learned;
}

// A member endpoint is only usable when both parts are known. A port of 0 is the matching
// server's "no UDP mapping yet", not an address; storing or handing it to the game produces a
// destination every send refuses (the 2026-12-07 playtest logged sys_sendto 65 at 60/s).
constexpr bool UsableEndpoint(std::uint32_t addr_nbo, std::uint16_t port) {
    return addr_nbo != 0 && port != 0;
}

// Endpoints are cached per room. A cached endpoint that was learned in another room (a rejoin
// after a leave, or a new room in the same session) must never be reused: the NAT mapping it
// names belongs to a peer session that is over. `room` is 0 for "no endpoint".
constexpr bool EndpointFromThisRoom(std::uint64_t endpoint_room, std::uint64_t room) {
    return room != 0 && endpoint_room == room;
}

// A cached endpoint is usable for dialling only when it is complete and was learned in the room
// being dialled. `AdoptServerPeerEndpoint` refuses a cross-room value; the handshake resolve and
// its last-resort fallback must apply the same rule.
constexpr bool UsableCachedEndpoint(std::uint32_t addr_nbo, std::uint16_t port_nbo,
                                    std::uint64_t endpoint_room, std::uint64_t room) {
    return UsableEndpoint(addr_nbo, port_nbo) && EndpointFromThisRoom(endpoint_room, room);
}

// A resolved (or cached) endpoint may be copied into the live peer only when the peer has not
// already learned a better endpoint from an inbound Offer while the server request was in flight.
constexpr bool ShouldAdoptResolvedEndpoint(bool endpoint_learned, std::uint32_t addr_nbo,
                                           std::uint16_t port_nbo) {
    return !endpoint_learned && UsableEndpoint(addr_nbo, port_nbo);
}

// A complete member-cache copy may be used directly only on a non-fresh attempt that has no
// this-room cached endpoint. A fresh attempt (join/rejoin/expiry) must re-ask the server; the
// member copy is then only the fallback when the request cannot answer (review v2-4).
constexpr bool MemberEndpointShortcut(bool refresh_cached, bool have_cached,
                                      bool member_complete) {
    return !refresh_cached && !have_cached && member_complete;
}

// A client member-cache endpoint is a server snapshot, not live traffic. It is usable only for a
// short window after receipt; otherwise the client holds the member out and re-asks the server.
constexpr std::int64_t kMemberEndpointFreshMs = 20'000;

constexpr bool MemberEndpointFresh(std::int64_t received_ms, std::int64_t now_ms) {
    return received_ms > 0 && now_ms >= received_ms &&
           now_ms - received_ms <= kMemberEndpointFreshMs;
}

// The member snapshot is not the only evidence an endpoint is current: a peer that keeps talking
// to us (a direct link or relayed game traffic) confirms it without the server pushing a change.
// Only when nothing has confirmed the endpoint recently is a server-derived copy held out.
constexpr bool PeerEndpointFresh(bool endpoint_learned, bool link_live,
                                 std::int64_t member_seen_ms, std::int64_t confirmed_ms,
                                 std::int64_t now_ms) {
    return endpoint_learned || link_live || MemberEndpointFresh(member_seen_ms, now_ms) ||
           MemberEndpointFresh(confirmed_ms, now_ms);
}

// A member that is still in the room but not linked re-asks the server before the 20 s member
// snapshot expires, so a stable server-derived endpoint never ages out under a relay-only pair.
constexpr std::int64_t kMemberEndpointRefreshMs = 10'000;

constexpr bool ShouldRefreshMemberEndpoint(std::int64_t now_ms, std::int64_t seen_ms,
                                           std::int64_t last_refresh_ms, bool linked) {
    if (linked || seen_ms <= 0 || now_ms < seen_ms) {
        return false;
    }
    if (now_ms - seen_ms < kMemberEndpointRefreshMs) {
        return false;
    }
    return last_refresh_ms == 0 || now_ms < last_refresh_ms ||
           now_ms - last_refresh_ms >= kMemberEndpointRefreshMs;
}

// A fresh server answer must win over the member copy. The fallback is allowed only when the
// refresh was not attempted or failed, and only using the post-refresh cache state.
constexpr bool ShouldUseMemberFallback(bool server_answered, bool post_refresh_cached,
                                       bool member_complete) {
    return !server_answered && !post_refresh_cached && member_complete;
}

// A "not addressable" answer clears the server's own member snapshot, but never an endpoint the
// peer proved by sending to us while the request was in flight (review v4-2).
constexpr bool ShouldClearPeerEndpointOnNotAddressable(bool endpoint_learned) {
    return !endpoint_learned;
}

// An explicit "not addressable" answer is authoritative: do not return a member copy or an old
// cached endpoint after it.
constexpr bool ShouldReturnResolvedEndpoint(bool server_answered, bool not_addressable,
                                            bool post_refresh_cached) {
    return !not_addressable && (server_answered || post_refresh_cached);
}

// The 0x1107 restart is queued to the worker at most once per second per member.
constexpr bool ShouldQueueHandshakeRestart(std::int64_t now_ms, std::int64_t last_queue_ms) {
    return last_queue_ms == 0 || now_ms < last_queue_ms ||
           now_ms - last_queue_ms >= 1'000;
}

// One old endpoint key that a pushed endpoint change must redirect to the new endpoint.
struct PeerRedirectKey {
    std::uint32_t addr = 0;
    std::uint16_t port = 0;
};

// Old keys to redirect when a member's endpoint changes: the observed (learned) endpoint and the
// previously advertised room endpoint. A game may have cached either. An old key is valid when
// its address is non-zero even if its port is 0: `(addr, 0)` is exactly the key a game holds for a
// member the server published before its UDP mapping was known, and `P2PLearnPeerEndpoint`
// accepts it. The new endpoint must be complete. Each old key is included only when distinct from
// the new endpoint and from the other key. Returns 0..2.
constexpr int PeerRedirectKeys(std::uint32_t observed_addr, std::uint16_t observed_port,
                               std::uint32_t published_addr, std::uint16_t published_port,
                               std::uint32_t new_addr, std::uint16_t new_port,
                               PeerRedirectKey out[2]) {
    int count = 0;
    const auto add = [&](std::uint32_t addr, std::uint16_t port) {
        if (addr == 0) {
            return;
        }
        if (addr == new_addr && port == new_port) {
            return;
        }
        for (int i = 0; i < count; ++i) {
            if (out[i].addr == addr && out[i].port == port) {
                return;
            }
        }
        out[count++] = PeerRedirectKey{addr, port};
    };
    add(observed_addr, observed_port);
    add(published_addr, published_port);
    return count;
}

// A fresh attempt (join, or a pair that was given up on) must re-ask the matching server even
// when an endpoint is already cached: the cached one may be from the previous room/session or
// from a NAT mapping that has since changed. Throttled like any other resolve so a stuck server
// cannot block the worker on every retry.
constexpr bool ShouldRefreshEndpoint(bool refresh_cached, bool have_cached, std::int64_t now_ms,
                                     std::int64_t last_resolve_ms) {
    if (!have_cached) {
        return MayResolve(now_ms, last_resolve_ms);
    }
    return refresh_cached && MayResolve(now_ms, last_resolve_ms);
}

// Throttle for the "unresolved endpoint" warning: the first failure is always reported, then at
// most once per kUnresolvedLogMs per member.
constexpr bool ShouldLogUnresolved(std::int64_t now_ms, std::int64_t last_log_ms,
                                   bool ever_logged) {
    return !ever_logged || last_log_ms <= 0 || now_ms - last_log_ms >= kUnresolvedLogMs;
}

// ---- our own UDP endpoint, as the matching server sees it ----
//
// The server publishes a member with the endpoint it has a fresh STUN binding for, and with
// (its TCP address, 0) when it has none. A member published with port 0 cannot be dialled by
// anybody, and the client had no way to notice: the join reply carried the zero, every peer
// timed out, the game tore the room down and joined again with a new member id, and nothing was
// ever reported to the player (playtest of 2026-12-09: 36 minutes, 19 joins, no cause).
//
// While no endpoint is registered the client pings on this shorter cadence, so one lost first
// datagram does not cost a whole 5 s interval of the peer handshake budget.
constexpr std::int64_t kSelfEndpointRetryPingMs = 1'000;
// After this long in a room with no registered endpoint, the player is told once (log + notice):
// UDP is blocked, the NAT maps UDP and TCP to different public addresses, or a firewall drops it.
constexpr std::int64_t kSelfEndpointWarnMs = 10'000;
// Repeating that notice only helps after the player has had time to change something.
constexpr std::int64_t kSelfEndpointReportMs = 60'000;

struct SelfEndpointAdvice {
    bool retry_ping = false; // ping at kSelfEndpointRetryPingMs instead of the idle cadence
    bool report = false;     // tell the player once that UDP looks blocked
};

// `missing_since_ms` is the first pass that saw this context in a room without a published
// endpoint (0 when it is not in that state); `last_report_ms` is when the player was last told.
// Both are monotonic milliseconds, 0 meaning "unset".
constexpr SelfEndpointAdvice AdviseSelfEndpoint(bool in_room, bool published,
                                                std::int64_t missing_since_ms, std::int64_t now_ms,
                                                std::int64_t last_report_ms) {
    SelfEndpointAdvice advice{};
    if (!in_room || published || missing_since_ms <= 0) {
        return advice;
    }
    advice.retry_ping = true;
    // The first report waits for kSelfEndpointWarnMs, so a slow first ping is not an alarm.
    if (now_ms - missing_since_ms >= kSelfEndpointWarnMs &&
        (last_report_ms <= 0 || now_ms - last_report_ms >= kSelfEndpointReportMs)) {
        advice.report = true;
    }
    return advice;
}

// ---- room leave/re-join churn ----
//
// When a pair cannot connect, the game tears its room session down and joins again, which the
// server answers with a *new* member id. A client that does this every ~10 s for half an hour is
// stuck in a loop it cannot see; report it once per window instead of letting it run silently.
constexpr std::int64_t kRoomJoinLoopWindowMs = 120'000;
constexpr int kRoomJoinLoopCount = 3;
constexpr std::int64_t kRoomJoinLoopReportMs = 120'000;

// Count one create/join reply at `now_ms` inside a window that started at `window_start_ms`.
// Returns the number of joins in the window; the caller keeps it as the new count and resets the
// start when the window has expired.
constexpr int AddRoomJoin(int joins_in_window, std::int64_t window_start_ms,
                          std::int64_t now_ms) {
    if (window_start_ms <= 0 || now_ms - window_start_ms > kRoomJoinLoopWindowMs) {
        return 1;
    }
    return joins_in_window + 1;
}

// `joins_in_window` is the value AddRoomJoin just returned. Report at most once per
// kRoomJoinLoopReportMs.
constexpr bool ShouldReportRoomJoinLoop(int joins_in_window, std::int64_t now_ms,
                                        std::int64_t last_report_ms) {
    if (joins_in_window < kRoomJoinLoopCount) {
        return false;
    }
    return last_report_ms <= 0 || now_ms - last_report_ms >= kRoomJoinLoopReportMs;
}

} // namespace P2PHandshakePolicy
