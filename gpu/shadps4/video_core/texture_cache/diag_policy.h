// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace VideoCore {

/// sanctuary (rc14): when the battle-start diagnostics burst (TextureCache::NoteBattleStart) may be
/// (re)armed. The guest writes its arrival phase once per battle, but a game that rewrites it every
/// frame (or a log flush that repeats it) would re-arm the burst - and its line budget - forever, so
/// the tester's log got a per-frame texture dump instead of one readable window per battle. One
/// burst at a time, then a cooldown; a marker inside a burst or its cooldown is ignored.
struct DiagBurstPolicy {
    /// Time after an arm during which a further marker does not start a new burst.
    static constexpr std::int64_t CooldownNs = 30'000'000'000;
    /// May a marker arriving at `now_ns` arm a burst? `last_arm_ns` is 0 before the first one (the
    /// clock is the monotonic one, whose epoch is boot, so 0 means "no burst yet", not "just now").
    [[nodiscard]] static constexpr bool MayArm(bool burst_active, std::int64_t now_ns,
                                               std::int64_t last_arm_ns) noexcept {
        return !burst_active && (last_arm_ns == 0 || now_ns - last_arm_ns >= CooldownNs);
    }
};

} // namespace VideoCore
