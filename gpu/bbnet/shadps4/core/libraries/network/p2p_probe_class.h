// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Fills the runtime's connection-class struct from the transport probe Host.
//
// ABI safety: the entry point takes the caller's struct size explicitly and validates both the
// size and the caller's ABI before writing a single byte. A caller compiled against an older
// layout can never be written past its buffer, and an older module that does not implement the
// versioned entry point is never called at all (the runtime resolves the versioned symbol only).
// The write/no-write contract is tested with canaries in tests/p2p_class_abi_test.cpp.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "bbnet.h"
#include "p2p_connection_class.h"
#include "p2p_probe.h"

namespace P2PProbe {

inline int FillClass(const Host& host, SanctuaryNetConnectionClass* out, std::uint32_t size,
                     std::uint32_t now_us) {
    if (out == nullptr || size < sizeof(SanctuaryNetConnectionClass)) {
        return -1; // no write: the caller's buffer may be older or shorter
    }
    if (out->abi != SANCTUARYNET_CONNECTION_CLASS_ABI) {
        return -1; // no write: the caller speaks a different layout
    }

    std::array<Store::View, kMaxPeers> views{};
    const std::size_t view_count = host.Snapshot(now_us, views.data(), views.size());
    const bool overflow = host.Overflow();
    const bool relay = host.RelayRecent(now_us);
    const Engine::Loss loss = host.LossWindow();
    const std::uint64_t missed = loss.seen > loss.delivered ? loss.seen - loss.delivered : 0;

    std::vector<std::vector<std::uint32_t>> per_peer;
    per_peer.reserve(view_count);
    std::uint32_t max_age_us = 0;
    std::uint32_t stale_missing = 0;
    for (std::size_t i = 0; i < view_count; ++i) {
        const Store::View& view = views[i];
        per_peer.emplace_back(view.rtt_us.begin(), view.rtt_us.begin() + view.count);
        if (view.count == 0 && view.total > 0) {
            ++stale_missing; // it has samples, none of them fresh
        }
        if (view.newest_age_us != 0xffffffffu) {
            max_age_us = std::max(max_age_us, view.newest_age_us);
        }
    }

    P2PConnectionClass::MultiResult multi = P2PConnectionClass::ComputePeers(
        per_peer, loss.seen, missed, loss.known, relay, max_age_us, stale_missing);
    if (overflow) {
        // A peer we could not track is an explicit unknown; never silently drop it.
        ++multi.peers;
        ++multi.peers_missing;
        if (multi.reason == P2PConnectionClass::Reason::kNone ||
            multi.reason == P2PConnectionClass::Reason::kNoPeers) {
            multi.reason = P2PConnectionClass::Reason::kSamples;
        }
    }

    const P2PConnectionClass::Result& r = multi.result;
    out->valid = (multi.reason == P2PConnectionClass::Reason::kNone && r.valid) ? 1 : 0;
    out->reason = static_cast<std::uint32_t>(multi.reason);
    out->samples = out->valid != 0 ? r.samples : 0;
    out->peers = multi.peers;
    out->peers_missing = multi.peers_missing;
    out->rtt_p50_us = r.rtt_p50_us;
    out->rtt_p95_us = r.rtt_p95_us;
    out->lateness_p95_us = r.lateness_p95_us;
    out->loss_permille_5s = r.loss_permille_5s;
    out->loss_known = r.loss_known ? 1 : 0;
    out->lan = r.lan ? 1 : 0;
    out->suggested_frames = r.suggested_frames;
    out->max_age_ms = multi.max_age_us / 1000;
    out->abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    return 0;
}

} // namespace P2PProbe
