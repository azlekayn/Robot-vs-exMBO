// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "p2p_relay_policy.h"
#include "runtime_desync_check.h"

namespace Libraries::Net {

// Internal queues behind the P2P socket. Each one is drained by one receive thread:
// Signaling by NpSignaling, Control by the NpSignaling control loop, Matching2 by the matching2
// handshake/relay worker, StateHash by the same worker (a log-only desync check).
enum class InternalChannel {
    Signaling,
    Control,
    Matching2,
    StateHash,
};

// matching2 control subtype for one peer state-hash sample (desync check v1). It shares the
// SHAD magic and is invisible to the guest.
constexpr std::uint8_t kStateHashType = 0x25;

// The SHAD payload is exactly 5 (magic + type) + the 12-byte body; the carrier's 4-byte vport
// header is added by SendFrame, so the datagram is EXMBO_DESYNC_WIRE_SIZE_V1 = 21 bytes. The
// receiver sees the payload (vport header already stripped), so both sides compare 17, never a
// fixed wire total (R2 B1). Any other size is refused before a parser sees it.
constexpr std::size_t kStateHashBodyOffset = 5;
constexpr std::size_t kStateHashPayloadSize =
    kStateHashBodyOffset + static_cast<std::size_t>(EXMBO_DESYNC_BODY_SIZE);
static_assert(EXMBO_DESYNC_BODY_SIZE == 12, "the C sample body must stay 12 bytes");
static_assert(kStateHashPayloadSize == 17, "SHAD payload is 5 + 12 = 17 bytes");
static_assert(kStateHashPayloadSize + 4 == EXMBO_DESYNC_WIRE_SIZE_V1,
              "the vport header is the only bytes SendFrame adds");

constexpr bool IsStateHashPayloadSize(std::size_t size) {
    return size == kStateHashPayloadSize;
}

// One payload, one place: the send path and the size test build the exact bytes the receive
// side parses. `out` must hold kStateHashPayloadSize bytes; every byte is written.
inline void BuildStateHashPayload(const ExmboDesyncSample& sample, std::uint8_t* out) {
    out[0] = 'S';
    out[1] = 'H';
    out[2] = 'A';
    out[3] = 'D';
    out[4] = kStateHashType;
    std::memcpy(out + kStateHashBodyOffset, &sample, EXMBO_DESYNC_BODY_SIZE);
}

// Routes a signaling-vport (0xFFFF) payload to the queue its owner reads. matching2 handshake,
// link report and relay assignment all go to Matching2; the NpSignaling control type (0x10) goes
// to Control; state-hash samples get their own queue so a hash burst (or a hostile sender) can
// never evict a handshake; everything else (STUN echo, NpSignaling 0x05/0x06/0x07) goes to
// Signaling. Classifying only by SHAD magic and 0x21 left 0x23/0x24 in the signaling queue,
// where the NpSignaling receive thread logged them as "unexpected SHAD packet" and dropped them.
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
    if (P2PRelayPolicy::HasMatching2Magic(payload, size) && payload[4] == kStateHashType) {
        return InternalChannel::StateHash;
    }
    // NpSignaling SignalingPacketType::Control.
    if (P2PRelayPolicy::HasMatching2Magic(payload, size) && payload[4] == 0x10) {
        return InternalChannel::Control;
    }
    return InternalChannel::Signaling;
}

} // namespace Libraries::Net
