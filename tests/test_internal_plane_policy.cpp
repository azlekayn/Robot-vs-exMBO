// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Regression for review R2 item 1: the P2P internal plane (vport 0xFFFF) accepted payloads from
// any sender. This drives the exact pure decisions the receive paths use:
//   * StunEchoAccepted / ArmStunEchoTransaction -> ConsumeStunEchoTransaction (6-byte external
//     address packet from a non-server source must be ignored),
//   * AnyEndpointMatches (echo ping from an unknown source must not be reflected),
//   * SourceIpTrusted / MappedAddrUsable (0x07/0x10 from the wrong source must not move an
//     endpoint or create connection state), and the legitimate paths still pass,
//   * StunEchoTransaction / UpdateHeldEndpoint / HeldEndpointSet (review R2 C1): the state that
//     feeds those predicates, driven in the order the live paths use it (arm before send, forged
//     packet between ping and echo, re-arm per send, expiry, symmetric-NAT observed endpoint),
//   * P2PInternalSourceRateLimit (per-source cap on the internal plane, bounded table).
#include <cstdint>
#include <cstdio>

#include "core/libraries/network/p2p_internal_rate_limit.h"
#include "core/libraries/np/np_signaling/np_signaling_internal_state.h"
#include "core/libraries/np/np_signaling/np_signaling_source_policy.h"

