// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Game-plane capability bits and the room decision that keeps two builds that frame the input
// plane differently apart. Shared by the shadNet client, gvnet-server and the host unit tests.
//
// rc13 changes the wire: a game datagram is [u16 ordinal][u16 flags] followed by the message. An
// rc12 receiver would hand the guest the prefix as input and an rc13 receiver would misparse an
// rc12 datagram, so the only safe answer is to refuse the room before the battle, with a message
// the player can act on. Three checks, all from the same predicate:
//
//   * the server minimum at sign-in (LoginReply.min_compat): a client that does not carry it
//     refuses online play instead of connecting;
//   * the room's mask at join (CreateJoinRoomResponse.min_compat, the server minimum joined with
//     the creator's bits): a joiner that does not carry it is refused by the server;
//   * every member's advertised bits (MatchingRoomMemberData.compat_bits): a client that finds a
//     member without the bit leaves the room before the match starts. A member with 0 bits is an
//     older build that sends nothing, which is exactly how rc12 is recognised.
//
// rc14 adds a second bit, kDeterministicFp (#9): the console's RCPPS/RSQRTPS/RCPSS/RSQRTSS
// approximations return AMD's mantissa bits, so Intel and AMD hosts disagreed and two online
// players drifted apart. The loader rewrites those sites to exact 1/x and 1/sqrt(x); a build whose
// rewrite did not run (or only ran part of the sites) advertises without the bit.
//
// That bit is a PEER capability, never a server minimum. Two players drift only when they disagree
// about it, so the rule is equality: both rewrite the sites or neither does. A server requiring it
// refused every build that withholds it. Equality costs nothing where the two sides agree and is
// exactly the drift condition where they do not:
//
//   * two builds whose loader ran the rewrite play together (this is the retail rc14 build);
//   * two builds that did not run it play together, the way rc13 does today;
//   * a rewriting build and a withholding one are refused, whichever room or server they meet in,
//     with a message that names the side that lacks the bit and the ways it goes off
//     (EXMBO_DETERMINISTIC_FP=0, an MXCSR override, a partial rewrite). An rc13 peer lacks the bit,
//     so rc13 against rc14 retail is refused as a mode mismatch: rc13 does not compute those 1/x
//     and 1/sqrt(x) values the same way.
//
// The decision is symmetric and fails closed: every member's advertised bits are checked, a room
// reply without a member list (or with an empty one) is refused rather than trusted, and the
// server applies the same equality at join - it is the one party that sees every member's bits, so
// a creator and a joiner cannot reach different decisions.
//
// The bits are what the server reports, not something a peer proves: this keeps honest builds from
// drifting, it does not protect against a server that lies about them.
//
// Counters and constants only; no player identity, no rating, and nothing here changes a game.

#include <cstdint>
#include <string>
#include <vector>

