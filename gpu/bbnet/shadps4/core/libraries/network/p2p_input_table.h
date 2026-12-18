// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The two admission rules of the ordered input plane, kept header-only so they are unit-tested
// without a socket (R2 H1):
//
//   * a *new* channel (peer endpoint + vport) is admitted only while the table is below its cap;
//     an *existing* channel is always available, whatever the table size. The cap was checked
//     before the lookup, so a full table used to refuse a datagram that already had a channel -
//     and the caller then handed the guest the [ordinal][flags] prefix as part of its key.
//   * a datagram is "framed" when it is long enough to carry that prefix. Only a *short* payload
//     may take the legacy path; a parsed frame that cannot be delivered is dropped, never passed
//     to the guest with the prefix attached.
//
// Refusal is therefore a drop (counted), not a fallback. That is the rule the transport applies in
// p2p_sockets.cpp; the unit gate drives the same predicate with 128 distinct vports from one peer.

#include <cstddef>
#include <cstdint>

namespace P2PInputTable {

// Whether a channel for this key may be used now. `existing` means the exact key is already in the
// table; `size` is the current number of channels and `capacity` the hard cap. `dest_socket` is
// false when no local game socket owns the destination vport: a relayed frame names its dest vport
// in the relay header, so a granted relay could otherwise create channels for vports no game
// socket owns and fill the table (R2 pass-2 H1). A frame for a socketless vport is refused even
// when the table is empty; it is dropped and counted, never delivered or turned into a channel.
inline bool Admit(std::size_t size, std::size_t capacity, bool existing, bool dest_socket = true) {
    return dest_socket && (existing || size < capacity);
}

// A payload long enough to hold [u16 ordinal][u16 flags] is a framed game message. Anything
// shorter predates the frame (a pre-compat peer, which the sign-in gate refuses anyway).
inline bool Framed(std::size_t payload_size, std::size_t header_size) {
    return payload_size >= header_size;
}

} // namespace P2PInputTable
