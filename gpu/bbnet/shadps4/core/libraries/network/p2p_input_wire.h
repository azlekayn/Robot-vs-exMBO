// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The gated send-side wire format, kept header-only so the real product and the unit gate run the
// same code (R3 pass-2 must-fix 1/2). p2p_sockets.cpp's InputPrepareFrames calls PrepareFrames();
// nothing here touches a socket, a clock or the guest.
//
//   [u16 ordinal][u16 flags][body] is one gated message. A send carries the current message and
//   the two previous ones, each with its own ordinal, so one lost datagram is covered by the next.
//   The documented 0x144-byte battle mirror is the only unordered stream: it carries its own
//   frame-indexed redundancy and is delivered untouched with kFlagUnordered. Everything else on a
//   game vport is ordered whatever its size - a size cutoff would classify the measured 87/88 B
//   guest message itself as unordered and make the ordered plane inert (R3 F3).
//
// A NACK is [our vport][peer vport][u16 ordinal][u16 flags = kFlagNack]; a retransmit is the same
// header with flags 0 and the body from the sender's bounded history.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "p2p_input_channel.h"

namespace P2PInputWire {

inline constexpr std::size_t kHeader = 4;

inline bool IsUnordered(std::size_t len, std::size_t mirror_size) {
    return len == mirror_size;
}

// One framed message with no vport header: [u16 ordinal][u16 flags][body]. This is exactly what
// a relay body is (the SRY1 wrapper supplies the identities and the destination vport).
inline std::vector<std::uint8_t> Body(std::uint16_t ordinal, std::uint16_t flags,
                                     const void* body, std::size_t len) {
    std::vector<std::uint8_t> frame(kHeader + len);
    std::memcpy(frame.data(), &ordinal, sizeof(ordinal));
    std::memcpy(frame.data() + sizeof(ordinal), &flags, sizeof(flags));
    if (len != 0 && body != nullptr) {
        std::memcpy(frame.data() + kHeader, body, len);
    }
    return frame;
}

inline void AppendFrame(std::vector<std::vector<std::uint8_t>>& frames, std::uint16_t ordinal,
                        std::uint16_t flags, const void* body, std::size_t len) {
    frames.push_back(Body(ordinal, flags, body, len));
}

// Build one send's frames: the current message plus the two previous ones. A mirror message is a
// single unordered frame and does not touch the previous state. `flags` is applied to every frame
// of this send (the product passes 0, or kFlagUnordered for the mirror).
inline void PrepareFrames(std::uint16_t ordinal, std::uint16_t flags, const void* data,
                          std::size_t len, std::size_t mirror_size,
                          const std::array<std::vector<std::uint8_t>, 2>& previous,
                          const std::array<std::uint16_t, 2>& previous_ordinal,
                          std::size_t previous_count,
                          std::vector<std::vector<std::uint8_t>>& frames) {
    if (IsUnordered(len, mirror_size)) {
        AppendFrame(frames, 0, flags, data, len);
        return;
    }
    AppendFrame(frames, ordinal, flags, data, len);
    for (std::size_t i = 0; i < previous_count && i < previous.size(); ++i) {
        AppendFrame(frames, previous_ordinal[i], flags, previous[i].data(), previous[i].size());
    }
}

inline std::vector<std::uint8_t> DataFrame(std::uint16_t our_vport, std::uint16_t peer_vport,
                                           std::uint16_t ordinal, std::uint16_t flags,
                                           const void* body, std::size_t len) {
    std::vector<std::uint8_t> frame(2 * sizeof(std::uint16_t) + kHeader + len);
    std::memcpy(frame.data(), &our_vport, sizeof(our_vport));
    std::memcpy(frame.data() + sizeof(our_vport), &peer_vport, sizeof(peer_vport));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t), &ordinal, sizeof(ordinal));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + sizeof(ordinal), &flags,
                sizeof(flags));
    if (len != 0 && body != nullptr) {
        std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + kHeader, body, len);
    }
    return frame;
}

inline std::vector<std::uint8_t> NackFrame(std::uint16_t our_vport, std::uint16_t peer_vport,
                                           std::uint16_t ordinal) {
    return DataFrame(our_vport, peer_vport, ordinal,
                     Libraries::Net::P2PInputChannel::kFlagNack, nullptr, 0);
}

// The 4-byte body of a relay-carried reverse request: no vports (the SRY1 header and the frame's
// destination vport carry the identities), exactly [ordinal][kFlagNack]. This is the same body
// the direct NACK is built from, minus the direct leg's vport header.
inline std::vector<std::uint8_t> NackBody(std::uint16_t ordinal) {
    return Body(ordinal, Libraries::Net::P2PInputChannel::kFlagNack, nullptr, 0);
}

// Strict on both fields: a reverse request is four bytes and the NACK flag alone. The product
// calls this on every relay body and on every direct payload before it answers, so an
// over-length or multi-flag "NACK" can neither be answered nor reach the guest.
inline bool IsNackBody(const std::uint8_t* body, std::size_t size) {
    if (body == nullptr || size != kHeader) {
        return false;
    }
    std::uint16_t flags = 0;
    std::memcpy(&flags, body + sizeof(std::uint16_t), sizeof(flags));
    return flags == Libraries::Net::P2PInputChannel::kFlagNack;
}

// The ordinal of a body that passed IsNackBody (undefined for any other body).
inline std::uint16_t NackOrdinal(const std::uint8_t* body) {
    std::uint16_t ordinal = 0;
    if (body == nullptr) {
        return 0;
    }
    std::memcpy(&ordinal, body, sizeof(ordinal));
    return ordinal;
}

} // namespace P2PInputWire