namespace ShadNetCompat {

// The ordered input plane (one ordinal per send call, exactly-once, in-order delivery).
inline constexpr std::uint32_t kInputOrdinal = 1u << 0;
// RCP/RSQRT sites compute exact 1/x and 1/sqrt(x), so their results do not depend on the host CPU.
// A peer capability: two players must agree on it, and no server requires it (see above).
inline constexpr std::uint32_t kDeterministicFp = 1u << 1;
// Everything this build provides. A build that predates the field advertises 0.
inline constexpr std::uint32_t kAll = kInputOrdinal | kDeterministicFp;
// What a gvnet-server requires of every client that wants to play a match on this title: the
// ordered input plane and nothing else. The exact-FP bit is checked between the players in the
// room, never here (rc14 fix 3; a server minimum that carried it refused every withholding build).
inline constexpr std::uint32_t kServerMinimum = kInputOrdinal;

// What this build may advertise. The exact-FP rewrite can be switched off or run out of table
// (offline only), so the client asks the loader (`runtime_deterministic_fp`) instead of assuming.
inline constexpr std::uint32_t Advertised(bool exact_fp) {
    return kInputOrdinal | (exact_fp ? kDeterministicFp : 0u);
}

enum class Verdict {
    kOk,
    kServerTooOld,      // the server publishes no minimum: it predates this field, so nothing here
                        // can be verified and an rc12 peer could be in the room
    kOurBuildTooOld,    // this build advertises nothing (a pre-compat build, i.e. rc12)
    kServerTooNew,      // the server requires a bit this build does not have
    kRoomTooNew,        // the room requires a bit this build does not have
    kPeerTooOld,        // a member of the room advertises no ordered input plane
    kOurBuildNoExactFp, // this build computes 1/x and 1/sqrt(x) differently from somebody here
    kPeerNoExactFp,     // a member of the room computes them differently from this build
    kServerRequiresExactFp, // the server requires the exact-FP mode and this build does not have it
    kNoMemberDetails,   // the room reply carries no member capabilities: nothing can be verified
};

inline const char* Message(Verdict verdict) {
    switch (verdict) {
    case Verdict::kOk:
        return "ok";
    case Verdict::kServerTooOld:
        return "this server cannot keep older builds out of a room: update the server to rc14 "
               "(online play on a server that has no ordered input plane is refused)";
    case Verdict::kOurBuildTooOld:
        return "this build has no ordered input plane: update to rc14";
    case Verdict::kServerTooNew:
        return "this server needs a newer build: update to rc14";
    case Verdict::kRoomTooNew:
        return "this room needs a newer build: update to rc14";
    case Verdict::kPeerTooOld:
        return "a player in this room is on an older build: both players must update to rc14";
    case Verdict::kOurBuildNoExactFp:
        // The side that lacks the bit is this build: say so, and name the ways it is off
        // (the loader knows which one; Message(verdict, cause) prints it).
        return "this build does not compute the console's 1/x and 1/sqrt(x) exactly "
               "(EXMBO_DETERMINISTIC_FP=0, an MXCSR override, or a partial rewrite) while a player "
               "here does: both players must run the same exact-FP setting (update to rc14)";
    case Verdict::kPeerNoExactFp:
        // The side that lacks it is the other player's build.
        return "a player in this room does not compute the console's 1/x and 1/sqrt(x) exactly "
               "(EXMBO_DETERMINISTIC_FP=0, an MXCSR override, or a partial rewrite for that player) "
               "while this build does: both players must run the same exact-FP setting (that player "
               "is on rc13 or has the rewrite off: update to rc14)";
    case Verdict::kServerRequiresExactFp:
        // The server itself requires the exact-FP mode (a server minimum carrying the bit). At
        // sign-in there is no player to name, so this must not say "while a player here does".
        return "this server requires every player to compute the console's 1/x and 1/sqrt(x) "
               "exactly, and this build does not (EXMBO_DETERMINISTIC_FP=0, an MXCSR override, or a "
               "partial rewrite): run rc14 with the exact-FP rewrite enabled or use another server";
    case Verdict::kNoMemberDetails:
        // A reply with no member capabilities cannot be verified, so it is refused, never trusted.
        return "this room reply carries no player capabilities, so the exact-FP setting cannot be "
               "checked (the server is older than rc14): update the server to rc14";
    }
    return "update to rc14";
}

// The same refusal with this build's own reason, when it is the side that lacks the bit:
// src/probe.c says which one of them it is (runtime_deterministic_fp_reason()), so the player is
// told what to change instead of being sent round the "update to rc14" loop again (review 5).
inline std::string Message(Verdict verdict, const char* our_cause) {
    if (!our_cause || !*our_cause) {
        return std::string(Message(verdict));
    }
    if (verdict == Verdict::kServerRequiresExactFp) {
        return std::string("this server requires every player to compute the console's 1/x and "
                           "1/sqrt(x) exactly, and this build does not (") +
               our_cause + "): run rc14 with the exact-FP rewrite enabled or use another server";
    }
    if (verdict != Verdict::kOurBuildNoExactFp) {
        return std::string(Message(verdict));
    }
    return std::string("this build does not compute the console's 1/x and 1/sqrt(x) exactly (") +
           our_cause +
           ") while a player here does: both players must run the same exact-FP setting";
}

inline bool Covers(std::uint32_t have, std::uint32_t need) {
    return (have & need) == need;
}

// The refusal when this build lacks a bit the *server* requires (LoginReply.min_compat): no
// player is in the room yet, so the message names the server. A minimum that carried the exact-FP
// bit used to fall into kOurBuildNoExactFp, whose "while a player here does" was wrong at sign-in
// (review: separate message for a higher server minimum).
inline Verdict ServerMissing(std::uint32_t ours, std::uint32_t need) {
    if (Covers(need, kDeterministicFp) && !Covers(ours, kDeterministicFp)) {
        return Verdict::kServerRequiresExactFp;
    }
    return Verdict::kServerTooNew;
}

// The refusal to report when `ours` does not cover the room's own mask. A build that has the
// ordered input plane but not the exact RCP/RSQRT rewrite is an rc13 build, or this build with the
// rewrite off: say so, because "update to rc14" alone would not explain a host that is already up
// to date.
inline Verdict MissingBits(std::uint32_t ours, std::uint32_t need) {
    if (Covers(need, kDeterministicFp) && !Covers(ours, kDeterministicFp)) {
        return Verdict::kOurBuildNoExactFp;
    }
    return Verdict::kServerTooNew;
}

// The room decision's accept predicate: a room reply may complete only when the gate accepts it.
// The matching reply path and the unit gate call this one function; the caller builds room state
// (and lets the guest start frame 0) only on true. Kept here so the decision is not
// re-implemented in a test (R3 pass-2 F8).
inline bool Allowed(Verdict verdict) {
    return verdict == Verdict::kOk;
}

// The exact-FP bit is a peer capability: every member of the room must agree with this build about
// it (both compute the console's 1/x and 1/sqrt(x) exactly, or neither does). A member that
// carries no ordered input plane at all is an rc12-era build. The verdict names the side that
// lacks the bit: kOurBuildNoExactFp means this build, kPeerNoExactFp means that player's build.
// An empty member list is refused: a reply that names nobody cannot prove the room agrees, and
// "nobody disagrees" is exactly the fail-open the review found (a missing details() skipped it).
inline Verdict PeersAgree(std::uint32_t ours, const std::vector<std::uint32_t>& members) {
    if (members.empty()) {
        return Verdict::kNoMemberDetails;
    }
    for (std::uint32_t member : members) {
        if (!Covers(member, kInputOrdinal)) {
            return Verdict::kPeerTooOld;
        }
        if (((member ^ ours) & kDeterministicFp) != 0) {
            return Covers(ours, kDeterministicFp) ? Verdict::kPeerNoExactFp
                                                  : Verdict::kOurBuildNoExactFp;
        }
    }
    return Verdict::kOk;
}

struct Room {
    std::uint32_t min_compat = 0;     // the mask the server reported for the room
    std::vector<std::uint32_t> members; // every member's advertised bits, self included
};

inline Verdict Check(std::uint32_t ours, std::uint32_t server_min, const Room& room) {
    if (ours == 0) {
        return Verdict::kOurBuildTooOld;
    }
    // No minimum from the server means it predates the field: it cannot tell which builds are in
    // a room, so an rc12 peer could be there. Refuse instead of guessing (0 is never "everyone is
    // fine by default").
    if (server_min == 0 || room.min_compat == 0) {
        return Verdict::kServerTooOld;
    }
    if (!Covers(ours, server_min)) {
        // The sign-in floor: a server requirement, so the message names the server (no player is
        // known here, and "while a player here does" would be wrong).
        return ServerMissing(ours, server_min);
    }
    if (!Covers(ours, room.min_compat)) {
        const Verdict missing = MissingBits(ours, room.min_compat);
        return missing == Verdict::kOurBuildNoExactFp ? missing : Verdict::kRoomTooNew;
    }
    const Verdict peers = PeersAgree(ours, room.members);
    if (!Allowed(peers)) {
        return peers;
    }
    return Verdict::kOk;
}

// The join-completion decision for a room reply: the caller builds room state (and lets the guest
// start frame 0) only when this is true. It takes this build's own bits, so a build whose exact-FP
// rewrite did not run cannot pass the room check on the strength of `kAll` (R3 pass-3), and
// `server_min` is the minimum the server published (LoginReply.min_compat), never a compile-time
// constant: a server that requires more than this build carries, or an rc13 one that requires only
// the input plane, is judged by what it actually said (review 5, finding 1).
inline bool JoinAllowed(std::uint32_t ours, std::uint32_t server_min, const Room& room) {
    return Allowed(Check(ours, server_min, room));
}

// The sign-in check: no room exists yet, so only this build and the server minimum are known.
// A server that publishes no minimum is refused here, before any room can be joined.
inline Verdict AtSignIn(std::uint32_t ours, std::uint32_t server_min) {
    if (ours == 0) {
        return Verdict::kOurBuildTooOld;
    }
    if (server_min == 0) {
        return Verdict::kServerTooOld;
    }
    if (!Covers(ours, server_min)) {
        return ServerMissing(ours, server_min);
    }
    return Verdict::kOk;
}

// What the server requires of a new room: its own minimum, the ordered input plane. The exact-FP
// bit is deliberately NOT part of it: a creator's bit is its own capability and cannot be imposed
// on a joiner, because a withholding joiner in a withholding room plays exactly as rc13 does. The
// per-member equality check in Check() is what refuses a room that mixes the two.
inline constexpr std::uint32_t RoomMask() {
    return kServerMinimum;
}

} // namespace ShadNetCompat
