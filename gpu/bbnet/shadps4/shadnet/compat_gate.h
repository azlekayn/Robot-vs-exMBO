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
// Counters and constants only; no player identity, no rating, and nothing here changes a game.

#include <cstdint>
#include <vector>

namespace ShadNetCompat {

// The ordered input plane (one ordinal per send call, exactly-once, in-order delivery).
inline constexpr std::uint32_t kInputOrdinal = 1u << 0;
// Everything this build provides. A build that predates the field advertises 0.
inline constexpr std::uint32_t kAll = kInputOrdinal;
// What a gvnet-server requires of every client that wants to play a match on this title.
inline constexpr std::uint32_t kServerMinimum = kInputOrdinal;

enum class Verdict {
    kOk,
    kServerTooOld,   // the server publishes no minimum: it predates this field, so nothing here
                     // can be verified and an rc12 peer could be in the room
    kOurBuildTooOld, // this build advertises nothing (a pre-compat build, i.e. rc12)
    kServerTooNew,   // the server requires a bit this build does not have
    kRoomTooNew,     // the room requires a bit this build does not have
    kPeerTooOld,     // a member of the room advertises no ordered input plane
};

inline const char* Message(Verdict verdict) {
    switch (verdict) {
    case Verdict::kOk:
        return "ok";
    case Verdict::kServerTooOld:
        return "this server cannot keep older builds out of a room: update the server to rc13 "
               "(online play on a server that has no ordered input plane is refused)";
    case Verdict::kOurBuildTooOld:
        return "this build has no ordered input plane: update to rc13";
    case Verdict::kServerTooNew:
        return "this server needs a newer build: update to rc13";
    case Verdict::kRoomTooNew:
        return "this room needs a newer build: update to rc13";
    case Verdict::kPeerTooOld:
        return "a player in this room is on an older build: both players must update to rc13";
    }
    return "update to rc13";
}

inline bool Covers(std::uint32_t have, std::uint32_t need) {
    return (have & need) == need;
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
        return Verdict::kServerTooNew;
    }
    if (!Covers(ours, room.min_compat)) {
        return Verdict::kRoomTooNew;
    }
    for (std::uint32_t member : room.members) {
        if (!Covers(member, kInputOrdinal)) {
            return Verdict::kPeerTooOld;
        }
    }
    return Verdict::kOk;
}

// The join-completion decision: a room reply may complete only when the gate accepts it. The
// matching reply path and the unit gate call this one function; the caller builds room state (and
// lets the guest start frame 0) only on true. Kept here so the decision is not re-implemented in a
// test (R3 pass-2 F8).
inline bool Allowed(Verdict verdict) {
    return verdict == Verdict::kOk;
}

inline bool JoinAllowed(const Room& room) {
    return Allowed(Check(kAll, kServerMinimum, room));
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
        return Verdict::kServerTooNew;
    }
    return Verdict::kOk;
}

// What the server requires of a new room: its own minimum. A creator's advertised bits were
// already checked against it at sign-in, so they cannot add anything; this is the mask that
// joiners are held to.
inline constexpr std::uint32_t RoomMask() {
    return kServerMinimum;
}

} // namespace ShadNetCompat
