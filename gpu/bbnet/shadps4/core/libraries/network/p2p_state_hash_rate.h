// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Receive budget for the log-only desync check's 0x25 samples (design §4.4/§4.5).
//
// The transport keeps one slot per member *slot index* (id modulo the table size, 32 today), but
// two different member ids can map to the same slot. The slot is therefore a **shared** budget:
// a member change never resets the count, only the 1 s window does. Two colliding ids then share
// the slot's 4/s, instead of each resetting the other into an unlimited stream (R2 round-4 review nit 1).
// Header-only and pure so the receive rule can be tested without a socket or the emulator;
// p2p_sockets.cpp calls exactly this function.

#include <cstdint>

namespace P2PStateHashRate {

inline constexpr std::uint32_t kReceivePerSecond = 4;
inline constexpr std::uint64_t kWindowMs = 1000;

struct Slot {
    std::uint16_t member{0};          // last member id that used this slot (diagnostics only)
    std::uint64_t window_start_ms{0}; // 0 = unused
    std::uint32_t count{0};
};

// True when this arrival is within the slot's budget. A slot is (re)armed only when it is unused
// or the window has elapsed; the member id is recorded but never resets it. Time going backwards
// (a test clock, a clock adjustment) also re-arms rather than locking the slot.
inline bool Allows(Slot& slot, std::uint16_t member, std::uint64_t now_ms) {
    if (slot.window_start_ms == 0 || now_ms < slot.window_start_ms ||
        now_ms - slot.window_start_ms >= kWindowMs) {
        slot.window_start_ms = now_ms;
        slot.count = 0;
    }
    slot.member = member;
    if (slot.count >= kReceivePerSecond) {
        return false;
    }
    ++slot.count;
    return true;
}

} // namespace P2PStateHashRate
