// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bounded-table rules for the relay/input diagnostics in p2p_sockets.cpp. Kept header-only so the
// eviction and emission decisions can be unit-tested without a socket.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace P2PHealth {

// Reuse index when a bounded per-peer table is full: the least recently active entry. Refusing
// new peers let anyone who can send a relay datagram with a chosen dst_member fill the table with
// 64 bogus ids and silently starve the real peers for the rest of the session. Evicting the
// oldest keeps the table useful under that flood: a real peer that keeps sending is never the
// least recently active one.
template <typename Entry>
std::size_t OldestIndex(const std::vector<Entry>& entries) {
    std::size_t oldest = 0;
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i].last_activity < entries[oldest].last_activity) oldest = i;
    }
    return oldest;
}

// A peer is reported when anything about it changed since the previous report: a new drop, a
// queue refusal, a missing route, a datagram that was not the input shape, or input-window
// progress. The last one matters most: the "did peer X send frame N" question is normally asked
// in the no-drop case, which the counter-only condition never reported.
inline bool ShouldEmit(std::uint32_t drop_delta, std::uint32_t queue_delta,
                       std::uint32_t no_route_delta, std::uint32_t not_input_delta,
                       bool input_changed) {
    return drop_delta != 0 || queue_delta != 0 || no_route_delta != 0 ||
           not_input_delta != 0 || input_changed;
}

} // namespace P2PHealth