namespace {

using namespace NpSignalingSourcePolicy;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

#define CHECK(expr) Check((expr), #expr)

// Addresses in network byte order, as they arrive from the transport.
constexpr std::uint32_t kServer = 0x0a000201;  // 10.0.2.1
constexpr std::uint16_t kServerPort = 0x7a6a;  // 31338
constexpr std::uint32_t kPeerA = 0xc0a8010a;   // 192.168.1.10
constexpr std::uint16_t kPeerAPort = 0x1f90;
constexpr std::uint32_t kPeerB = 0x0a00020b;   // 10.0.2.11
constexpr std::uint16_t kPeerBPort = 0x2328;
constexpr std::uint64_t kNow = 5'000'000;

void TestStunEchoSource() {
    // Legitimate: the ping we sent to the server is outstanding, the echo comes back from that
    // endpoint before the deadline.
    CHECK(StunEchoAccepted(kServer, kServerPort, true, kNow, kNow + 1'000'000, kServer,
                           kServerPort));
    // Same public IP, different port (a LAN neighbour, or an attacker behind the same NAT as the
    // server) is not the endpoint we asked.
    CHECK(!StunEchoAccepted(kServer, kServerPort, true, kNow, kNow + 1'000'000, kServer,
                            static_cast<std::uint16_t>(kServerPort + 1)));
    // A different source entirely (the highest-value forgery: rewrite our advertised address).
    CHECK(!StunEchoAccepted(kServer, kServerPort, true, kNow, kNow + 1'000'000, kPeerA,
                            kPeerAPort));
    // No outstanding ping: an unsolicited or replayed echo must not fill the external address.
    CHECK(!StunEchoAccepted(kServer, kServerPort, false, kNow, kNow + 1'000'000, kServer,
                            kServerPort));
    // The transaction expired.
    CHECK(!StunEchoAccepted(kServer, kServerPort, true, kNow + 2, kNow + 1,
                            kServer, kServerPort));
    // An unconfigured server endpoint (0) never matches.
    CHECK(!StunEchoAccepted(0, 0, true, kNow, kNow + 1'000'000, kServer, kServerPort));
}

void TestEchoSource() {
    const Endpoint known[] = {{kServer, kServerPort}, {kPeerA, kPeerAPort}};
    // A peer we hold may ping us; we answer it (the legitimate echo path).
    CHECK(AnyEndpointMatches(known, 2, kPeerA, kPeerAPort));
    CHECK(AnyEndpointMatches(known, 2, kServer, kServerPort));
    // A spoofed / unknown source is never reflected to.
    CHECK(!AnyEndpointMatches(known, 2, kPeerB, kPeerBPort));
    CHECK(!AnyEndpointMatches(known, 2, kPeerA, static_cast<std::uint16_t>(kPeerAPort + 1)));
    CHECK(!AnyEndpointMatches(known, 0, kPeerA, kPeerAPort));
    CHECK(!AnyEndpointMatches(nullptr, 0, kPeerA, kPeerAPort));
}

void TestSignalingSource() {
    // 0x07/0x10: the address we hold for the claimed online id (port may differ after CGNAT).
    CHECK(SourceIpTrusted(kPeerA, 0, kPeerA));
    CHECK(SourceIpTrusted(kPeerA, kServer, kPeerA));
    // Wrong source address: no endpoint move, no connection creation.
    CHECK(!SourceIpTrusted(kPeerA, 0, kPeerB));
    // No held endpoint and not the server: an unknown member can neither move nor create state.
    CHECK(!SourceIpTrusted(0, 0, kPeerB));
    CHECK(!SourceIpTrusted(0, 0, 0));
    // The server-mediated path stays usable even before we hold a peer endpoint.
    CHECK(SourceIpTrusted(0, kServer, kServer));
    // A zero source is never trusted.
    CHECK(!SourceIpTrusted(kServer, kServer, 0));
}

void TestMappedAddr() {
    // mapped_addr may only name the observed source IP; a port difference is the NAT mapping.
    CHECK(MappedAddrUsable(kPeerA, kPeerA));
    CHECK(MappedAddrUsable(kPeerA, kPeerA));
    CHECK(!MappedAddrUsable(kPeerB, kPeerA));
    CHECK(!MappedAddrUsable(0, kPeerA));
    CHECK(!MappedAddrUsable(kPeerA, 0));
}

void TestStunTransaction() {
    using NpSignalingSourcePolicy::StunEchoTransaction;

    // Live order, not assumed order: a send site arms *before* sendto, the server's echo arrives,
    // and a duplicate echo (server retry) finds the transaction already answered.
    StunEchoTransaction tx;
    tx.Arm(kServer, kServerPort, kNow);
    CHECK(tx.Pending());
    CHECK(tx.Consume(kServer, kServerPort, kNow + 5'000));
    CHECK(!tx.Pending());
    CHECK(!tx.Consume(kServer, kServerPort, kNow + 6'000));

    // Between the ping and the echo an attacker may send a 6-byte datagram. It must not consume
    // the transaction: the real echo still lands. Same IP/wrong port behaves the same.
    tx.Arm(kServer, kServerPort, kNow);
    CHECK(!tx.Consume(kPeerA, kPeerAPort, kNow + 1'000));
    CHECK(!tx.Consume(kServer, static_cast<std::uint16_t>(kServerPort + 1), kNow + 2'000));
    CHECK(tx.Pending());
    CHECK(tx.Consume(kServer, kServerPort, kNow + 3'000));

    // Re-arm per sendto: the helper thread pings every 500 ms while unresolved, the matching2
    // worker every 5 s, and the state path on context create. Each send refreshes the deadline.
    tx.Arm(kServer, kServerPort, kNow);
    tx.Arm(kServer, kServerPort, kNow + 9'000'000);
    CHECK(tx.Consume(kServer, kServerPort, kNow + 10'000'000)); // 1 s after the second ping

    // Expiry: no echo within the window (dead/blocked server) accepts nothing, and the stale
    // transaction is cleared so a late reply cannot feed the next one.
    tx.Arm(kServer, kServerPort, kNow);
    CHECK(!tx.Consume(kServer, kServerPort, kNow + kStunEchoTimeoutUs + 1));
    CHECK(!tx.Pending());
    CHECK(!tx.Consume(kServer, kServerPort, kNow + kStunEchoTimeoutUs + 2));

    // Arming with an unconfigured endpoint is a no-op, not a reset of a live transaction.
    tx.Arm(kServer, kServerPort, kNow);
    tx.Arm(0, 0, kNow + 1);
    CHECK(tx.Consume(kServer, kServerPort, kNow + 2));
}

void TestHeldEndpoint() {
    // Symmetric NAT: mapped_addr names the same public IP (the STUN mapping), but the port we
    // must answer on is the observed one, not the advertised one.
    auto ep = UpdateHeldEndpoint(kPeerA, kPeerA, kPeerAPort);
    CHECK(ep.addr == kPeerA && ep.port == kPeerAPort);
    // A sender-chosen mapped_addr naming a third party is ignored; the observed pair is kept.
    ep = UpdateHeldEndpoint(kPeerB, kPeerA, kPeerAPort);
    CHECK(ep.addr == kPeerA && ep.port == kPeerAPort);
    // No mapped address: the observed pair, exactly as it arrived.
    ep = UpdateHeldEndpoint(0, kPeerA, kPeerAPort);
    CHECK(ep.addr == kPeerA && ep.port == kPeerAPort);
    // The port is never invented or overwritten from mapped_addr.
    ep = UpdateHeldEndpoint(kPeerA, kPeerA, 0);
    CHECK(ep.addr == kPeerA && ep.port == 0);
}

void TestHeldEndpointSet() {
    NpSignalingSourcePolicy::HeldEndpointSet set;
    // The server is always held; a legit room's connections are added after it.
    CHECK(set.Add(kServer, kServerPort));
    for (std::uint32_t i = 0; i < 32; ++i) {
        CHECK(set.Add(0x0a000100u + i, kPeerAPort));
    }
    CHECK(set.Size() == NpSignalingSourcePolicy::HeldEndpointSet::kCapacity);
    CHECK(set.Contains(kServer, kServerPort));
    CHECK(set.Contains(0x0a000100u + 31, kPeerAPort));
    // Past the fixed capacity, new endpoints are dropped: bounded memory, never a reallocation.
    CHECK(!set.Add(kPeerB, kPeerBPort));
    CHECK(!set.Contains(kPeerB, kPeerBPort));

    NpSignalingSourcePolicy::HeldEndpointSet empty;
    // A zero address or port is not an endpoint and is never held.
    CHECK(!empty.Add(0, kPeerAPort));
    CHECK(!empty.Add(kPeerA, 0));
    CHECK(!empty.Contains(kPeerA, kPeerAPort));
    CHECK(empty.Add(kPeerA, kPeerAPort));
    CHECK(empty.Contains(kPeerA, kPeerAPort));
}

void TestInternalRateLimit() {
    using Libraries::Net::P2PInternalSourceRateLimit;
    constexpr std::uint32_t cap = P2PInternalSourceRateLimit::kPacketsPerSecond;
    P2PInternalSourceRateLimit limit;
    limit.Reset();

    // A legitimate rate (link reports at 20/s, STUN/echo ~1/s) always passes.
    for (std::uint32_t i = 0; i < 100; ++i) {
        CHECK(limit.Allow(kPeerA, kPeerAPort, kNow + i * 1000));
    }
    CHECK(limit.Dropped() == 0);

    // Up to the cap passes, then the same source in the same window is capped.
    for (std::uint32_t i = 0; i < cap; ++i) {
        CHECK(limit.Allow(kPeerB, kPeerBPort, kNow));
    }
    CHECK(!limit.Allow(kPeerB, kPeerBPort, kNow));
    CHECK(!limit.Allow(kPeerB, kPeerBPort, kNow + 999'999));
    CHECK(limit.Dropped() == 2);

    // A different source is unaffected by another source's flood.
    CHECK(limit.Allow(kServer, kServerPort, kNow));

    // The window resets after one second.
    CHECK(limit.Allow(kPeerB, kPeerBPort, kNow + 1'000'000));

    // Port changes do not buy a new budget: the source is the address.
    P2PInternalSourceRateLimit ports;
    for (std::uint32_t i = 0; i < P2PInternalSourceRateLimit::kPacketsPerSecond; ++i) {
        CHECK(ports.Allow(kPeerB, kPeerBPort, kNow));
    }
    CHECK(!ports.Allow(kPeerB, static_cast<std::uint16_t>(kPeerBPort + 7), kNow));

    // The table is bounded; a flood of distinct sources cannot grow it.
    P2PInternalSourceRateLimit many;
    for (std::uint32_t i = 1; i <= 200; ++i) {
        CHECK(many.Allow(0x0a000000u | i, kPeerAPort, kNow + i));
    }
    CHECK(many.TrackedSources() == P2PInternalSourceRateLimit::kMaxSources);
}

void TestRateLimitTable() {
    using Libraries::Net::P2PInternalSourceRateLimit;
    constexpr std::uint32_t cap = P2PInternalSourceRateLimit::kPacketsPerSecond;
    constexpr std::uint32_t base = 0x0b000000u;
    constexpr std::uint16_t port = kPeerAPort;

    // Empty slots are preferred over evicting a live source. 63 live sources, all capped in the
    // same window, leave exactly one free slot; the 64th source must take it.
    {
        P2PInternalSourceRateLimit limit;
        for (std::uint32_t source = 0; source < 63; ++source) {
            for (std::uint32_t i = 0; i < cap; ++i) {
                CHECK(limit.Allow(base + source, port, kNow));
            }
        }
        CHECK(limit.TrackedSources() == 63);
        CHECK(limit.Allow(base + 63, port, kNow + 500));
        CHECK(limit.TrackedSources() == 64);
        // The oldest live source is still capped: it was not evicted to make room.
        CHECK(!limit.Allow(base, port, kNow + 501));
    }

    // With the table full, the entry with the oldest window goes first. Source 0 (window kNow)
    // must go before source 1 (window kNow + 1), and that eviction is what an active source
    // loses; its next datagram is admitted with a fresh count, never rejected by the eviction.
    {
        P2PInternalSourceRateLimit limit;
        for (std::uint32_t i = 0; i < cap; ++i) {
            CHECK(limit.Allow(base, port, kNow));
        }
        for (std::uint32_t source = 1; source < 64; ++source) {
            for (std::uint32_t i = 0; i < cap; ++i) {
                CHECK(limit.Allow(base + source, port, kNow + source));
            }
        }
        CHECK(limit.TrackedSources() == 64);
        CHECK(limit.Allow(0x0c000001u, port, kNow + 100));
        // Source 1 is still capped: source 0's slot was the one reused.
        CHECK(!limit.Allow(base + 1, port, kNow + 101));
        CHECK(limit.Allow(base, port, kNow + 102));
    }

    // A flood rotating through more than 64 addresses evicts a live source from the table; its
    // next real datagram is admitted with a fresh count (eviction can only weaken the cap).
    {
        P2PInternalSourceRateLimit limit;
        for (std::uint32_t i = 0; i < cap; ++i) {
            CHECK(limit.Allow(base, port, kNow));
        }
        for (std::uint32_t source = 1; source <= 100; ++source) {
            CHECK(limit.Allow(0x0d000000u + source, port, kNow + source));
        }
        CHECK(limit.Allow(base, port, kNow + 200));
    }

    // F3-C2 peak: the largest per-source window count since the last take, drained per take.
    {
        P2PInternalSourceRateLimit limit;
        CHECK(limit.TakePeak() == 0);
        for (std::uint32_t i = 0; i < 40; ++i) {
            CHECK(limit.Allow(base, port, kNow));
        }
        CHECK(limit.TakePeak() == 40);
        CHECK(limit.TakePeak() == 0);
        for (std::uint32_t i = 0; i < 3; ++i) {
            CHECK(limit.Allow(base + 1, port, kNow));
        }
        CHECK(limit.TakePeak() == 3);
        for (std::uint32_t i = 0; i < cap; ++i) {
            CHECK(limit.Allow(base + 2, port, kNow));
        }
        CHECK(limit.TakePeak() == cap);
    }
}

} // namespace

int main() {
    TestStunEchoSource();
    TestEchoSource();
    TestSignalingSource();
    TestMappedAddr();
    TestStunTransaction();
    TestHeldEndpoint();
    TestHeldEndpointSet();
    TestInternalRateLimit();
    TestRateLimitTable();

    if (failures == 0) {
        std::printf("internal-plane source policy: PASS\n");
        return 0;
    }
    std::printf("internal-plane source policy: %d FAILURES\n", failures);
    return 1;
}
