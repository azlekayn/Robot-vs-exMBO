// SPDX-License-Identifier: GPL-2.0-or-later
//
// One-hop relay between two room members that cannot reach each other directly, and the decision
// that decides what a received relay frame may do. Kept header-only and clock-free so the same
// checks the transport runs can be exercised without sockets or a running emulator.
//
// The data path is destination-driven: the member that cannot be reached (B) picks the relay C
// from its own links plus C's link report, grants C permission for (A,B), and sends A an
// assignment through C. A wraps its game datagrams for B and addresses them to C; C forwards
// them unchanged; B strips the frame and hands the game the sender endpoint it already knows.
//
// Wire shape of a relayed game datagram (all multi-byte fields native order, like the matching2
// handshake this transport already carries):
//
//   u16 source_vport = P2PRelayPolicy::kRelayVPort
//   u16 destination_vport            (the game vport the original packet was addressed to)
//   RelayHeader
//   u8 payload[]                     (the game's own bytes)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "p2p_input_wire.h"

namespace P2PRelayPolicy {

constexpr std::uint16_t kRelayVPort = 0xF1F1; // reserved in the vport allocator
constexpr std::uint16_t kSignalingVPort = 0xFFFF;
constexpr std::uint8_t kVersion = 1;
// One hop only. A relay must never forward a frame that already came from a relay.
constexpr std::uint8_t kMaxHops = 1;
// A game stream was measured at 62-122 pps; one relay can carry a few at once, and one send is
// the current message plus its two previous copies.
constexpr std::uint32_t kPairRatePerSecond = 250;
constexpr std::uint32_t kGlobalRatePerSecond = 600;
// Reverse control (a relay-carried NACK) is capped at a quarter of the pair window, not at the
// window: a 3-copy live stream is 3 x 62.5 = 188/s of the 250/s, so only ~62/s is ever free.
// (F1) An rc13 relay has no separate control window - it charges a request to the pair's one
// 250/s window, like game data - so a 250/s request rate took the whole window and the pair's
// live input lost its share while it waited for the answers. Two things follow from the 62/s
// spare: one direction's recovery (a request per ordinal, then its answer) fits beside the live
// stream, and a symmetric recovery (request and answer both in each direction) is over by at
// most a quarter for as long as it runs, which the 3 copies absorb. On rc14 the requests have
// their own window at the relay, so the cap costs nothing there: the answer is data through the
// same 250/s window, which is why ~62/s is its rate anyway. A 30/s cap made a 2 s blackout miss
// the 3 s fatal deadline (measured), so the cap has to stay at the spare, not below it. There is
// no relay-version bit on the wire and none is added; one cap covers both versions.
constexpr std::uint32_t kControlRatePerSecond = 60;
// (F2) The shared 600/s global window reserves its third for control, so data - above all the
// answers a recovery needs - always keeps 400/s of it however many relayed pairs are recovering
// at once. Two relayed pairs at 60/s use 120/s of it; four saturate it at 200/s and data still
// has 400/s.
constexpr std::uint32_t kGlobalControlRatePerSecond = 200;
constexpr std::uint32_t kAssignRatePerSecond = 20;
// Unknown RTT is worse than any measured one.
constexpr std::uint32_t kUnknownRttMs = 1000;
// LINK reports are tiny; bound how many pairs one report may describe.
constexpr std::uint16_t kMaxLinkEntries = 16;
constexpr std::uint16_t kMaxAssignRatePeers = 32;
// Relay grants and outbound rules are refreshed once a second; 30 s tolerates a lost update.
constexpr std::int64_t kGrantTtlMs = 30'000;

// vports that must never appear as the source or destination of a relay frame: the internal
// signaling/control channel, vport 0, and the relay marker itself.
constexpr bool IsReservedVPort(std::uint16_t vport) {
    return vport == 0 || vport == kSignalingVPort || vport == kRelayVPort;
}

// matching2 control datagrams share the SHAD magic with NpSignaling traffic but are owned by the
// matching2 handshake/relay handlers. Every receive path must route all of them to the matching2
// queue: if one is left in the signaling queue, the NpSignaling receive thread logs it as
// "unexpected SHAD packet" and drops it, and the relay never sees link reports or assignments.
constexpr std::uint8_t kMatching2HandshakeType = 0x21;
constexpr std::uint8_t kMatching2LinkReportType = 0x23;
constexpr std::uint8_t kMatching2RelayAssignType = 0x24;

constexpr bool HasMatching2Magic(const std::uint8_t* data, std::size_t size) {
    return size >= 5 && data[0] == 'S' && data[1] == 'H' && data[2] == 'A' && data[3] == 'D';
}

enum class Matching2Control : std::uint8_t {
    kNone = 0,
    kHandshake = kMatching2HandshakeType,
    kLinkReport = kMatching2LinkReportType,
    kRelayAssign = kMatching2RelayAssignType,
};

constexpr Matching2Control ClassifyMatching2Control(const std::uint8_t* data,
                                                     std::size_t size) {
    if (!HasMatching2Magic(data, size)) {
        return Matching2Control::kNone;
    }
    switch (data[4]) {
    case kMatching2HandshakeType:
        return Matching2Control::kHandshake;
    case kMatching2LinkReportType:
        return Matching2Control::kLinkReport;
    case kMatching2RelayAssignType:
        return Matching2Control::kRelayAssign;
    default:
        return Matching2Control::kNone;
    }
}

// The single dispatch decision used by every receive path. The production caller binds the real
// handlers; the tests bind counters to prove each relay type reaches its own branch and that a
// non-matching2 packet is not claimed.
template <typename OnHandshake, typename OnLinkReport, typename OnRelayAssign>
bool DispatchMatching2Control(const std::uint8_t* data, std::size_t size,
                              OnHandshake&& on_handshake, OnLinkReport&& on_link_report,
                              OnRelayAssign&& on_relay_assign) {
    switch (ClassifyMatching2Control(data, size)) {
    case Matching2Control::kHandshake:
        on_handshake();
        return true;
    case Matching2Control::kLinkReport:
        on_link_report();
        return true;
    case Matching2Control::kRelayAssign:
        on_relay_assign();
        return true;
    case Matching2Control::kNone:
        break;
    }
    return false;
}

#pragma pack(push, 1)
struct Header {
    std::uint8_t magic[4] = {'S', 'R', 'Y', '1'};
    std::uint8_t version = kVersion;
    std::uint8_t hops = 1; // set by the sender; only 1 is accepted
    std::uint16_t src_member = 0;
    std::uint16_t dst_member = 0;
    // The member this frame was handed to. It must be the relay granted for (src, dst).
    std::uint16_t relay_member = 0;
    // The sender's server-reported endpoint: the address the receiver's game already uses.
    std::uint32_t src_addr_nbo = 0;
    std::uint16_t src_port_nbo = 0;
    // The sender's own vport, so the game sees the same source virtual port as a direct packet.
    std::uint16_t src_vport = 0;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 20);

constexpr bool HasMagic(const std::uint8_t* payload, std::size_t size) {
    return size >= sizeof(Header) && payload[0] == 'S' && payload[1] == 'R' && payload[2] == 'Y' &&
           payload[3] == '1';
}

// ---- the one control body a relay may carry --------------------------------------------
//
// The reverse channel of the ordered input plane is a 4-byte NACK: [u16 ordinal][u16 kFlagNack].
// On a relay-only pair it has to travel inside the normal SRY1 frame, because the direct
// datagram has nowhere to go. Nothing else may use that shape: a control body is exactly these
// four bytes with exactly that flags word, and the length is part of the authority. Both the
// relay (before it forwards) and the destination (before it answers or delivers) check it, so a
// member can neither smuggle a payload through the control route nor answer an out-of-shape
// request. The bits come from the shared input wire header, not a local copy.
constexpr std::size_t kControlBodyBytes = P2PInputWire::kHeader;
// [u16 relay vport][u16 dest vport][Header][body]
constexpr std::size_t kRelayBodyOffset = 2 * sizeof(std::uint16_t) + sizeof(Header);

// The flags word of a framed body, or false when the frame cannot hold one.
inline bool FramedFlags(const std::uint8_t* frame, std::size_t frame_size,
                        std::uint16_t* flags) {
    if (frame == nullptr || flags == nullptr || frame_size < kRelayBodyOffset + kControlBodyBytes) {
        return false;
    }
    std::memcpy(flags, frame + kRelayBodyOffset + sizeof(std::uint16_t), sizeof(*flags));
    return true;
}

// True when this frame claims to be a reverse request in any shape, including the malformed ones
// (the flag bit is set), and false for game data. A data body's flags word is never kFlagNack.
inline bool IsControlFrame(const std::uint8_t* frame, std::size_t frame_size) {
    std::uint16_t flags = 0;
    return FramedFlags(frame, frame_size, &flags) &&
           (flags & Libraries::Net::P2PInputChannel::kFlagNack) != 0;
}

// The exact shape a control body must have: four bytes and the NACK flag alone. Anything else is
// refused (relay: never forwarded; destination: never answered, never delivered).
inline bool IsControlFrameShape(const std::uint8_t* frame, std::size_t frame_size) {
    std::uint16_t flags = 0;
    return FramedFlags(frame, frame_size, &flags) &&
           flags == Libraries::Net::P2PInputChannel::kFlagNack &&
           frame_size == kRelayBodyOffset + kControlBodyBytes;
}

// True when the frame is a control frame that is not a well-formed one: counted and dropped.
inline bool IsMalformedControlFrame(const std::uint8_t* frame, std::size_t frame_size) {
    return IsControlFrame(frame, frame_size) && !IsControlFrameShape(frame, frame_size);
}

// ---- room snapshot shared by the transport and the tests -------------------------------
struct MemberEntry {
    std::uint16_t id = 0;
    std::uint32_t addr_nbo = 0;
    std::uint16_t port_nbo = 0;
    bool active = false; // an established direct link between this client and the member
};

struct RuleEntry { // outbound: send traffic for dst_member through relay_member
    std::uint16_t dst_member = 0;
    std::uint16_t relay_member = 0;
};

struct GrantEntry { // inbound/forward: (src_member -> dst_member) may use relay_member
    std::uint16_t src_member = 0;
    std::uint16_t dst_member = 0;
    std::uint16_t relay_member = 0;
};

struct Snapshot {
    std::uint16_t self_member = 0;
    const MemberEntry* members = nullptr;
    std::size_t member_count = 0;
    const RuleEntry* rules = nullptr;
    std::size_t rule_count = 0;
    const GrantEntry* grants = nullptr;
    std::size_t grant_count = 0;
};

constexpr const MemberEntry* FindMemberById(const Snapshot& snapshot, std::uint16_t id) {
    if (id == 0) {
        return nullptr;
    }
    for (std::size_t i = 0; i < snapshot.member_count; ++i) {
        if (snapshot.members[i].id == id) {
            return &snapshot.members[i];
        }
    }
    return nullptr;
}

constexpr const MemberEntry* FindMemberByEndpoint(const Snapshot& snapshot,
                                                  std::uint32_t addr_nbo,
                                                  std::uint16_t port_nbo) {
    // Strict by construction: a complete endpoint is required. This is the only matcher used to
    // authenticate a received datagram's UDP source, so a zero port (an endpoint the matching
    // server has not learned yet) must never authenticate anything.
    if (addr_nbo == 0 || port_nbo == 0) {
        return nullptr;
    }
    for (std::size_t i = 0; i < snapshot.member_count; ++i) {
        if (snapshot.members[i].addr_nbo == addr_nbo && snapshot.members[i].port_nbo == port_nbo) {
            return &snapshot.members[i];
        }
    }
    return nullptr;
}

// Outbound game-traffic matcher for a member the game addresses by an endpoint the matching
// server published. When that endpoint is known (port != 0) it must match exactly one member.
// When the advertised port is 0 the game may still be sending to that member (session that
// joined before its first STUN ping, or a peer whose mapping never reached the server); the
// pair is then a *relay candidate*, so the member is identified by its address alone. An
// address shared by two members is ambiguous and is refused: guessing could deliver one
// member's game traffic to another, and there is no relay rule that authorises it.
constexpr bool MatchRuleDestination(const Snapshot& snapshot, std::uint32_t addr_nbo,
                                    std::uint16_t port_nbo, std::uint16_t* dst_member) {
    if (dst_member == nullptr) {
        return false;
    }
    *dst_member = 0;
    if (port_nbo != 0) {
        const MemberEntry* member = FindMemberByEndpoint(snapshot, addr_nbo, port_nbo);
        if (member == nullptr) {
            return false;
        }
        *dst_member = member->id;
        return true;
    }
    if (addr_nbo == 0) {
        return false; // no member identity at all: never guess a destination
    }
    std::uint16_t found = 0;
    for (std::size_t i = 0; i < snapshot.member_count; ++i) {
        const MemberEntry& member = snapshot.members[i];
        if (member.addr_nbo != addr_nbo || member.id == 0 || member.id == snapshot.self_member) {
            continue;
        }
        if (found != 0) {
            return false; // two room members behind one address: not attributable
        }
        found = member.id;
    }
    *dst_member = found;
    return found != 0;
}

constexpr std::uint16_t OutboundRelay(const Snapshot& snapshot, std::uint16_t dst_member) {
    for (std::size_t i = 0; i < snapshot.rule_count; ++i) {
        if (snapshot.rules[i].dst_member == dst_member) {
            return snapshot.rules[i].relay_member;
        }
    }
    return 0;
}

constexpr bool HasGrant(const Snapshot& snapshot, std::uint16_t src, std::uint16_t dst,
                        std::uint16_t relay) {
    for (std::size_t i = 0; i < snapshot.grant_count; ++i) {
        const GrantEntry& g = snapshot.grants[i];
        if (g.src_member == src && g.dst_member == dst && g.relay_member == relay) {
            return true;
        }
    }
    return false;
}

// ---- receive decision -------------------------------------------------------------------
enum class Route : std::uint8_t {
    kDrop = 0,
    kDeliver = 1, // this client is the destination
    kForward = 2, // this client is the granted relay
};

// Why a relay frame was dropped. Every one of these used to be a bare `return Route::kDrop` with
// a LOG_DEBUG at best, so a transient on the relayed path was invisible: the 2026-12-09 2v2 split
// exactly along the clients that held an outbound relay rule and the logs could not say whether a
// single frame had been dropped. The transport counts these per peer and exports them to net-diag.
enum class DropReason : std::uint8_t {
    kNone = 0,
    kBadHeader,        // magic/version/hops: not a frame this version may act on
    kReservedVPort,    // signaling/control/relay-marker vport: never relayed
    kBadMemberIds,     // zero or duplicate member ids in the header
    kUnknownSource,    // UDP source is not a current room member endpoint
    kUnknownSrc,       // header source member is not in this room
    kRelayInactive,    // relay member unknown or its link is not active
    kNotTheRelay,      // delivery leg: came from someone other than the granted relay
    kNoGrant,          // no grant for this exact (src,dst,relay) triple
    kNotFromSource,    // forward leg: not from the source member, or its link is inactive
    kDstInactive,      // destination unknown or not active
    kDstNoEndpoint,    // destination's learned endpoint is gone (expired/never learned)
    kBudget,           // pair or global relay rate budget
    kDeliveryPlan,     // PlanDelivery refused the frame (size/endpoint)
    kForwardSend,      // the relay's own sendto to the destination failed
    kBadControl,       // a reverse request in any shape but the 4-byte NACK: never forwarded
    kShortBody,        // a relayed body too short to be a framed input message
    kRouteChanged,     // send side: the route moved since the frame that proved it arrived
    kNoRule,           // send side: no outbound relay rule for this destination (not an error)
    kDirectActive,     // send side: the direct link works, so nothing needs the relay
    kCount
};

constexpr const char* DropReasonName(DropReason reason) {
    switch (reason) {
    case DropReason::kBadHeader: return "bad_header";
    case DropReason::kReservedVPort: return "reserved_vport";
    case DropReason::kBadMemberIds: return "bad_member_ids";
    case DropReason::kUnknownSource: return "unknown_source";
    case DropReason::kUnknownSrc: return "unknown_src";
    case DropReason::kRelayInactive: return "relay_inactive";
    case DropReason::kNotTheRelay: return "not_the_relay";
    case DropReason::kNoGrant: return "no_grant";
    case DropReason::kNotFromSource: return "not_from_source";
    case DropReason::kDstInactive: return "dst_inactive";
    case DropReason::kDstNoEndpoint: return "dst_no_endpoint";
    case DropReason::kBudget: return "rate_budget";
    case DropReason::kDeliveryPlan: return "delivery_plan";
    case DropReason::kForwardSend: return "forward_send";
    case DropReason::kBadControl: return "bad_control";
    case DropReason::kShortBody: return "short_body";
    case DropReason::kRouteChanged: return "route_changed";
    case DropReason::kNoRule: return "no_rule";
    case DropReason::kDirectActive: return "direct_active";
    default: return "none";
    }
}

// `rate_ok` is the transport-side per-sender/global budget; everything else is pure table
// lookup, so every attack case can be tested against the same function the transport calls.
// `reason` (optional) receives why the frame was dropped; kNone on deliver/forward.
constexpr Route DecideRoute(const Snapshot& snapshot, const Header& header,
                            std::uint16_t dest_vport, std::uint16_t src_vport,
                            std::uint32_t from_addr_nbo, std::uint16_t from_port_nbo,
                            bool rate_ok, DropReason* reason = nullptr) {
    const auto drop = [&](DropReason why) {
        if (reason != nullptr) {
            *reason = why;
        }
        return Route::kDrop;
    };
    if (reason != nullptr) {
        *reason = DropReason::kNone;
    }
    if (header.magic[0] != 'S' || header.magic[1] != 'R' || header.magic[2] != 'Y' ||
        header.magic[3] != '1' || header.version != kVersion || header.hops != kMaxHops) {
        return drop(DropReason::kBadHeader);
    }
    // Relay frames must never reach the internal signaling/control queue or any non-game vport.
    if (IsReservedVPort(dest_vport) || IsReservedVPort(src_vport)) {
        return drop(DropReason::kReservedVPort);
    }
    if (header.src_member == 0 || header.dst_member == 0 || header.relay_member == 0 ||
        header.src_member == header.dst_member || header.src_member == header.relay_member ||
        header.dst_member == header.relay_member) {
        return drop(DropReason::kBadMemberIds);
    }
    const MemberEntry* from = FindMemberByEndpoint(snapshot, from_addr_nbo, from_port_nbo);
    if (from == nullptr) {
        return drop(DropReason::kUnknownSource); // the UDP source is not a current member endpoint
    }
    const MemberEntry* src = FindMemberById(snapshot, header.src_member);
    if (src == nullptr) {
        return drop(DropReason::kUnknownSrc);
    }
    const MemberEntry* relay = FindMemberById(snapshot, header.relay_member);
    if (relay == nullptr || !relay->active) {
        return drop(DropReason::kRelayInactive);
    }

    if (header.dst_member == snapshot.self_member) {
        // Only the relay granted for this exact pair may deliver, and the datagram must come
        // from that relay's endpoint. The header's source endpoint is not trusted or compared:
        // the game is handed the snapshot endpoint (the address it already knows for the member),
        // so a symmetric-NAT learned port different from the sender's advertised port still
        // works. Spoofing is prevented by the grant plus the relay-source check, not by the
        // header value.
        if (from->id != header.relay_member) {
            return drop(DropReason::kNotTheRelay);
        }
        if (!HasGrant(snapshot, header.src_member, header.dst_member, header.relay_member)) {
            return drop(DropReason::kNoGrant);
        }
        return Route::kDeliver;
    }

    if (header.relay_member == snapshot.self_member) {
        // Relay leg: the datagram must come from the source member itself (a direct link), and
        // the destination must have granted this relay for the pair.
        if (from->id != header.src_member || !src->active) {
            return drop(DropReason::kNotFromSource);
        }
        if (!HasGrant(snapshot, header.src_member, header.dst_member, header.relay_member)) {
            return drop(DropReason::kNoGrant);
        }
        const MemberEntry* dst = FindMemberById(snapshot, header.dst_member);
        // The destination only has to be an active member of this room. Its *advertised* endpoint
        // may be unknown (port 0): what matters here is the authenticated direct link, which is
        // exactly what lets the relay carry the pair. The forward target below is the endpoint
        // the relay learned on that link, never the advertised one.
        if (dst == nullptr || !dst->active) {
            return drop(DropReason::kDstInactive);
        }
        if (dst->addr_nbo == 0 || dst->port_nbo == 0) {
            // An active link always yields an endpoint in the snapshot the pass builds; without
            // one there is nothing to send to. Never broadcast and never reflect.
            return drop(DropReason::kDstNoEndpoint);
        }
        if (!rate_ok) {
            return drop(DropReason::kBudget);
        }
        return Route::kForward;
    }
    return drop(DropReason::kDstInactive); // not addressed to us and not our relay leg
}

// ---- delivery plan used by the transport -----------------------------------------------
struct Delivery {
    std::uint16_t dest_vport = 0;
    std::uint32_t src_addr_nbo = 0;
    std::uint16_t src_port_nbo = 0;
    std::uint16_t src_vport = 0;
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
};

// Builds exactly what the game socket receives. Only valid after DecideRoute() returned
// kDeliver. The source endpoint comes from the snapshot, never from the header.
constexpr bool PlanDelivery(const Snapshot& snapshot, const Header& header,
                            std::uint16_t dest_vport, const std::uint8_t* frame,
                            std::size_t frame_size, Delivery* out) {
    const MemberEntry* src = FindMemberById(snapshot, header.src_member);
    if (src == nullptr || src->addr_nbo == 0 || src->port_nbo == 0 ||
        IsReservedVPort(dest_vport) || IsReservedVPort(header.src_vport) ||
        frame_size < 2 * sizeof(std::uint16_t) + sizeof(Header)) {
        return false;
    }
    out->dest_vport = dest_vport;
    out->src_addr_nbo = src->addr_nbo;
    out->src_port_nbo = src->port_nbo;
    out->src_vport = header.src_vport;
    out->payload = frame + 2 * sizeof(std::uint16_t) + sizeof(Header);
    out->payload_size = frame_size - 2 * sizeof(std::uint16_t) - sizeof(Header);
    return true;
}

// ---- relay assignment decision ---------------------------------------------------------
enum class AssignAction : std::uint8_t {
    kDrop = 0,
    kGrant = 1,           // destination -> relay: record the forwarding grant
    kForwardToSource = 2, // host -> source: pass the destination's assignment on
    kInstallRule = 3,     // host -> source: install the outbound rule
    kGrantAndForward = 4, // destination-is-host -> relay: grant and pass the assignment on
};

struct AssignView {
    std::uint16_t self_member = 0;
    std::uint16_t host_member = 0;
    std::uint16_t from_member = 0; // authenticated UDP source
    std::uint16_t src_member = 0;
    std::uint16_t dst_member = 0;
    std::uint16_t relay_member = 0;
    std::uint16_t assigner = 0;
    bool from_active = false;
    bool src_active = false;
    // The destination member exists in this room's peer view. Its advertised endpoint does not
    // have to be known: an outbound rule is keyed by member id, so a pair whose destination is
    // published with port 0 can still be carried by the relay.
    bool dst_known = false;
    // The receiver has (or is still trying to get) a direct link to the destination.
    bool self_link_to_dst_active = false;
    bool past_grace = false;
    bool rate_ok = false;
    bool host_has_src_link = false;
    // Host-in-pair fallback: the source accepts a relay-forwarded assignment only when it has an
    // active link to that relay (the only path it could use anyway).
    bool self_link_to_relay_active = false;
};

// The only authority for installing an outbound rule is the destination, relayed by the room
// host: C cannot name itself relay for an arbitrary destination. The destination itself records
// the grant on the relay (first branch). When the host is a member of the pair there is no
// third-party authority; relayed delivery still requires the destination's grant, and the rule
// is not installed in that case.
constexpr AssignAction DecideAssign(const AssignView& v) {
    if (v.self_member == 0 || v.from_member == 0 || v.src_member == 0 || v.dst_member == 0 ||
        v.relay_member == 0 || v.assigner == 0) {
        return AssignAction::kDrop;
    }
    if (v.src_member == v.dst_member || v.src_member == v.relay_member ||
        v.dst_member == v.relay_member || v.assigner != v.dst_member) {
        return AssignAction::kDrop;
    }
    if (!v.from_active) {
        return AssignAction::kDrop;
    }
    // Host forwards the destination's assignment to the source (B -> host -> A). Checked before
    // the grant branch so a host that is also the relay still forwards; the signaling handler
    // records the grant in that case too.
    if (v.self_member == v.host_member && v.from_member == v.dst_member &&
        v.src_member != v.self_member && v.host_has_src_link && v.rate_ok) {
        return AssignAction::kForwardToSource;
    }
    // Host-in-pair: there is no third-party authority, so the chosen relay records the grant and
    // forwards the destination's own assignment to the source. This only ever happens for a pair
    // that contains the host.
    if (v.from_member == v.dst_member && v.dst_member == v.assigner &&
        v.relay_member == v.self_member && v.src_member != v.self_member &&
        (v.host_member == v.src_member || v.host_member == v.dst_member)) {
        return v.src_active && v.rate_ok ? AssignAction::kGrantAndForward : AssignAction::kDrop;
    }
    // Destination grants the relay for the pair (B -> C).
    if (v.from_member == v.dst_member && v.dst_member == v.assigner &&
        v.relay_member == v.self_member && v.src_member != v.self_member) {
        return v.src_active && v.rate_ok ? AssignAction::kGrant : AssignAction::kDrop;
    }
    // Source is itself the host: the destination's assignment arrives directly from it.
    if (v.self_member == v.src_member && v.self_member == v.host_member &&
        v.from_member == v.dst_member && v.relay_member != v.self_member &&
        v.dst_member != v.self_member && v.dst_known && !v.self_link_to_dst_active &&
        v.past_grace && v.rate_ok) {
        return AssignAction::kInstallRule;
    }
    // Source installs the rule, only when the assignment came from the host and the pair really
    // is not directly connected.
    if (v.self_member == v.src_member && v.from_member == v.host_member &&
        v.host_member != 0 && v.host_member != v.dst_member &&
        v.relay_member != v.self_member && v.dst_member != v.self_member && v.dst_known &&
        !v.self_link_to_dst_active && v.past_grace && v.rate_ok) {
        return AssignAction::kInstallRule;
    }
    // Host-in-pair: the source accepts the assignment relayed by the named relay, only for a
    // pair that contains the host, only from a relay it can actually reach, and only while no
    // direct link to the destination exists. No cryptographic proof is possible here; see the
    // trust model in RELAY-DESIGN.md.
    if (v.self_member == v.src_member && v.from_member == v.relay_member &&
        (v.host_member == v.dst_member || v.host_member == v.src_member) &&
        v.relay_member != v.self_member && v.dst_member != v.self_member && v.dst_known &&
        v.self_link_to_relay_active && !v.self_link_to_dst_active && v.past_grace &&
        v.rate_ok) {
        return AssignAction::kInstallRule;
    }
    return AssignAction::kDrop;
}

// The direct-path grace is measured from the moment the handshake actually started. A peer whose
// handshake has not started yet (started_ms == 0) is never past the grace: relaying immediately
// would race the handshake that is about to make the pair direct.
constexpr bool PastRelayGrace(bool timed_out, bool pending, bool handshake_started,
                             std::int64_t started_ms, std::int64_t now_ms,
                             std::int64_t grace_ms) {
    if (timed_out) {
        return true;
    }
    if (!pending || !handshake_started || started_ms == 0) {
        return false;
    }
    return now_ms - started_ms >= grace_ms;
}

// A transport snapshot is tagged with the epoch it was built under. Anything that is not exactly
// the current epoch (stale after Reset/Clear/Start/Stop, or from another context) is refused.
constexpr bool AcceptGeneration(std::uint64_t current, std::uint64_t incoming) {
    return incoming == current;
}

// ---- relay selection (destination side) ------------------------------------------------
//
// The destination measures its own link to the candidate; it has to trust the candidate's report
// for the candidate->source leg. The reported value is clamped to half the measured local RTT so
// a candidate cannot claim a near-zero cross leg to win selection, and ties go to the lower
// member id (the host is usually the lowest) so the choice is stable.
struct Candidate {
    std::uint16_t member = 0;
    bool self_link = false;
    std::uint32_t self_rtt_ms = 0;
    bool dest_link = false;
    std::uint32_t dest_rtt_ms = 0;
};

constexpr std::uint32_t Cost(std::uint32_t rtt_ms) {
    return rtt_ms == 0 ? kUnknownRttMs : rtt_ms;
}

constexpr std::uint32_t ClampReported(std::uint32_t reported_ms, std::uint32_t measured_ms) {
    // 0 is the "no RTT reported" sentinel everywhere else; it must not score at the clamp floor
    // and outrank a genuinely measured candidate.
    if (reported_ms == 0) {
        return kUnknownRttMs;
    }
    const std::uint32_t floor = Cost(measured_ms) / 2;
    return reported_ms > floor ? reported_ms : floor;
}

constexpr std::uint16_t ChooseRelay(const Candidate* candidates, std::size_t count) {
    std::uint16_t best = 0;
    std::uint32_t best_cost = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const Candidate& c = candidates[i];
        if (c.member == 0 || !c.self_link || !c.dest_link) {
            continue;
        }
        const std::uint32_t a = Cost(c.self_rtt_ms);
        const std::uint32_t b = ClampReported(c.dest_rtt_ms, c.self_rtt_ms);
        const std::uint32_t cost = a > b ? a : b;
        if (best == 0 || cost < best_cost || (cost == best_cost && c.member < best)) {
            best = c.member;
            best_cost = cost;
        }
    }
    return best;
}

