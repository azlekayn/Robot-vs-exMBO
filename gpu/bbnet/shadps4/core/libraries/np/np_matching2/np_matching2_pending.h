// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Libraries::Np::NpMatching2::Detail {

/* A matching2 request must be in the pending table before the sender can make the packet
 * visible to the reply thread. Registering after SubmitRequest() returns loses the reply when
 * the server answers during that window (loopback is fast enough to hit it): the reply thread
 * finds no entry, drops the callback, and the game waits forever. */
template <typename Pending, typename PendingRequest, typename Send>
bool SubmitRegistered(Pending& pending, std::mutex& mutex, std::uint64_t pkt_id,
                      const PendingRequest& request, Send&& send) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        pending[pkt_id] = request;
    }
    if (!send(pkt_id)) {
        std::lock_guard<std::mutex> lock(mutex);
        pending.erase(pkt_id);
        return false;
    }
    return true;
}

/* A rolled-back request can still produce a late reply (the packet may have reached the
 * sender before queueing failed). Keep a bounded tombstone so OnMatchingReply can distinguish
 * that from a genuinely unknown packet id instead of silently ignoring both. */
template <typename Cancelled, typename Pending, typename Mutex>
void CancelPending(Cancelled& cancelled, Pending& pending, Mutex& mutex, std::uint64_t pkt_id,
                   std::size_t limit = 256) {
    std::lock_guard<Mutex> lock(mutex);
    pending.erase(pkt_id);
    cancelled.insert(pkt_id);
    while (cancelled.size() > limit) cancelled.erase(cancelled.begin());
}

template <typename Cancelled, typename Mutex>
bool TakeCancelled(Cancelled& cancelled, Mutex& mutex, std::uint64_t pkt_id) {
    std::lock_guard<Mutex> lock(mutex);
    return cancelled.erase(pkt_id) != 0;
}

} // namespace Libraries::Np::NpMatching2::Detail
