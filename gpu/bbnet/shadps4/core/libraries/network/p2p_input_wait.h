// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Wait attribution for one gated input stream: how often, and for how long, the guest could not
// advance past a missing key from one seat. The transport feeds one Slot per (peer, vport) from
// the ordered channel's own "a gap is open" flag; net-diag reports the deltas per peer.
//
// It is counters only. Nothing here sees the key bytes, so an attribution row can never leak an
// input: a seat either made the stream wait, or it did not. An episode counts once it *closes*,
// and the still-open one is reported separately as `waiting_ms`, so a live stall is visible
// without being counted as a finished wait.
//
// Header-only and clock-free (the caller passes the millisecond clock) so the arithmetic is
// unit-tested without a socket.

#include <cstdint>

namespace P2PInputWait {

struct Slot {
    bool open = false;
    std::uint64_t since_ms = 0;
    std::uint64_t episodes = 0;   // closed wait episodes
    std::uint64_t total_ms = 0;   // closed episode time
    // What the last report already carried, so each emission is a delta.
    std::uint64_t reported_episodes = 0;
    std::uint64_t reported_ms = 0;
};

// One observation of the channel state. A gap that opens and closes between two calls still
// counts (it is observed as a gap at least once); a gap that is still open keeps accumulating.
inline void Update(Slot& slot, bool waiting, std::uint64_t now_ms) {
    if (waiting) {
        if (!slot.open) {
            slot.open = true;
            slot.since_ms = now_ms;
        }
        return;
    }
    if (slot.open) {
        slot.open = false;
        ++slot.episodes;
        slot.total_ms += now_ms >= slot.since_ms ? now_ms - slot.since_ms : 0;
    }
}

// What changed since the previous report. `waiting_ms` is the open episode's age, so a one-second
// report during a long stall still shows progress.
struct Delta {
    std::uint64_t episodes = 0;
    std::uint64_t wait_ms = 0;   // closed episode time since the last report
    std::uint64_t waiting_ms = 0; // current open episode, 0 when not waiting
    bool open = false;
};

inline Delta Take(Slot& slot, std::uint64_t now_ms) {
    Delta out{};
    out.episodes = slot.episodes - slot.reported_episodes;
    out.wait_ms = slot.total_ms - slot.reported_ms;
    slot.reported_episodes = slot.episodes;
    slot.reported_ms = slot.total_ms;
    out.open = slot.open;
    out.waiting_ms = slot.open && now_ms >= slot.since_ms ? now_ms - slot.since_ms : 0;
    return out;
}

// True when the slot has anything a report should carry (a finished episode or a live gap).
inline bool Pending(const Slot& slot) {
    return slot.open || slot.episodes != slot.reported_episodes ||
           slot.total_ms != slot.reported_ms;
}

} // namespace P2PInputWait
