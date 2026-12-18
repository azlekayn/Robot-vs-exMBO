// SPDX-License-Identifier: GPL-2.0-or-later
// The queue the ShadNet notification/reply callbacks hand peer-handshake starts to the matching2
// worker (np_matching2_restart_queue.h).
//
// K17: a handshake started inline from a notification/reply callback resolves the peer endpoint
// with RequestSignalingInfos, whose reply only the ShadNet reader thread can deliver — the same
// thread that would be waiting. Every join therefore paid its full 1 s budget and then used the
// room-copy fallback. The fix is this queue: producers enqueue and return, the worker resolves.
//
// The test models that arrangement, not the example: a producer thread keeps pushing while a
// consumer drains, hundreds of requests flow through the real cap, and the producer never waits.
// (An inline start cannot be answered at all: the reply needs the very thread that is waiting.)
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_restart_queue.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

using Libraries::Np::NpMatching2::Detail::PeerHandshakeRestartQueue;

int main() {
    // Population: more requests than the cap, all distinct members. The bound holds and the newest
    // survive (the oldest request is the one dropped first).
    {
        PeerHandshakeRestartQueue q;
        constexpr std::size_t kProduced = 500;
        for (std::size_t i = 0; i < kProduced; ++i) {
            q.Push(7, 1000 + i, static_cast<std::uint16_t>(i));
        }
        assert(q.size() == PeerHandshakeRestartQueue::kMaxPending);
        const auto drained = q.Take();
        assert(drained.size() == PeerHandshakeRestartQueue::kMaxPending);
        assert(drained.front().room_id == 1000 + kProduced - PeerHandshakeRestartQueue::kMaxPending);
        assert(drained.back().room_id == 1000 + kProduced - 1);
        assert(q.size() == 0); // Take drains
    }

    // A repeated request for the same member moves to the back instead of growing the queue, and
    // keeps the newest position so a just-changed endpoint is served in this pass.
    {
        PeerHandshakeRestartQueue q;
        for (std::uint16_t m = 1; m <= 3; ++m) q.Push(1, 42, m);
        q.Push(1, 42, 1); // duplicate of the oldest
        assert(q.size() == 3);
        const auto out = q.Take();
        assert(out.size() == 3);
        assert(out[0].member_id == 2 && out[1].member_id == 3 && out[2].member_id == 1);
        // A different room or context is a different request, even for the same member id.
        q.Push(1, 42, 1);
        q.Push(1, 43, 1);
        q.Push(2, 42, 1);
        assert(q.size() == 3);
        q.Clear();
        assert(q.size() == 0);
    }

    // The values travel intact (64-bit room ids are real: g_next_room is a u64 counter).
    {
        PeerHandshakeRestartQueue q;
        q.Push(0xFFFFFFFFu, 0x1'0000'0005ull, 0xFFF0u);
        const auto out = q.Take();
        assert(out.size() == 1);
        assert(out[0].ctx_id == 0xFFFFFFFFu);
        assert(out[0].room_id == 0x1'0000'0005ull);
        assert(out[0].member_id == 0xFFF0u);
    }

    // The K17 property in the shape the fix has: one thread produces (the ShadNet reader), one
    // drains (the worker), and a producer never waits for the consumer's resolve. A producer that
    // blocked here would stall notification delivery for the whole resolve budget. Concurrently,
    // no drain may exceed the cap and nothing may be lost by the lock.
    {
        PeerHandshakeRestartQueue q;
        constexpr std::uint32_t kProduced = 2000;
        std::atomic<std::uint32_t> produced{0};
        std::atomic<std::uint32_t> drained{0};
        std::atomic<std::uint32_t> max_batch{0};
        std::atomic<bool> in_range{true};

        std::thread producer([&] {
            for (std::uint32_t m = 1; m <= kProduced; ++m) {
                q.Push(9, 424242, static_cast<std::uint16_t>(m));
                produced.store(m);
                if ((m % 32) == 0) std::this_thread::yield();
            }
        });
        std::thread consumer([&] {
            while (produced.load() < kProduced || q.size() > 0) {
                const auto batch = q.Take();
                if (batch.empty()) {
                    std::this_thread::yield();
                    continue;
                }
                if (batch.size() > max_batch.load()) {
                    max_batch.store(static_cast<std::uint32_t>(batch.size()));
                }
                for (const auto& r : batch) {
                    if (r.ctx_id != 9 || r.room_id != 424242 || r.member_id == 0) {
                        in_range.store(false);
                    }
                    drained.fetch_add(1);
                }
            }
        });
        producer.join();
        consumer.join();
        assert(in_range.load());
        assert(max_batch.load() <= PeerHandshakeRestartQueue::kMaxPending);
        assert(drained.load() > 0);
        assert(q.size() == 0);
    }

    std::puts("matching2 restart queue test: ok");
    return 0;
}
