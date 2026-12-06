// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include "core/libraries/network/p2p_relay_policy.h"

namespace Libraries::Np::NpSignaling {

// What the NpSignaling receive thread should do with one datagram. The relay control types
// (matching2 handshake/link report/assignment) must be handed to the matching2 dispatcher
// instead of being logged as an unexpected signaling packet.
enum class SignalingReceiveKind : std::uint8_t {
    kNone = 0,
    kStunEcho,
    kEchoPing,
    kEchoPong,
    kHandshake,
    kMatching2,
    kDropNonShad,
    kUnexpected,
};

constexpr std::size_t kStunEchoSize = 6;
constexpr std::size_t kEchoPingSize = 17;
constexpr std::size_t kEchoPongSize = 17;
constexpr std::size_t kSignalingHandshakeSize = 0x3e;

constexpr bool HasShadMagic(const std::uint8_t* data, std::size_t size) {
    return size >= 5 && data[0] == 'S' && data[1] == 'H' && data[2] == 'A' && data[3] == 'D';
}

// The factored type switch from ReceiveThreadMain. Kept pure so every relay packet type can be
// driven through the real decision without sockets or the emulator.
constexpr SignalingReceiveKind ClassifySignalingReceive(const std::uint8_t* data,
                                                        std::size_t size) {
    // A 6-byte datagram is the STUN echo; it has no SHAD magic.
    if (size == kStunEchoSize) {
        return SignalingReceiveKind::kStunEcho;
    }
    if (!HasShadMagic(data, size)) {
        return SignalingReceiveKind::kDropNonShad;
    }
    const std::uint8_t type = data[4];
    if (size == kEchoPingSize && type == 0x05) { // SignalingPacketType::EchoPing
        return SignalingReceiveKind::kEchoPing;
    }
    if (size == kEchoPongSize && type == 0x06) { // SignalingPacketType::EchoPong
        return SignalingReceiveKind::kEchoPong;
    }
    if (size == kSignalingHandshakeSize && type == 0x07) { // SignalingPacketType::Handshake
        return SignalingReceiveKind::kHandshake;
    }
    if (P2PRelayPolicy::ClassifyMatching2Control(data, size) !=
        P2PRelayPolicy::Matching2Control::kNone) {
        return SignalingReceiveKind::kMatching2;
    }
    return SignalingReceiveKind::kUnexpected;
}

} // namespace Libraries::Np::NpSignaling