// ---- test-only block rule --------------------------------------------------------------
//
// Only compiled when EXMBO_TEST_NET is defined (the CMake test targets set it). In a release
// binary the environment variable does nothing.
#ifdef EXMBO_TEST_NET
struct BlockedPair {
    std::uint16_t a = 0;
    std::uint16_t b = 0;
};

constexpr bool PairBlocked(const BlockedPair* pairs, std::size_t count, std::uint16_t a,
                           std::uint16_t b) {
    for (std::size_t i = 0; i < count; ++i) {
        if ((pairs[i].a == a && pairs[i].b == b) || (pairs[i].a == b && pairs[i].b == a)) {
            return true;
        }
    }
    return false;
}

// Decimal member ids separated by '-' and pairs by ',', e.g. "3-5,2-4". Digit count and value are
// capped before the multiply, so a long number cannot wrap into an unintended pair.
inline std::size_t ParseBlockedPairs(std::string_view spec, BlockedPair* out,
                                     std::size_t capacity) {
    constexpr unsigned kMaxMemberId = 0xFFFF;
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < spec.size() && count < capacity) {
        while (i < spec.size() && (spec[i] == ' ' || spec[i] == ',')) {
            ++i;
        }
        unsigned first = 0;
        unsigned first_digits = 0;
        while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9' && first_digits < 5) {
            first = first * 10 + static_cast<unsigned>(spec[i] - '0');
            ++first_digits;
            ++i;
        }
        while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
            ++i; // too many digits: value is invalid
            first_digits = 6;
        }
        if (first_digits == 0 || first_digits > 5 || i >= spec.size() || spec[i] != '-') {
            while (i < spec.size() && spec[i] != ',') {
                ++i;
            }
            continue;
        }
        ++i;
        unsigned second = 0;
        unsigned second_digits = 0;
        while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9' && second_digits < 5) {
            second = second * 10 + static_cast<unsigned>(spec[i] - '0');
            ++second_digits;
            ++i;
        }
        while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
            ++i;
            second_digits = 6;
        }
        if (second_digits == 0 || second_digits > 5 || first > kMaxMemberId ||
            second > kMaxMemberId || first == 0 || second == 0 || first == second) {
            while (i < spec.size() && spec[i] != ',') {
                ++i;
            }
            continue;
        }
        out[count++] = BlockedPair{static_cast<std::uint16_t>(first),
                                   static_cast<std::uint16_t>(second)};
    }
    return count;
}
#endif // EXMBO_TEST_NET

