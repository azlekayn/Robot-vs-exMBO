// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Source rules for the P2P internal plane (vport 0xFFFF, NpSignaling/matching2).
//
// Review R2 (2026-12-13, item 1) found the plane accepted payloads from any sender before the
// N001 allowlist: a 6-byte STUN echo rewrote our advertised endpoint, an echo ping was reflected
// to a spoofed source, and the 0x07/0x10 handlers ran on an online-id string alone. The fix is
// per class, not a blanket member gate: the signaling handshake *establishes* membership, so it
// runs before a roster is complete. Every rule here is header-only and pure so the receive-side
// decisions can be unit-tested without sockets or the emulator.
//
// All addresses and ports are network byte order, exactly as they arrive from the transport.
// A rule never drops by aborting or exiting: the caller counts the drop and continues.

#include <cstddef>
#include <cstdint>

namespace NpSignalingSourcePolicy {

inline constexpr bool EndpointMatches(std::uint32_t addr_a, std::uint16_t port_a,
                                      std::uint32_t addr_b, std::uint16_t port_b) {
    return addr_a != 0 && port_a != 0 && addr_a == addr_b && port_a == port_b;
}

// STUN echo (6 bytes, no SHAD magic). The reply carries no transaction id, so the outstanding
// ping is the transaction: accept one echo from the exact server endpoint that ping went to and
// only until its deadline. Nothing unsolicited, nothing replayed after the ping was answered.
inline constexpr std::uint64_t kStunEchoTimeoutUs = 10'000'000;

inline constexpr bool StunEchoAccepted(std::uint32_t expected_addr, std::uint16_t expected_port,
                                       bool pending, std::uint64_t now_us,
                                       std::uint64_t deadline_us, std::uint32_t from_addr,
                                       std::uint16_t from_port) {
    return pending && now_us <= deadline_us &&
           EndpointMatches(expected_addr, expected_port, from_addr, from_port);
}

struct Endpoint {
    std::uint32_t addr{0};
    std::uint16_t port{0};
};

// Echo ping/pong are only exchanged with an endpoint we already hold: a connection's peer
// endpoint, or the matching server. Anything else must not be reflected to.
inline bool AnyEndpointMatches(const Endpoint* endpoints, std::size_t count,
                               std::uint32_t from_addr, std::uint16_t from_port) {
    for (std::size_t i = 0; i < count; ++i) {
        if (EndpointMatches(endpoints[i].addr, endpoints[i].port, from_addr, from_port)) {
            return true;
        }
    }
    return false;
}

// 0x07 handshake and 0x10 control: the source IP must be the address we already hold for the
// claimed online id, or the matching server (the server-mediated path). Address only, because
// symmetric CGNAT changes the port toward us and never the public IP - the same rule matching2
// applies with P2PRewritePolicy::SourceIpMatches.
inline constexpr bool SourceIpTrusted(std::uint32_t held_addr, std::uint32_t server_addr,
                                      std::uint32_t from_addr) {
    if (from_addr == 0) {
        return false;
    }
    if (server_addr != 0 && from_addr == server_addr) {
        return true;
    }
    return held_addr != 0 && from_addr == held_addr;
}

// A handshake's mapped_addr may only override the observed source endpoint when it names the
// same IP: a field chosen by the sender must never point our traffic at a third party.
inline constexpr bool MappedAddrUsable(std::uint32_t mapped_addr, std::uint32_t observed_addr) {
    return mapped_addr != 0 && observed_addr != 0 && mapped_addr == observed_addr;
}

// One name per class of rejected internal-plane datagram for the counters/log. No payload and no
// online id is ever part of the record.
enum class DropReason : std::uint8_t {
    kStunSource = 0,
    kEchoSource,
    kEchoPongSource,
    kHandshakeSource,
    kControlSource,
    kCount,
};

inline constexpr std::size_t kDropReasonCount = static_cast<std::size_t>(DropReason::kCount);

inline constexpr const char* DropReasonName(DropReason reason) {
    switch (reason) {
    case DropReason::kStunSource:
        return "stun_source";
    case DropReason::kEchoSource:
        return "echo_source";
    case DropReason::kEchoPongSource:
        return "echo_pong_source";
    case DropReason::kHandshakeSource:
        return "handshake_source";
    case DropReason::kControlSource:
        return "control_source";
    case DropReason::kCount:
        break;
    }
    return "unknown";
}

} // namespace NpSignalingSourcePolicy
