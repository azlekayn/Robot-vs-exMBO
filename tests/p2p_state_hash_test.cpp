// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Queue isolation for the desync check's 0x25 samples (design §4.4, review C2; test check 10a):
// a 0x25 flood must stay inside its own 64-packet / 64 KiB queue, evict only itself, and a
// handshake pushed immediately afterwards must still land in the shared matching2 queue.
//
// Header-only: it exercises the same p2p_queue.h / p2p_internal_channel.h the transport uses.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "p2p_internal_channel.h"
#include "p2p_queue.h"
#include "p2p_relay_policy.h"
#include "p2p_state_hash_rate.h"

namespace {

struct Packet {
    std::uint32_t id = 0;
    std::array<std::uint8_t, 24> bytes{};
};

int failures = 0;

void Check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        ++failures;
    }
}

using namespace Libraries::Net;

} // namespace

int main() {
    // The shared channels keep their shipped limits; the state hash has its own, smaller one.
    P2PBoundedQueueSet<Packet, 3> shared{kP2PInternalQueueLimits, kP2PInternalAggregateLimits};
    const P2PQueueLimits hash_limits{64, 64u * 1024u};
    P2PBoundedQueue<Packet> hash{hash_limits};

    // 4000 samples/s for one second, as the hostile-member case in the design.
    std::uint64_t accepted = 0;
    for (std::uint32_t i = 0; i < 4000; ++i) {
        Packet p{};
        p.id = i;
        p.bytes.fill(0x5a);
        if (hash.Push(p, sizeof(Packet))) {
            ++accepted;
        }
    }
    Check(hash.Size() <= hash_limits.max_packets, "state-hash flood is bounded by packet count");
    Check(hash.Bytes() <= hash_limits.max_bytes, "state-hash flood is bounded by bytes");
    Check(hash.Size() == hash_limits.max_packets, "state-hash queue is full, newest kept");
    Check(hash.Front().id == 4000 - hash_limits.max_packets,
          "oldest samples were evicted, not the newest");
    Check(accepted == 4000, "accepted accounting is per eviction, never a growing queue");
    Check(shared.TotalPackets() == 0, "the flood never entered the shared channels");
    Check(shared.TotalBytes() == 0, "the flood allocated no shared-channel bytes");

    // A handshake sent immediately after the flood still lands, in its own channel.
    Packet handshake{};
    handshake.id = 0xfeed;
    Check(shared.Push(static_cast<std::size_t>(InternalChannel::Matching2), handshake,
                      sizeof(Packet)),
          "handshake after the flood is accepted");
    Check(shared.Size(static_cast<std::size_t>(InternalChannel::Matching2)) == 1,
          "handshake sits in the matching2 channel");
    Check(!shared.Empty(static_cast<std::size_t>(InternalChannel::Matching2)),
          "matching2 channel is not empty");
    Check(shared.Front(static_cast<std::size_t>(InternalChannel::Matching2)).id == 0xfeed,
          "the queued packet is the handshake");
    Check(hash.Size() == hash_limits.max_packets, "the handshake did not evict a sample");

    // R2 B1: one payload size, defined once; the send writes exactly those bytes and the
    // receive refuses every other size. The 4-byte vport header is the only extra byte on the
    // wire and is added by SendFrame, so the parser's unit is 17.
    static_assert(kStateHashPayloadSize == kStateHashBodyOffset + EXMBO_DESYNC_BODY_SIZE,
                  "payload is the SHAD header plus the body");
    static_assert(kStateHashPayloadSize == 17, "17-byte SHAD payload");
    Check(IsStateHashPayloadSize(17), "a 17-byte payload is accepted");
    Check(!IsStateHashPayloadSize(16), "a 16-byte payload is refused");
    Check(!IsStateHashPayloadSize(18), "an 18-byte payload is refused");
    Check(!IsStateHashPayloadSize(21), "the 21-byte wire total is not the payload size");

    ExmboDesyncSample sent{};
    sent.seq = 0x1234;
    sent.frame_lo = 0xabcd;
    sent.kind = EXMBO_DESYNC_KIND_V1;
    sent.layout_ver = EXMBO_DESYNC_LAYOUT_VER;
    sent.title_tag = 0x47;
    sent.hash32 = 0xdeadbeef;
    std::uint8_t built[kStateHashPayloadSize + 4];
    std::memset(built, 0xAA, sizeof(built));
    BuildStateHashPayload(sent, built);
    bool all_written = true;
    for (std::size_t i = 0; i < kStateHashPayloadSize; ++i) {
        if (built[i] == 0xAA) {
            all_written = false;
        }
    }
    Check(all_written, "every payload byte is written (no uninitialised tail)");
    Check(built[kStateHashPayloadSize] == 0xAA && built[kStateHashPayloadSize + 3] == 0xAA,
          "nothing is written past the payload");
    Check(built[0] == 'S' && built[1] == 'H' && built[2] == 'A' && built[3] == 'D' &&
              built[4] == kStateHashType,
          "payload header is SHAD + 0x25");
    ExmboDesyncSample parsed{};
    std::memcpy(&parsed, built + kStateHashBodyOffset, EXMBO_DESYNC_BODY_SIZE);
    Check(parsed.seq == sent.seq && parsed.frame_lo == sent.frame_lo &&
              parsed.kind == sent.kind && parsed.layout_ver == sent.layout_ver &&
              parsed.title_tag == sent.title_tag && parsed.hash32 == sent.hash32,
          "the 12-byte body round-trips exactly");

    // Classification: the subtype decides the queue, and a bad magic stays signaling.
    const std::uint8_t state_hash[] = {'S', 'H', 'A', 'D', kStateHashType, 0, 0, 0, 0, 0, 0,
                                       0,   0,   0,   0,   0,   0};
    const std::uint8_t handshake_magic[] = {'S', 'H', 'A', 'D', 0x21};
    const std::uint8_t stun_echo[] = {0, 0, 0, 0, 0, 0};
    const std::uint8_t bad_magic[] = {'S', 'H', 'A', 'X', kStateHashType};
    Check(ClassifyInternalDatagram(state_hash, sizeof(state_hash)) == InternalChannel::StateHash,
          "0x25 routes to the state-hash queue");
    Check(ClassifyInternalDatagram(handshake_magic, sizeof(handshake_magic)) ==
              InternalChannel::Matching2,
          "0x21 still routes to matching2");
    Check(ClassifyInternalDatagram(stun_echo, sizeof(stun_echo)) == InternalChannel::Signaling,
          "a magic-less packet stays signaling");
    Check(ClassifyInternalDatagram(bad_magic, sizeof(bad_magic)) == InternalChannel::Signaling,
          "0x25 without the SHAD magic stays signaling");

    // R2 round-4 nit 1: the receive budget. Two member ids that map to the same slot (32 slots)
    // share that slot's 4/s; a member change never resets it, so alternating ids cannot give
    // each other an unlimited stream.
    std::array<P2PStateHashRate::Slot, 32> slots{};
    auto allows = [&slots](std::uint16_t member, std::uint64_t now_ms) {
        return P2PStateHashRate::Allows(slots[member % slots.size()], member, now_ms);
    };
    int collided_accepted = 0;
    for (int i = 0; i < 8; ++i) {
        const std::uint16_t id = (i & 1) ? 33 : 1; // 1 and 33 share slot 1
        if (allows(id, 1000)) {
            ++collided_accepted;
        }
    }
    Check(collided_accepted == static_cast<int>(P2PStateHashRate::kReceivePerSecond),
          "colliding member ids share one 4/s budget (no unlimited stream)");
    Check(allows(2, 1000), "another slot is unaffected by the collision");
    Check(allows(1, 2000), "the budget re-arms after the 1 s window");
    Check(allows(33, 3000) && allows(1, 3000) && allows(33, 3000) && allows(1, 3000) &&
              !allows(33, 3000),
          "the re-armed window is shared too");

    // The member gate the transport uses: FindMemberByEndpoint is what MemberForEndpoint
    // consults (exact endpoint, never a zero/unknown one), so a stranger never becomes a member.
    const P2PRelayPolicy::MemberEntry members[] = {
        {5, 0x0a000001u, 5000, true},
        {6, 0x0a000002u, 6000, false},
    };
    P2PRelayPolicy::Snapshot snapshot{};
    snapshot.self_member = 1;
    snapshot.members = members;
    snapshot.member_count = std::size(members);
    const auto* member = P2PRelayPolicy::FindMemberByEndpoint(snapshot, 0x0a000001u, 5000);
    Check(member != nullptr && member->id == 5, "a known member endpoint passes the gate");
    Check(P2PRelayPolicy::FindMemberByEndpoint(snapshot, 0x0a000009u, 5000) == nullptr,
          "a stranger address is refused by the member gate");
    Check(P2PRelayPolicy::FindMemberByEndpoint(snapshot, 0x0a000001u, 0) == nullptr,
          "an unknown port is refused by the member gate");

    if (failures) {
        std::printf("p2p-state-hash-test: FAIL (%d)\n", failures);
        return 1;
    }
    std::printf("p2p-state-hash-test: PASS\n");
    return 0;
}
