// SPDX-License-Identifier: GPL-2.0-or-later
// Queue of "start the peer handshake for this member" requests, handed from the ShadNet
// notification/reply callbacks (the TCP reader thread) to the matching2 handshake worker.
//
// Why it is a queue and not a direct call: starting a handshake resolves the peer's endpoint with
// RequestSignalingInfos, which waits up to its full budget for a reply that only the reader thread
// can deliver. A start issued *from* a notification or reply callback therefore always waits the
// whole budget and then uses the room-copy fallback — every join paid exactly +1.0 s on both
// rc11 and rc12 (2026-12-14 internet-test analysis, K17). Producers enqueue; the worker is the only
// thread that runs the blocking resolve (np_matching2_signaling.cpp, Matching2HandshakeThreadMain).
//
// Header-only so the queue's bound, dedupe and drain order can be unit-tested without the module
// (tests/test_matching2_restart_queue.cpp).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace Libraries::Np::NpMatching2::Detail {

struct PeerHandshakeRestart {
    std::uint32_t ctx_id = 0;
    std::uint64_t room_id = 0;
    std::uint16_t member_id = 0;
};

class PeerHandshakeRestartQueue {
public:
    // Hard cap: at most one live request per member of at most 64 members is ever useful, and a
    // misbehaving producer must not grow this without bound. The oldest entry is dropped first.
    static constexpr std::size_t kMaxPending = 64;

    // A repeated request for the same (context, room, member) moves the existing entry to the back
    // instead of adding a second one: the worker then serves it once, with the newest reason.
    void Push(std::uint32_t ctx_id, std::uint64_t room_id, std::uint16_t member_id) {
        std::lock_guard lock(mutex_);
        const PeerHandshakeRestart entry{ctx_id, room_id, member_id};
        const auto same = [&entry](const PeerHandshakeRestart& queued) {
            return queued.ctx_id == entry.ctx_id && queued.room_id == entry.room_id &&
                   queued.member_id == entry.member_id;
        };
        const auto it = std::find_if(entries_.begin(), entries_.end(), same);
        if (it != entries_.end()) entries_.erase(it);
        entries_.push_back(entry);
        while (entries_.size() > kMaxPending) entries_.pop_front();
    }

    // Drains in push order. The consumer holds no lock while it runs the (blocking) handshake, so a
    // producer is never blocked by a slow server.
    std::vector<PeerHandshakeRestart> Take() {
        std::lock_guard lock(mutex_);
        std::vector<PeerHandshakeRestart> out(entries_.begin(), entries_.end());
        entries_.clear();
        return out;
    }

    // Used when the matching session stops: a request must not survive into the next session.
    void Clear() {
        std::lock_guard lock(mutex_);
        entries_.clear();
    }

    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::mutex mutex_;
    std::deque<PeerHandshakeRestart> entries_;
};

} // namespace Libraries::Np::NpMatching2::Detail
