// SPDX-License-Identifier: GPL-2.0-or-later
//
// The rules for accepting a peer's observed UDP endpoint. Kept header-only so the security rule
// can be unit-tested without starting the P2P transport.
#pragma once

#include <cstddef>
#include <cstdint>

namespace P2PRewritePolicy {

// The observed source IP must equal the IP the matching server advertised for that member.
// Symmetric CGNAT changes the port toward this client, not the public IP, so a port mismatch is
// expected while an IP mismatch is not assembled from a legitimate NAT.
constexpr bool SourceIpMatches(std::uint32_t signaled_addr_nbo,
                               std::uint32_t observed_addr_nbo) {
    return signaled_addr_nbo != 0 && observed_addr_nbo == signaled_addr_nbo;
}

// A member's advertisement can arrive with a port of 0: the matching server publishes the UDP
// endpoint it learned from that client's own STUN ping, and the ping may not have registered when
// the member joined (the playtest of 2026-12-06 shipped `member=<id>` at port 0 for one player and
// every other client stalled on it). Port 0 is never a real peer port, so it can only mean
// "not known yet": the first Offer/Accept from the advertised IP then defines the endpoint. The
// address is still required, so this never widens beyond a member the server already named.
constexpr bool MayLearnSignaledEndpoint(std::uint32_t signaled_addr_nbo,
                                        std::uint16_t signaled_port_nbo) {
    (void)signaled_port_nbo;
    return signaled_addr_nbo != 0;
}

// Matching2HandshakeKind: Offer = 1, Accept = 2, Check = 3, CheckAck = 4. Only the first
// Offer/Accept for a member in a room may move the endpoint; Check and CheckAck keep an
// established connection alive and must not redirect it.
constexpr bool LearnOnKind(unsigned kind) {
    return kind == 1 || kind == 2;
}

// The single decision for moving PeerInfo.addr/port and the rewrite map. Both must use it: a
// Check/CheckAck, a different source IP, a missing port or a second Offer/Accept may not move
// either. `source_ip_matches` is `SourceIpMatches(advertised, observed)`.
constexpr bool MayMovePeerEndpoint(unsigned kind, bool endpoint_learned, bool source_ip_matches,
                                   bool has_observed_port) {
    return !endpoint_learned && has_observed_port && source_ip_matches && LearnOnKind(kind);
}

// A hard cap on the rewrite table; the process never needs more than a room's member count, and
// the cap bounds memory when a hostile peer keeps changing its source port.
constexpr std::size_t kMaxEntries = 64;

// The standard P2P port the game uses for its own reachability check.
constexpr std::uint16_t kStandardP2PPort = 3658;

// What a game send addressed to our own server-reported endpoint is.
enum class SelfDestination : std::uint8_t {
    kNone = 0,
    kAdvertisedPort, // our advertised IP at the port the server reported for us
    kStandardPort,   // our advertised IP at the standard P2P port (the self-check)
};

// Decide whether `dest` is this client's own endpoint. Only the address the matching server
// reported for us, and only at our advertised port or the standard P2P port, is ours: a real
// peer behind the same carrier NAT on any other port must not be hijacked. A known room member's
// endpoint is always a peer, even when it collides with our own carrier endpoint. Therefore
// `known_peer` must be checked first. Carrier NAT does not necessarily hairpin our own advertised
// endpoint, so a self send must be delivered locally. Ports are host byte order; addresses are
// network byte order.
constexpr SelfDestination ClassifySelfDestination(std::uint32_t self_addr_nbo,
                                                  std::uint16_t self_port,
                                                  std::uint32_t dest_addr_nbo,
                                                  std::uint16_t dest_port,
                                                  std::uint16_t physical_port,
                                                  bool known_peer) {
    if (known_peer || self_addr_nbo == 0 || self_port == 0 || physical_port == 0) {
        return SelfDestination::kNone;
    }
    if (dest_addr_nbo != self_addr_nbo) {
        return SelfDestination::kNone;
    }
    if (dest_port == self_port) {
        return SelfDestination::kAdvertisedPort;
    }
    if (dest_port == kStandardP2PPort) {
        return SelfDestination::kStandardPort;
    }
    return SelfDestination::kNone;
}

} // namespace P2PRewritePolicy