// ---- rate windows ----------------------------------------------------------------------
struct RateWindow {
    std::int64_t window_ms = 0;
    std::uint32_t count = 0;
};

constexpr bool AllowRate(RateWindow& window, std::int64_t now_ms, std::uint32_t per_second) {
    if (window.window_ms == 0 || now_ms < window.window_ms ||
        now_ms - window.window_ms >= 1000) {
        window.window_ms = now_ms;
        window.count = 0;
    }
    if (window.count >= per_second) {
        return false;
    }
    ++window.count;
    return true;
}

// Bounded table of per-key windows: only authenticated keys are inserted, a full table refuses a
// new key instead of growing, and Clear() drops everything (used whenever the room/member
// snapshot changes).
template <std::size_t Capacity>
struct RateTable {
    struct Slot {
        std::uint32_t key = 0;
        RateWindow window{};
    };
    Slot slots[Capacity]{};
    std::size_t used = 0;

    bool Take(std::uint32_t key, std::int64_t now_ms, std::uint32_t per_second) {
        if (key == 0) {
            return false;
        }
        for (std::size_t i = 0; i < used; ++i) {
            if (slots[i].key == key) {
                return AllowRate(slots[i].window, now_ms, per_second);
            }
        }
        if (used >= Capacity) {
            return false;
        }
        slots[used].key = key;
        slots[used].window = RateWindow{};
        ++used;
        return AllowRate(slots[used - 1].window, now_ms, per_second);
    }

    void Clear() {
        for (std::size_t i = 0; i < used; ++i) {
            slots[i] = Slot{};
        }
        used = 0;
    }
};

} // namespace P2PRelayPolicy
