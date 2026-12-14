// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// State behind the internal-plane source rules (review R2 C1): the STUN echo transaction we arm
// when a ping is sent, and the endpoint we keep for a peer after its handshake/control datagram.
// Header-only and lock-free so the real call order (arm -> forged packet -> server echo, re-arm
// per send, expiry) can be driven by a test without sockets. `np_signaling_state.cpp` owns the
// single instance and provides the locking.

#include <cstddef>
#include <cstdint>

#include "core/libraries/np/np_signaling/np_signaling_source_policy.h"

namespace NpSignalingSourcePolicy {

// The outstanding STUN echo. One slot is enough: all three send sites (state ping, helper ping
// thread, matching2 worker) ping the same matching server and every send re-arms it. A packet
// from any other source is ignored *without* consuming the transaction, so a forged 6-byte
// datagram cannot suppress the real echo; an expired transaction accepts nothing and is cleared.
class StunEchoTransaction {
public:
    // Arms for the endpoint `sendto` is about to use. Called *before* the send: the reply can be
    // queued and drained the instant sendto returns. A zero endpoint is a no-op, not a clear.
    void Arm(std::uint32_t addr_nbo, std::uint16_t port_nbo, std::uint64_t now_us) {
        if (addr_nbo == 0 || port_nbo == 0) {
            return;
        }
        addr_ = addr_nbo;
        port_ = port_nbo;
        deadline_ = now_us + kStunEchoTimeoutUs;
        pending_ = true;
    }

    // Accepts exactly one echo from the armed endpoint before the deadline. A mismatched source
    // leaves the transaction pending; an expired one is cleared.
    bool Consume(std::uint32_t from_addr, std::uint16_t from_port, std::uint64_t now_us) {
        if (!pending_) {
            return false;
        }
        const bool accepted =
            StunEchoAccepted(addr_, port_, true, now_us, deadline_, from_addr, from_port);
        if (accepted || now_us > deadline_) {
            pending_ = false;
        }
        return accepted;
    }

    bool Pending() const {
        return pending_;
    }
    std::uint64_t DeadlineUs() const {
        return deadline_;
    }
    void Reset() {
        *this = StunEchoTransaction{};
    }

private:
    std::uint32_t addr_{0};
    std::uint16_t port_{0};
    std::uint64_t deadline_{0};
    bool pending_{false};
};

// The endpoint kept for a peer after an Offer or an ActivationRequest. The observed source is
// always kept: symmetric CGNAT changes the port toward us, and that port is the one we must
// answer on. mapped_addr (a sender-chosen field) may only replace the address, and only when it
// names the same IP - it never overwrites the port.
struct HeldEndpoint {
    std::uint32_t addr{0};
    std::uint16_t port{0};
};

constexpr HeldEndpoint UpdateHeldEndpoint(std::uint32_t mapped_addr_nbo,
                                          std::uint32_t from_addr_nbo,
                                          std::uint16_t from_port_nbo) {
    HeldEndpoint endpoint;
    endpoint.addr = MappedAddrUsable(mapped_addr_nbo, from_addr_nbo) ? mapped_addr_nbo
                                                                     : from_addr_nbo;
    endpoint.port = from_port_nbo;
    return endpoint;
}

// The endpoints an echo ping may come from: the matching server plus the connections we hold.
// Fixed capacity so the receive path never allocates. 32 connections + the server covers the
// 2v2/4v4 rooms this title uses; a larger room would silently stop answering pings from the
// connections past the cap (documented limit, not a security boundary).
class HeldEndpointSet {
public:
    static constexpr std::size_t kCapacity = 33;

    void Reset() {
        count_ = 0;
    }
    bool Add(std::uint32_t addr_nbo, std::uint16_t port_nbo) {
        if (addr_nbo == 0 || port_nbo == 0 || count_ >= kCapacity) {
            return false;
        }
        entries_[count_++] = {addr_nbo, port_nbo};
        return true;
    }
    bool Contains(std::uint32_t addr_nbo, std::uint16_t port_nbo) const {
        return AnyEndpointMatches(entries_, count_, addr_nbo, port_nbo);
    }
    std::size_t Size() const {
        return count_;
    }

private:
    Endpoint entries_[kCapacity]{};
    std::size_t count_{0};
};

} // namespace NpSignalingSourcePolicy
