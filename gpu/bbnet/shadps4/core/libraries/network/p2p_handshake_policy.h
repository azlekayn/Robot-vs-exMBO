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

// Throttle for the "unresolved endpoint" warning: the first failure is always reported, then at
// most once per kUnresolvedLogMs per member.
constexpr bool ShouldLogUnresolved(std::int64_t now_ms, std::int64_t last_log_ms,
                                   bool ever_logged) {
    return !ever_logged || last_log_ms <= 0 || now_ms - last_log_ms >= kUnresolvedLogMs;
}

} // namespace P2PHandshakePolicy
