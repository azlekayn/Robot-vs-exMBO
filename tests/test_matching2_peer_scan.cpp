// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Regression for the matching2 handshake-worker teardown race.
//
// rc9 shipped builds crashed at exmbonet.dll+0x169507 (Matching2HandshakeThreadMain, libc++
// __tree_is_left_child) while three clients sat at "synchronizing". The worker walked
// ContextObject::peers with the unresolved-endpoint retry loop running, while reply handling,
// room-member events and leave/teardown erased or cleared the same map on other threads, so its
// iterator followed a freed tree node.
//
// The worker now copies the due peers with ScanMatching2Peers() under ContextObject::mutex and
// every peer/room mutator takes that lock (ContextObject::Reset included). This test pins the
// contract without linking the module:
//   * the scan copies due peers, so a later erase cannot change what the worker will send;
//   * timed-out peers are marked inactive in the context and reported once;
//   * a missing/zero room yields no work instead of walking the map;
//   * scanning and Reset block while the lock is held by a teardown, i.e. a worker pass cannot
//     interleave with room_cache/peers teardown;
//   * a churn loop alternating Reset() with scans keeps the scan consistent.
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_internal.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace Libraries::Np::NpMatching2;
using namespace std::chrono_literals;

namespace {

constexpr OrbisNpMatching2RoomId kRoom = 7;
constexpr OrbisNpMatching2RoomMemberId kSelf = 1;

std::chrono::steady_clock::time_point g_now = std::chrono::steady_clock::now();

std::int64_t NowMsAt(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}

void AddCachedRoom(ContextObject& ctx, OrbisNpMatching2RoomMemberId member) {
    ctx.room_id = kRoom;
    RoomCache& room = ctx.room_cache[kRoom];
    room = RoomCache{};
    room.room_id = kRoom;
    MemberCache mc{};
    mc.member_id = member;
    room.members[member] = mc;
}

PeerInfo PendingPeer(OrbisNpMatching2RoomMemberId member, std::chrono::milliseconds age) {
    PeerInfo peer{};
    peer.member_id = member;
    peer.status = kMatching2ConnPending;
    peer.handshake_started = true;
    // The budget is anchored on entering pending; last_attempt only paces the retry. Setting
    // both to the same instant models a peer that entered pending `age` ago and never replied.
    peer.handshake_started_ms = NowMsAt(g_now) - age.count();
    peer.last_attempt_ms = peer.handshake_started_ms;
    peer.port = static_cast<u16>(0x1000 + member);
    return peer;
}

void TestScanSnapshotAndTimeout() {
    ContextObject ctx{};
    ctx.ctx_id = 3;
    ctx.my_member_id = kSelf;
    AddCachedRoom(ctx, 2);
    for (const OrbisNpMatching2RoomMemberId member : {3, 4, 5}) {
        ctx.room_cache[kRoom].members[member] = MemberCache{};
    }

    ctx.peers[2] = PendingPeer(2, std::chrono::seconds(1));  // due, retry offer
    ctx.peers[2].sent_check = true;
    ctx.peers[2].nonce = 0x1234;
    ctx.peers[3] = PendingPeer(3, std::chrono::seconds(20)); // past the 10 s timeout
    ctx.peers[4] = PendingPeer(4, std::chrono::seconds(1));
    ctx.peers[4].handshake_started = false;                  // never started: ignored
    ctx.peers[5] = PendingPeer(5, std::chrono::seconds(1));
    ctx.peers[5].status = kMatching2ConnActive;              // established: ignored

    const Matching2PeerScan scan =
        ScanMatching2Peers(ctx, NowMsAt(g_now));
    assert(scan.room_id == kRoom);
    assert(scan.due.size() == 2);
    assert(scan.due[0].member_id == 2);
    assert(!scan.due[0].timed_out);
    assert(scan.due[0].peer.sent_check);
    assert(scan.due[0].peer.nonce == 0x1234);
    assert(scan.due[1].member_id == 3);
    assert(scan.due[1].timed_out);
    assert(ctx.peers[3].status == kMatching2ConnInactive);

    // The worker must be able to send from the copy after a leave/teardown erased the peers.
    ctx.peers.erase(2);
    ctx.peers.erase(3);
    ctx.room_cache.erase(kRoom);
    ctx.room_id = 0;
    assert(scan.due.size() == 2);
    assert(scan.due[0].member_id == 2);
    assert(scan.due[0].peer.port == static_cast<u16>(0x1000 + 2));
    assert(scan.due[1].member_id == 3);

    // A recently sent peer is not due yet.
    ContextObject fresh{};
    fresh.my_member_id = kSelf;
    AddCachedRoom(fresh, 2);
    fresh.peers[2] = PendingPeer(2, std::chrono::milliseconds(100));
    assert(ScanMatching2Peers(fresh, NowMsAt(g_now)).due.empty());
}

// A member still in the room whose server snapshot is about to expire is re-resolved before the
// 20 s gate can hide it; a linked member (direct or relay) is not (review v4-2).
void TestScanRefreshesUnlinkedMember() {
    ContextObject ctx{};
    ctx.ctx_id = 3;
    ctx.my_member_id = kSelf;
    AddCachedRoom(ctx, 2);
    const std::int64_t now = NowMsAt(g_now);
    ctx.room_cache[kRoom].members[2].addr = 0x0A000001;
    ctx.room_cache[kRoom].members[2].port = 0x1234;
    ctx.room_cache[kRoom].members[2].endpoint_seen_ms =
        now - P2PHandshakePolicy::kMemberEndpointFreshMs - 10'000;

    auto scan = ScanMatching2Peers(ctx, now);
    assert(scan.refresh.size() == 1 && scan.refresh[0] == 2);

    // A direct link needs no refresh.
    ctx.peers[2] = PendingPeer(2, std::chrono::seconds(1));
    ctx.peers[2].status = kMatching2ConnActive;
    assert(ScanMatching2Peers(ctx, now).refresh.empty());

    // A relay-only pair is linked too: the relay rule keeps it visible and no re-resolve runs.
    ctx.peers[2].status = kMatching2ConnInactive;
    ctx.relay_rules[2] = RelayRule{2, 1, now + 5'000};
    assert(ScanMatching2Peers(ctx, now).refresh.empty());
    ctx.relay_rules.clear();

    // A fresh snapshot is not refreshed early.
    ctx.room_cache[kRoom].members[2].endpoint_seen_ms = now - 1'000;
    assert(ScanMatching2Peers(ctx, now).refresh.empty());

    // The same unlinked member is pending, so its refresh is paced by the last resolve.
    ctx.room_cache[kRoom].members[2].endpoint_seen_ms = now - 30'000;
    ctx.peers[2].last_resolve_ms = now - 1'000;
    assert(ScanMatching2Peers(ctx, now).refresh.empty());
}

void TestScanWithoutCachedRoom() {
    ContextObject ctx{};
    ctx.my_member_id = kSelf;
    ctx.room_id = 0;
    ctx.peers[2] = PendingPeer(2, std::chrono::seconds(20));
    assert(ScanMatching2Peers(ctx, NowMsAt(g_now)).due.empty());

    ctx.room_id = kRoom; // room_id set but no room_cache entry: also no work
    assert(ScanMatching2Peers(ctx, NowMsAt(g_now)).due.empty());
    assert(ctx.peers[2].status == kMatching2ConnPending);
}

void TestScanAndResetTakeTheContextLock() {
    ContextObject ctx{};
    ctx.my_member_id = kSelf;
    AddCachedRoom(ctx, 2);
    ctx.peers[2] = PendingPeer(2, std::chrono::seconds(20));

    std::atomic<bool> scan_done{false};
    std::atomic<bool> reset_done{false};
    {
        std::unique_lock<std::recursive_mutex> teardown(ctx.mutex);
        std::thread scanner([&] {
            (void)ScanMatching2Peers(ctx, NowMsAt(g_now));
            scan_done.store(true);
        });
        std::thread resetter([&] {
            ctx.Reset();
            reset_done.store(true);
        });
        std::this_thread::sleep_for(50ms);
        // A worker pass and a context teardown must both wait for the lock, so neither can run
        // while a room_cache/peers mutation is in flight.
        assert(!scan_done.load());
        assert(!reset_done.load());
        teardown.unlock();
        scanner.join();
        resetter.join();
    }
    assert(scan_done.load());
    assert(reset_done.load());
}

void TestResetChurnAgainstScan() {
    ContextObject ctx{};
    ctx.my_member_id = kSelf;
    AddCachedRoom(ctx, 2);
    ctx.peers[2] = PendingPeer(2, std::chrono::seconds(20));

    std::atomic<bool> stop{false};
    std::thread scanner([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const Matching2PeerScan scan =
                ScanMatching2Peers(ctx, NowMsAt(g_now));
            for (const auto& due : scan.due) {
                assert(due.member_id == 2 || due.member_id == 3);
            }
        }
    });

    for (int i = 0; i < 2000; ++i) {
        // ContextObject::Reset is the leave/destroy teardown the worker races with. Production
        // repopulates the context under the same lock (Reset itself takes it recursively).
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        ctx.Reset();
        ctx.ctx_id = 3;
        ctx.my_member_id = kSelf;
        AddCachedRoom(ctx, 2);
        ctx.room_cache[kRoom].members[3] = MemberCache{};
        ctx.peers[2] = PendingPeer(2, std::chrono::seconds(20));
        ctx.peers[3] = PendingPeer(3, std::chrono::minutes(1));
    }

    stop.store(true, std::memory_order_release);
    scanner.join();
    assert(ctx.room_id == kRoom);
}

} // namespace

int main() {
    TestScanSnapshotAndTimeout();
    TestScanRefreshesUnlinkedMember();
    TestScanWithoutCachedRoom();
    TestScanAndResetTakeTheContextLock();
    TestResetChurnAgainstScan();
    std::printf("PASS: matching2 peer scan snapshots peers and serializes teardown\n");
    return 0;
}
