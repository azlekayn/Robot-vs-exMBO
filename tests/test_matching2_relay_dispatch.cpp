// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Regression for the 2026-12-06 live relay test: the P2P internal-channel classifier sent SHAD
// link reports (0x23) and relay assignments (0x24) to the NpSignaling queue, so the NpSignaling
// receive thread logged "unexpected SHAD packet type=35/36" and dropped them; the matching2
// relay worker only read the Matching2 queue and never saw a link report. The relay therefore
// never selected a candidate.
//
// This drives the same factored decisions the real receive paths use:
//   * ClassifyInternalDatagram (P2P socket -> internal queue),
//   * ClassifySignalingReceive (NpSignaling ReceiveThreadMain's type switch),
//   * DispatchMatching2Control (the handler branch the matching2 worker and the forwarding path
//     use).
// Every relay control type must route to Matching2 and its own handler, and must not be
// classified as unexpected.
#include "../gpu/bbnet/shadps4/core/libraries/network/p2p_internal_channel.h"
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_internal.h"
#include "../gpu/bbnet/shadps4/core/libraries/np/np_signaling/np_signaling_receive.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using Libraries::Net::ClassifyInternalDatagram;
using Libraries::Net::InternalChannel;
using Libraries::Np::NpSignaling::ClassifySignalingReceive;
using Libraries::Np::NpSignaling::SignalingReceiveKind;
using P2PRelayPolicy::Matching2Control;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

#define CHECK(expr) Check((expr), #expr)

std::vector<std::uint8_t> HandshakePacket() {
    // The matching2 handshake wire size (Matching2HandshakePacket, static_assert in the .cpp).
    std::vector<std::uint8_t> packet(0x32, 0);
    std::memcpy(packet.data(), "SHAD", 4);
    packet[4] = P2PRelayPolicy::kMatching2HandshakeType;
    return packet;
}

std::vector<std::uint8_t> LinkReportPacket(std::uint16_t entries) {
    std::vector<std::uint8_t> packet(sizeof(Libraries::Np::NpMatching2::LinkReportHeader) +
                                     entries * sizeof(Libraries::Np::NpMatching2::LinkReportEntry));
    Libraries::Np::NpMatching2::LinkReportHeader header{};
    header.count = entries;
    std::memcpy(packet.data(), &header, sizeof(header));
    for (std::uint16_t i = 0; i < entries; ++i) {
        Libraries::Np::NpMatching2::LinkReportEntry entry{};
        entry.member_id = static_cast<std::uint16_t>(i + 1);
        entry.active = 1;
        std::memcpy(packet.data() + sizeof(header) + i * sizeof(entry), &entry, sizeof(entry));
    }
    return packet;
}

std::vector<std::uint8_t> RelayAssignPacketBytes() {
    Libraries::Np::NpMatching2::RelayAssignPacket assign{};
    assign.assigner = 4;
    assign.src_member = 3;
    assign.dst_member = 5;
    assign.relay_member = 2;
    assign.ttl_seconds = 30;
    std::vector<std::uint8_t> packet(sizeof(assign));
    std::memcpy(packet.data(), &assign, sizeof(assign));
    return packet;
}

void CheckRelayType(const char* name, const std::vector<std::uint8_t>& packet,
                    Matching2Control expected) {
    CHECK(P2PRelayPolicy::ClassifyMatching2Control(packet.data(), packet.size()) == expected);
    // The P2P socket must put it in the queue the matching2 worker reads, never Signaling.
    CHECK(ClassifyInternalDatagram(packet.data(), packet.size()) == InternalChannel::Matching2);
    // The NpSignaling receive thread must forward it, not report "unexpected".
    CHECK(ClassifySignalingReceive(packet.data(), packet.size()) ==
          SignalingReceiveKind::kMatching2);

    int handshake = 0;
    int link_report = 0;
    int relay_assign = 0;
    const bool handled = P2PRelayPolicy::DispatchMatching2Control(
        packet.data(), packet.size(), [&] { ++handshake; }, [&] { ++link_report; },
        [&] { ++relay_assign; });
    CHECK(handled);
    switch (expected) {
    case Matching2Control::kHandshake:
        CHECK(handshake == 1 && link_report == 0 && relay_assign == 0);
        break;
    case Matching2Control::kLinkReport:
        CHECK(handshake == 0 && link_report == 1 && relay_assign == 0);
        break;
    case Matching2Control::kRelayAssign:
        CHECK(handshake == 0 && link_report == 0 && relay_assign == 1);
        break;
    case Matching2Control::kNone:
        CHECK(false);
        break;
    }
    std::printf("ok: %s routed to its matching2 handler\n", name);
}

} // namespace

int main() {
    CheckRelayType("handshake 0x21", HandshakePacket(), Matching2Control::kHandshake);
    // The live logs carried exactly these three link-report sizes (1/2/3 entries).
    CheckRelayType("link report 0x23 (1 entry)", LinkReportPacket(1),
                   Matching2Control::kLinkReport);
    CheckRelayType("link report 0x23 (2 entries)", LinkReportPacket(2),
                   Matching2Control::kLinkReport);
    CheckRelayType("link report 0x23 (3 entries)", LinkReportPacket(3),
                   Matching2Control::kLinkReport);
    CheckRelayType("relay assignment 0x24", RelayAssignPacketBytes(),
                   Matching2Control::kRelayAssign);

    // An unknown SHAD type is not ours: it still goes to Signaling and is reported unexpected.
    std::vector<std::uint8_t> unknown(28, 0);
    std::memcpy(unknown.data(), "SHAD", 4);
    unknown[4] = 0x99;
    CHECK(P2PRelayPolicy::ClassifyMatching2Control(unknown.data(), unknown.size()) ==
          Matching2Control::kNone);
    CHECK(ClassifyInternalDatagram(unknown.data(), unknown.size()) ==
          InternalChannel::Signaling);
    CHECK(ClassifySignalingReceive(unknown.data(), unknown.size()) ==
          SignalingReceiveKind::kUnexpected);

    // A non-SHAD datagram is still dropped by the signaling path, and a 6-byte STUN echo still
    // takes the STUN branch (not matching2).
    std::vector<std::uint8_t> non_shad(10, 0x5A);
    CHECK(ClassifySignalingReceive(non_shad.data(), non_shad.size()) ==
          SignalingReceiveKind::kDropNonShad);
    std::vector<std::uint8_t> stun(6, 0);
    CHECK(ClassifySignalingReceive(stun.data(), stun.size()) == SignalingReceiveKind::kStunEcho);

    if (failures == 0) {
        std::printf("PASS: matching2 relay control datagrams route to the matching2 handlers\n");
    }
    return failures == 0 ? 0 : 1;
}
