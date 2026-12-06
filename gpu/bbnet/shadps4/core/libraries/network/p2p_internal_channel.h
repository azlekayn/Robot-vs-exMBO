// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include "p2p_relay_policy.h"

namespace Libraries::Net {

// Internal queues behind the P2P socket. Each one is drained by one receive thread:
// Signaling by NpSignaling, Control by the NpSignaling control loop, Matching2 by the matching2
// handshake/relay worker.
enum class InternalChannel {
    Signaling,
    Control,
    Matching2,
};

// Routes a signaling-vport (0xFFFF) payload to the queue its owner reads. matching2 handshake,
// link report and relay assignment all go to Matching2; the NpSignaling control type (0x10) goes
// to Control; everything else (STUN echo, NpSignaling 0x05/0x06/0x07) goes to Signaling.
// Classifying only by SHAD magic and 0x21 left 0x23/0x24 in the signaling queue, where the
// NpSignaling receive thread logged them as "unexpected SHAD packet" and dropped them.
constexpr InternalChannel ClassifyInternalDatagram(const std::uint8_t* payload,
                                                   std::size_t size) {
    switch (P2PRelayPolicy::ClassifyMatching2Control(payload, size)) {
    case P2PRelayPolicy::Matching2Control::kHandshake:
    case P2PRelayPolicy::Matching2Control::kLinkReport:
    case P2PRelayPolicy::Matching2Control::kRelayAssign:
        return InternalChannel::Matching2;
    case P2PRelayPolicy::Matching2Control::kNone:
        break;
    }
    // NpSignaling SignalingPacketType::Control.
    if (P2PRelayPolicy::HasMatching2Magic(payload, size) && payload[4] == 0x10) {
        return InternalChannel::Control;
    }
    return InternalChannel::Signaling;
}

} // namespace Libraries::Net
