// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for the observed-endpoint redirect policy. The matching2 handshake carries no
// authentication, so the redirect may only use the IP the server advertised for the member and
// only the first Offer/Accept; Check/CheckAck must never move an established endpoint.
#include <cstdio>
#include <initializer_list>

#include "p2p_rewrite_policy.h"

int main() {
    using namespace P2PRewritePolicy;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // The same public IP with a different NAT port is the legitimate symmetric-CGNAT case.
    check(SourceIpMatches(0xC0A80105, 0xC0A80105), "same IP accepted");
    check(!SourceIpMatches(0xC0A80105, 0xCB007105), "different IP refused");
    check(!SourceIpMatches(0, 0xCB007105), "missing advertised IP refused");
    check(!SourceIpMatches(0xC0A80105, 0), "missing observed IP refused");

    // Matching2HandshakeKind: Offer=1, Accept=2, Check=3, CheckAck=4.
    check(LearnOnKind(1), "Offer learns");
    check(LearnOnKind(2), "Accept learns");
    check(!LearnOnKind(3), "Check does not learn");
    check(!LearnOnKind(4), "CheckAck does not learn");
    check(!LearnOnKind(0), "unknown kind does not learn");

    // The handler's PeerInfo.addr/port and the rewrite map use MayMovePeerEndpoint. Model that
    // assignment: a spoofed Check/CheckAck from the member IP must leave the connection info
    // (the endpoint FillMatching2ConnectionInfo returns) untouched.
    struct Peer {
        std::uint32_t addr;
        std::uint16_t port;
        bool learned;
    };
    const auto on_handshake = [](Peer& peer, unsigned kind, bool ip_matches, bool has_port,
                                 std::uint32_t observed_addr, std::uint16_t observed_port) {
        if (MayMovePeerEndpoint(kind, peer.learned, ip_matches, has_port)) {
            peer.addr = observed_addr;
            peer.port = observed_port;
            peer.learned = true;
        }
    };
    {
        Peer peer{0xCB007105, 40000, false};
        on_handshake(peer, 3, true, true, 0xCB007105, 41000); // Check
        check(peer.addr == 0xCB007105 && peer.port == 40000 && !peer.learned,
              "Check leaves PeerInfo unchanged");
        on_handshake(peer, 4, true, true, 0xCB007105, 42000); // CheckAck
        check(peer.addr == 0xCB007105 && peer.port == 40000 && !peer.learned,
              "CheckAck leaves PeerInfo unchanged");
        on_handshake(peer, 1, true, true, 0xCB007105, 43000); // first Offer
        check(peer.port == 43000 && peer.learned, "first Offer moves PeerInfo");
        on_handshake(peer, 2, true, true, 0xCB007105, 44000); // second Accept
        check(peer.port == 43000, "later Accept does not move PeerInfo");
        on_handshake(peer, 1, false, true, 0xCB007106, 45000); // different IP
        check(peer.port == 43000, "different IP does not move PeerInfo");
    }

    check(kMaxEntries == 64, "rewrite table cap is 64");

    // Self-check routing: only our server-reported IP at the advertised port or the standard
    // P2P port is ours, and a known room member is never ours even at those ports. Any other
    // port at that IP may be a different player behind the same carrier NAT.
    {
        constexpr std::uint32_t self_ip = 0xCB00710A;  // a carrier public IP, not on a local NIC
        constexpr std::uint32_t peer_ip = 0xCB00710B;
        constexpr std::uint16_t self_port = 11237;
        constexpr std::uint16_t peer_port = 41000;
        constexpr std::uint16_t physical = 40000;
        check(kStandardP2PPort == 3658, "self-check port is 3658");
        const auto classify = [&](std::uint32_t dest_ip, std::uint16_t dest_port,
                                  bool known_peer) {
            return ClassifySelfDestination(self_ip, self_port, dest_ip, dest_port, physical,
                                           known_peer);
        };
        check(classify(self_ip, self_port, false) == SelfDestination::kAdvertisedPort,
              "(self IP, advertised port) is routed locally");
        check(classify(self_ip, kStandardP2PPort, false) == SelfDestination::kStandardPort,
              "(self IP, 3658) is routed locally");
        check(classify(self_ip, peer_port, false) == SelfDestination::kNone,
              "another port at the shared carrier IP is not ours");
        check(classify(peer_ip, kStandardP2PPort, false) == SelfDestination::kNone,
              "another IP at 3658 is not ours");
        check(classify(self_ip, kStandardP2PPort, true) == SelfDestination::kNone,
              "a known room member at the same carrier IP and 3658 is a peer");
        check(classify(self_ip, self_port, true) == SelfDestination::kNone,
              "a known room member at our advertised port is a peer");
        check(ClassifySelfDestination(0, self_port, self_ip, kStandardP2PPort, physical, false) ==
                  SelfDestination::kNone,
              "without the server-reported endpoint nothing is ours");
        check(ClassifySelfDestination(self_ip, self_port, self_ip, kStandardP2PPort, 0, false) ==
                  SelfDestination::kNone,
              "without a bound P2P port nothing is ours");

        // Offline model of the in-process delivery: a self send is enqueued straight to the
        // virtual socket with the source the game addressed, so there is no loopback packet and
        // no reply state that a later send could overwrite.
        struct Route {
            bool local;
            std::uint32_t source_addr;
            std::uint16_t source_port;
        };
        const auto send = [&](std::uint32_t dest_ip, std::uint16_t dest_port,
                              bool known_peer) {
            const auto kind = classify(dest_ip, dest_port, known_peer);
            if (kind == SelfDestination::kNone) {
                return Route{false, 0, 0};
            }
            return Route{true, self_ip, dest_port};
        };
        for (const std::uint16_t port : {self_port, kStandardP2PPort}) {
            const Route route = send(self_ip, port, false);
            check(route.local && route.source_addr == self_ip && route.source_port == port,
                  "self send is delivered locally from the port the game used");
        }
        const Route standard = send(self_ip, kStandardP2PPort, false);
        const Route advertised = send(self_ip, self_port, false);
        check(standard.source_port == kStandardP2PPort &&
                  advertised.source_port == self_port,
              "no stale reply state: each send carries its own source port");
        const Route member = send(self_ip, kStandardP2PPort, true);
        check(!member.local, "a known member is never delivered as self");
        const Route peer = send(self_ip, peer_port, false);
        check(!peer.local, "a same-IP peer on another port is not looped");
    }

    if (failures != 0) {
        std::printf("%d p2p rewrite policy check(s) failed\n", failures);
        return 1;
    }
    std::printf("p2p-rewrite-policy: IP must match; only Offer/Accept learn; cap 64\n");
    return 0;
}
