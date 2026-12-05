// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Deterministic checks for the P2P queue bounds (S5). No sockets or emulator globals: the
// header is the same one the transport uses, so the accounting and drop policy are tested
// directly.

#include "../gpu/bbnet/shadps4/core/libraries/network/p2p_queue.h"

#include <cassert>
#include <cstdio>

using Libraries::Net::P2PBoundedQueue;
using Libraries::Net::P2PBoundedQueueSet;
using Libraries::Net::P2PByteBudget;
using Libraries::Net::P2PQueueLimits;
using Libraries::Net::P2PVirtualSocketTable;

namespace {

struct Packet {
    int id{};
};

void TestSingleQueue() {
    P2PBoundedQueue<Packet> queue(P2PQueueLimits{3, 30});
    for (int i = 0; i < 10; ++i) {
        assert(queue.Push(Packet{i}, 10));
        assert(queue.Size() <= 3);
        assert(queue.Bytes() <= 30);
    }
    assert(queue.Size() == 3);
    assert(queue.Bytes() == 30);
    // Drop-oldest keeps the newest traffic: 0..6 were evicted, 7/8/9 remain.
    assert(queue.Front().id == 7);
    assert(queue.Stats().accepted == 10);
    assert(queue.Stats().evicted_packets == 7);
    assert(queue.Stats().evicted_bytes == 70);
    assert(queue.Stats().rejected_packets == 0);

    // An oversize packet is rejected before it is copied and never evicts live traffic.
    assert(!queue.Push(Packet{99}, 31));
    assert(queue.Size() == 3);
    assert(queue.Stats().rejected_packets == 1);
    assert(queue.Stats().rejected_oversize == 1);

    // Normal pops are consumption, not eviction.
    const auto evicted = queue.Stats().evicted_packets;
    queue.PopFront();
    assert(queue.Stats().evicted_packets == evicted);
    assert(queue.Size() == 2 && queue.Bytes() == 20);

    queue.Clear();
    assert(queue.Empty());
    assert(queue.Bytes() == 0);
}

void TestAggregateSet() {
    // Four packets / 40 bytes per channel, six packets / 60 bytes across all three.
    P2PBoundedQueueSet<Packet, 3> queues(P2PQueueLimits{4, 40}, P2PQueueLimits{6, 60});
    int id = 0;
    for (int round = 0; round < 20; ++round) {
        const std::size_t channel = static_cast<std::size_t>(round % 3);
        assert(queues.Push(channel, Packet{id++}, 10));
        assert(queues.TotalPackets() <= 6);
        assert(queues.TotalBytes() <= 60);
        for (std::size_t i = 0; i < 3; ++i) {
            assert(queues.Size(i) <= 4);
            assert(queues.Bytes(i) <= 40);
        }
    }
    assert(queues.TotalPackets() == 6);
    assert(queues.TotalBytes() == 60);
    assert(queues.Stats().accepted == 20);
    assert(queues.Stats().evicted_packets == 14);
    assert(queues.Stats().evicted_bytes == 140);

    // A packet that exceeds either limit is rejected without disturbing the queues.
    const auto before = queues.Stats();
    assert(!queues.Push(0, Packet{999}, 61));
    assert(!queues.Push(0, Packet{999}, 41));
    assert(queues.Stats().rejected_packets == before.rejected_packets + 2);
    assert(queues.Stats().rejected_oversize == before.rejected_oversize + 2);
    assert(queues.TotalPackets() == 6);

    // F1 fairness: a signaling flood evicts signaling only. Control and matching2 packets
    // already queued survive, and a signaling push never removes them.
    queues.Clear();
    P2PBoundedQueueSet<Packet, 3> fair(P2PQueueLimits{8, 80}, P2PQueueLimits{4, 40});
    assert(fair.Push(1, Packet{100}, 10)); // control
    assert(fair.Push(2, Packet{200}, 10)); // matching2
    assert(fair.Push(0, Packet{0}, 10));   // signaling
    for (int i = 1; i <= 10; ++i) {
        assert(fair.Push(0, Packet{i}, 10));
        assert(fair.TotalPackets() <= 4);
        assert(fair.Front(1).id == 100);
        assert(fair.Front(2).id == 200);
    }
    assert(fair.Size(0) == 2);
    assert(fair.Front(0).id == 9);
    assert(fair.Stats().evicted_packets == 9);

    // An empty channel cannot steal from a full aggregate: it is rejected, not allowed to
    // evict another channel's work.
    fair.Clear();
    for (int i = 0; i < 4; ++i) assert(fair.Push(0, Packet{i}, 10));
    const auto rejected_before = fair.Stats().rejected_packets;
    assert(!fair.Push(1, Packet{999}, 10));
    assert(fair.Empty(1));
    assert(fair.Size(0) == 4);
    assert(fair.Stats().rejected_packets == rejected_before + 1);

    // Normal pops free aggregate budget without counting as a drop.
    const auto evicted_before_pop = fair.Stats().evicted_packets;
    fair.PopFront(0);
    assert(fair.Stats().evicted_packets == evicted_before_pop);
    assert(fair.TotalPackets() == 3 && fair.TotalBytes() == 30);
    assert(fair.Push(1, Packet{5}, 10));
    assert(fair.TotalPackets() == 4 && fair.TotalBytes() == 40);

    fair.Clear();
    assert(fair.TotalPackets() == 0 && fair.TotalBytes() == 0);
}

void TestPreflight() {
    // F4: WouldAccept is the no-copy preflight for PushInternal. It must agree with Push for
    // traffic that fits after evicting the same channel, and reject without allocating when the
    // other channels already fill the aggregate.
    P2PBoundedQueueSet<Packet, 3> queues(P2PQueueLimits{4, 40}, P2PQueueLimits{4, 40});
    assert(queues.WouldAccept(0, 10));
    assert(queues.Push(0, Packet{1}, 10));
    assert(queues.WouldAccept(0, 40)); // evicts this channel's own packet, then fits
    assert(queues.Push(0, Packet{2}, 40));
    assert(queues.TotalBytes() == 40);
    assert(!queues.WouldAccept(0, 41)); // over the per-channel/aggregate byte limit
    const auto rejected_before = queues.Stats().rejected_packets;
    queues.RecordReject(0, 41);
    assert(queues.Stats().rejected_packets == rejected_before + 1);
    assert(queues.Stats().rejected_oversize >= 1);
    assert(queues.TotalBytes() == 40);

    // Fill the aggregate from another channel: a new channel cannot evict it, so the preflight
    // says no before any payload copy.
    P2PBoundedQueueSet<Packet, 3> split(P2PQueueLimits{4, 40}, P2PQueueLimits{4, 40});
    assert(split.Push(1, Packet{10}, 20));
    assert(split.Push(2, Packet{20}, 20));
    assert(!split.WouldAccept(0, 10));
    const auto split_rejected = split.Stats().rejected_packets;
    split.RecordReject(0, 10);
    assert(split.Stats().rejected_packets == split_rejected + 1);
    assert(split.Stats().rejected_oversize == 0);
    assert(split.TotalBytes() == 40);
    // ...but a same-channel push that fits after evicting its own work is accepted.
    assert(split.WouldAccept(1, 20));
}

void TestByteBudget() {
    Libraries::Net::P2PByteBudget budget(25);
    assert(budget.Used() == 0);
    assert(budget.TryReserve(10));
    assert(budget.TryReserve(10));
    assert(!budget.TryReserve(6));
    assert(budget.Used() == 20);
    budget.Release(10);
    assert(budget.Used() == 10);
    assert(budget.TryReserve(6));
    assert(budget.Used() == 16);
    budget.Release(20); // clamp at zero, not underflow
    assert(budget.Used() == 0);
    assert(!budget.TryReserve(26));
    assert(budget.Used() == 0);
    // F4 preflight: HasRoom is a no-reserve hint and cannot underflow on an oversized request.
    assert(budget.HasRoom(25));
    assert(!budget.HasRoom(26));
    assert(budget.TryReserve(5));
    assert(budget.HasRoom(20) && !budget.HasRoom(21));
    budget.Release(5);
}

void TestVirtualSocketTable() {
    struct Dummy {
        int id{};
    };
    Dummy sockets[257];
    for (int i = 0; i <= 256; ++i) sockets[i].id = i;
    P2PVirtualSocketTable<Dummy> table;
    assert(table.Limit() == 256);
    for (int i = 0; i < 256; ++i) assert(table.Insert(static_cast<std::uint16_t>(i), &sockets[i]));
    assert(table.Size() == 256);
    // The 257th registration is refused; existing entries are untouched.
    assert(!table.Insert(256, &sockets[256]));
    assert(table.Size() == 256);
    assert(table.Find(0) == &sockets[0] && table.Contains(255));
    // Duplicate vports and null sockets are refused.
    assert(!table.Insert(0, &sockets[256]));
    assert(!table.Insert(256, nullptr));
    // Remove requires the exact owner, then frees a slot for a new registration.
    assert(!table.Remove(0, nullptr));
    assert(table.Remove(0, &sockets[0]));
    assert(table.Size() == 255 && !table.Contains(0));
    assert(table.Insert(256, &sockets[256]));
    assert(table.Size() == 256 && table.Find(256) == &sockets[256]);
}

void TestByteBudgetReservation() {
    P2PByteBudget budget(20);
    {
        auto reservation = budget.Reserve(10);
        assert(reservation.Active() && reservation.Bytes() == 10);
        assert(budget.Used() == 10);
    }
    // Destructor returns an uncommitted reservation.
    assert(budget.Used() == 0);

    {
        auto reservation = budget.Reserve(10);
        assert(reservation.Active());
        reservation.Commit(); // the queued bytes now own the charge
        assert(!reservation.Active());
        assert(budget.Used() == 10);
        budget.Release(10);
    }
    assert(budget.Used() == 0);

    // A failed reserve is inactive and changes nothing.
    {
        auto reservation = budget.Reserve(21);
        assert(!reservation.Active());
        assert(budget.Used() == 0);
    }

    // Movement transfers the release responsibility exactly once.
    {
        auto first = budget.Reserve(5);
        auto second = std::move(first);
        assert(!first.Active() && second.Active() && budget.Used() == 5);
        second.Commit();
        budget.Release(5);
    }
    assert(budget.Used() == 0);
}

} // namespace

int main() {
    TestSingleQueue();
    TestAggregateSet();
    TestPreflight();
    TestByteBudget();
    TestByteBudgetReservation();
    TestVirtualSocketTable();
    std::printf("p2p budget RAII + 256-socket cap: ok\n");
    std::puts("p2p queue bounds: ok");
    return 0;
}
