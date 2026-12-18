// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for the one-hop relay. Every case calls P2PRelayPolicy::DecideRoute, the same function
// the transport runs on a received relay frame, with a snapshot built exactly like the transport
// builds it. The playtest of 2026-12-06 established only the pairs that went through the host;
// the relay is the fallback for a pair whose NATs cannot be traversed.
//
// Four members, A=P3, C=P1, D=P2, B=P4. A-B is blocked, C and D are reachable from both:
//
//   A - C : 20 ms          A - D : 40 ms          A - B : blocked
//   C - B : 30 ms          D - B : 90 ms
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "p2p_relay_policy.h"

namespace {

using namespace P2PRelayPolicy;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

constexpr std::uint16_t kSelf = 5; // B
constexpr std::uint16_t kA = 3;
constexpr std::uint16_t kC = 1;
constexpr std::uint16_t kD = 2;
constexpr std::uint32_t kAddrA = 0xCB007103; // documentation-only
constexpr std::uint16_t kPortA = 40001;
constexpr std::uint32_t kAddrC = 0xCB007101;
constexpr std::uint16_t kPortC = 40003;
constexpr std::uint32_t kAddrD = 0xCB007102;
constexpr std::uint16_t kPortD = 40004;
constexpr std::uint32_t kAddrB = 0xCB007105;
constexpr std::uint16_t kPortB = 40005;
constexpr std::uint16_t kGameVPort = 0x0030;

// At B (the destination): A is not directly reachable; C and D are.
const MemberEntry kMembersB[] = {
    {kA, kAddrA, kPortA, /*active=*/false},
    {kC, kAddrC, kPortC, true},
    {kD, kAddrD, kPortD, true},
    {kSelf, kAddrB, kPortB, true},
};
// At C (the relay): both legs are established.
const MemberEntry kMembersC[] = {
    {kA, kAddrA, kPortA, true},
    {kC, kAddrC, kPortC, true},
    {kD, kAddrD, kPortD, true},
    {kSelf, kAddrB, kPortB, true},
};

Header MakeFrame(std::uint16_t src, std::uint16_t dst, std::uint16_t relay,
                 std::uint32_t src_addr, std::uint16_t src_port) {
    Header header{};
    header.src_member = src;
    header.dst_member = dst;
    header.relay_member = relay;
    header.src_addr_nbo = src_addr;
    header.src_port_nbo = src_port;
    header.src_vport = 0x1234;
    return header;
}

std::vector<std::uint8_t> WrapForTest(const Header& header, std::uint16_t dest_vport) {
    std::vector<std::uint8_t> frame(2 * sizeof(std::uint16_t) + sizeof(Header) + 4);
    const std::uint16_t marker = kRelayVPort;
    std::memcpy(frame.data(), &marker, sizeof(marker));
    std::memcpy(frame.data() + sizeof(marker), &dest_vport, sizeof(dest_vport));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t), &header, sizeof(header));
    return frame;
}

Snapshot MakeSnapshot(std::uint16_t self_member, const MemberEntry* members,
                      std::size_t member_count, const RuleEntry* rules, std::size_t rule_count,
                      const GrantEntry* grants, std::size_t grant_count) {
    Snapshot snapshot{};
    snapshot.self_member = self_member;
    snapshot.members = members;
    snapshot.member_count = member_count;
    snapshot.rules = rules;
    snapshot.rule_count = rule_count;
    snapshot.grants = grants;
    snapshot.grant_count = grant_count;
    return snapshot;
}

} // namespace

int main() {
    // ---- selection ---------------------------------------------------------------------
    const Candidate four_way[] = {
        {kC, true, 20, true, 30}, // worst hop 30 ms
        {kD, true, 40, true, 90}, // worst hop 90 ms
        {7, false, 5, true, 5},   // not directly reachable
        {8, true, 10, false, 0},  // no reported path to the blocked member
    };
    Check(ChooseRelay(four_way, 4) == kC, "relay is the member with the best worst hop");
    Check(ChooseRelay(nullptr, 0) == 0, "no candidates means no relay");

    const Candidate tie[] = {{6, true, 10, true, 10}, {kC, true, 10, true, 10}};
    Check(ChooseRelay(tie, 2) == kC, "ties go to the lower member id");

    // A candidate cannot claim a near-zero cross leg to win: the reported value is clamped to
    // half the locally measured RTT.
    const Candidate liar[] = {{kC, true, 200, true, 1}, {kD, true, 60, true, 60}};
    Check(ChooseRelay(liar, 2) == kD, "a lying near-zero report does not beat a real link");
    Check(ClampReported(1, 200) == 100, "reported RTT floor is half the measured RTT");

    // ---- framing -----------------------------------------------------------------------
    const Header frame = MakeFrame(kA, kSelf, kC, kAddrA, kPortA);
    Check(sizeof(Header) == 20, "relay header is fixed at 20 bytes");
    const std::uint8_t* bytes = reinterpret_cast<const std::uint8_t*>(&frame);
    Check(HasMagic(bytes, sizeof(frame)), "magic recognised");
    Check(!HasMagic(bytes, sizeof(frame) - 1), "short frame is not a relay frame");

    // ---- positive path: A -> C -> B ----------------------------------------------------
    const GrantEntry forward_grant[] = {{kA, kSelf, kC}}; // C's grant for forwarding
    const GrantEntry inbound_grant[] = {{kA, kSelf, kC}}; // B's grant for delivery
    const auto forward_snapshot = MakeSnapshot(
        kC, kMembersC, sizeof(kMembersC) / sizeof(kMembersC[0]), nullptr, 0, forward_grant,
        1);
    const auto inbound_snapshot = MakeSnapshot(
        kSelf, kMembersB, sizeof(kMembersB) / sizeof(kMembersB[0]), nullptr, 0, inbound_grant,
        1);
    Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA,
                      /*rate_ok=*/true) == Route::kForward,
          "the granted relay forwards the frame");
    Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, kAddrC, kPortC,
                      /*rate_ok=*/false) == Route::kDeliver,
          "the destination delivers the relayed frame");

    // Symmetric NAT: the destination keeps a learned endpoint for the source that differs from
    // the source's advertised (header) endpoint. Delivery still happens, and the game must be
    // handed the snapshot endpoint, not the header value.
    Header learned = frame;
    learned.src_addr_nbo = 0xCB0071AA;
    learned.src_port_nbo = 49999;
    Check(DecideRoute(inbound_snapshot, learned, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
              Route::kDeliver,
          "delivery does not require the header endpoint to equal the snapshot");
    {
        auto delivered_frame = WrapForTest(learned, kGameVPort);
        Delivery delivery{};
        Check(PlanDelivery(inbound_snapshot, learned, kGameVPort, delivered_frame.data(),
                           delivered_frame.size(), &delivery),
              "delivery plan builds for a learned endpoint");
        Check(delivery.src_addr_nbo == kAddrA && delivery.src_port_nbo == kPortA,
              "delivery uses the snapshot endpoint, never the header's");
        Check(delivery.src_vport == learned.src_vport && delivery.dest_vport == kGameVPort,
              "delivery keeps the source and destination vports");
    }

    // A non-member source is dropped.
    Header non_member = frame;
    non_member.src_member = 99;
    Check(DecideRoute(inbound_snapshot, non_member, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
              Route::kDrop,
          "a non-member source is dropped");

    // ---- internal-channel injection ----------------------------------------------------
    // dest_vport 0xFFFF would land in the signaling/control queue; 0 and the relay marker are
    // not game ports either.
    for (const std::uint16_t reserved : {static_cast<std::uint16_t>(0xFFFF),
                                         static_cast<std::uint16_t>(0),
                                         static_cast<std::uint16_t>(kRelayVPort)}) {
        Check(DecideRoute(inbound_snapshot, frame, reserved, 0x1234, kAddrC, kPortC, true) ==
                  Route::kDrop,
              "reserved destination vport is rejected");
        Check(DecideRoute(inbound_snapshot, frame, kGameVPort, reserved, kAddrC, kPortC, true) ==
                  Route::kDrop,
              "reserved source vport is rejected");
    }

    // ---- relay spoofing ----------------------------------------------------------------
    // A different member (D) claims to be the relay; only C was granted and only C's endpoint
    // matches.
    Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, kAddrD, kPortD, true) ==
              Route::kDrop,
          "a different member cannot deliver as the relay");
    // D names itself as relay for the pair B did not grant.
    Header other_relay = frame;
    other_relay.relay_member = kD;
    Check(DecideRoute(inbound_snapshot, other_relay, kGameVPort, 0x1234, kAddrD, kPortD, true) ==
              Route::kDrop,
          "an ungranted relay is rejected");
    // A member that is not named in the frame drops it rather than forwarding.
    Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrD, kPortD, true) ==
              Route::kDrop,
          "a member that is not the named relay drops");
    // The relay must receive from the source member, not from another member claiming its id.
    Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrD, kPortD, true) ==
              Route::kDrop,
          "relay leg requires the source member's endpoint");
    // No grant: the pair was not assigned to this relay.
    const auto no_grant_snapshot = MakeSnapshot(
        kC, kMembersC, sizeof(kMembersC) / sizeof(kMembersC[0]), nullptr, 0, nullptr, 0);
    const auto no_grant_inbound = MakeSnapshot(
        kSelf, kMembersB, sizeof(kMembersB) / sizeof(kMembersB[0]), nullptr, 0, nullptr, 0);
    Check(DecideRoute(no_grant_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA, true) ==
              Route::kDrop,
          "no grant means no forwarding");
    Check(DecideRoute(no_grant_inbound, frame, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
              Route::kDrop,
          "no grant means no delivery");

    // Unknown UDP source: a non-member, or a member at the wrong port.
    Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, 0x0A000001, 1234, true) ==
              Route::kDrop,
          "a non-member UDP source is dropped");
    Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, kAddrC, kPortC + 1, true) ==
              Route::kDrop,
          "a member at a different source port is dropped");

    // The header's source endpoint is not trusted; a zero value still delivers using the
    // snapshot endpoint (the member must exist and be known).
    Header no_source = frame;
    no_source.src_addr_nbo = 0;
    Check(DecideRoute(inbound_snapshot, no_source, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
              Route::kDeliver,
          "header source endpoint is ignored on delivery");
    Header two_hops = frame;
    two_hops.hops = 2;
    Check(DecideRoute(forward_snapshot, two_hops, kGameVPort, 0x1234, kAddrA, kPortA, true) ==
              Route::kDrop,
          "a frame that already hopped is dropped");
    Header self_addressed = frame;
    self_addressed.dst_member = self_addressed.src_member;
    Check(DecideRoute(inbound_snapshot, self_addressed, kGameVPort, 0x1234, kAddrC, kPortC,
                      true) == Route::kDrop,
          "self-addressed frame is dropped");
    Header bad_magic = frame;
    bad_magic.magic[3] = '2';
    Check(DecideRoute(inbound_snapshot, bad_magic, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
              Route::kDrop,
          "wrong magic is dropped");

    // Rate-limited forwarding is dropped.
    Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA,
                      /*rate_ok=*/false) == Route::kDrop,
          "rate-limited relay drops");

    // ---- a destination published with UDP port 0 ---------------------------------------
    // The matching server can publish a member before its first STUN ping, so the game is handed
    // (addr, 0). The pair is then a relay candidate, not a drop: the outbound rule is keyed by
    // member id, and the member is identified by its address because the port is unknown.
    {
        const MemberEntry port_zero[] = {
            {kA, kAddrA, 0, /*active=*/false},  {kC, kAddrC, kPortC, true},
            {kD, kAddrD, kPortD, true},         {kSelf, kAddrB, kPortB, true},
        };
        const auto zero_snapshot = MakeSnapshot(kSelf, port_zero, 4, nullptr, 0, inbound_grant, 1);
        std::uint16_t matched = 0;
        Check(MatchRuleDestination(zero_snapshot, kAddrA, 0, &matched) && matched == kA,
              "a port-0 destination is identified by its address for the relay rule");
        Check(!MatchRuleDestination(zero_snapshot, 0, 0, &matched),
              "an address-less destination is never attributed to a member");
        Check(!MatchRuleDestination(zero_snapshot, kAddrD, 0, &matched) || matched == kD,
              "a different address matches only its own member");

        // Two members behind one public address cannot be told apart by address alone; guessing
        // would send one member's game traffic to the other.
        const MemberEntry shared_addr[] = {
            {kA, kAddrA, 0, false}, {kD, kAddrA, 0, false}, {kSelf, kAddrB, kPortB, true},
        };
        const auto shared_snapshot = MakeSnapshot(kSelf, shared_addr, 3, nullptr, 0, nullptr, 0);
        Check(!MatchRuleDestination(shared_snapshot, kAddrA, 0, &matched),
              "an address shared by two members is ambiguous and refused");

        // Delivery still needs a source endpoint for the game: DecideRoute accepts the pair, but
        // PlanDelivery refuses a snapshot member whose endpoint is not complete.
        Header from_a = MakeFrame(kA, kSelf, kC, kAddrA, 0);
        auto wrapped = WrapForTest(from_a, kGameVPort);
        Delivery delivery{};
        Check(!PlanDelivery(zero_snapshot, from_a, kGameVPort, wrapped.data(), wrapped.size(),
                            &delivery),
              "a port-0 source endpoint is never handed to the game");
    }

    // ---- rate limiter ------------------------------------------------------------------
    RateWindow window{};
    std::uint32_t allowed = 0;
    for (std::uint32_t i = 0; i < kPairRatePerSecond + 10; ++i) {
        if (AllowRate(window, 5000, kPairRatePerSecond)) {
            ++allowed;
        }
    }
    Check(allowed == kPairRatePerSecond, "exactly one second's cap is allowed");
    Check(!AllowRate(window, 5999, kPairRatePerSecond), "the cap holds inside the second");
    Check(AllowRate(window, 6000, kPairRatePerSecond), "the cap resets after a second");

    // A bounded table refuses junk keys past its capacity instead of growing, and Clear() drops
    // the poisoned entries so a later room starts empty.
    {
        RateTable<64> table;
        bool all = true;
        for (std::uint32_t i = 1; i <= 64; ++i) {
            all = all && table.Take(i << 16, 5000, kPairRatePerSecond);
        }
        Check(all, "64 distinct authenticated keys fit the table");
        Check(!table.Take(65u << 16, 5000, kPairRatePerSecond),
              "a 65th key is refused, not allocated");
        Check(table.Take(1u << 16, 5000, kPairRatePerSecond), "an existing key still works");
        table.Clear();
        Check(table.Take(65u << 16, 6000, kPairRatePerSecond),
              "after a room/snapshot change the table is reusable");
    }

    // ---- test-only block rule ----------------------------------------------------------
    BlockedPair pairs[8]{};
    Check(ParseBlockedPairs("3-5,2-4", pairs, 8) == 2, "two pairs parsed");
    Check(PairBlocked(pairs, 2, 3, 5) && PairBlocked(pairs, 2, 5, 3),
          "a pair is blocked in both directions");
    Check(!PairBlocked(pairs, 2, 3, 4), "unnamed pair is not blocked");
    Check(ParseBlockedPairs(" 3-5 , 2-4 , ", pairs, 8) == 2, "whitespace and trailing comma");
    Check(ParseBlockedPairs("3-3,0-1,x-2,3-", pairs, 8) == 0, "malformed entries are ignored");
    Check(ParseBlockedPairs("", pairs, 8) == 0, "empty spec blocks nothing");
    Check(ParseBlockedPairs("999999999999-7", pairs, 8) == 0, "overflowing id is rejected");
    Check(!PairBlocked(pairs, 0, 3, 5), "empty block list blocks nothing");

    // ---- assignment decision ------------------------------------------------------------
    AssignView assign{};
    assign.self_member = kA;
    assign.host_member = 1;
    assign.from_member = 1; // host
    assign.src_member = kA;
    assign.dst_member = kSelf;
    assign.relay_member = kC;
    assign.assigner = kSelf;
    assign.from_active = true;
    assign.dst_known = true;
    assign.self_link_to_dst_active = false;
    assign.past_grace = true;
    assign.rate_ok = true;
    Check(DecideAssign(assign) == AssignAction::kInstallRule,
          "the source installs a rule forwarded by the host");

    // A destination whose advertised endpoint is still port 0 is a known room member: the rule
    // is keyed by member id, so it can still be installed (change 2). Only an unknown member is
    // refused.
    AssignView unknown_dst = assign;
    unknown_dst.dst_known = false;
    Check(DecideAssign(unknown_dst) == AssignAction::kDrop,
          "an assignment naming a member that is not in the room is dropped");
    AssignView zero_endpoint_dst = assign;
    zero_endpoint_dst.dst_known = true; // member present; endpoint may still be (addr, 0)
    Check(DecideAssign(zero_endpoint_dst) == AssignAction::kInstallRule,
          "a known member with a port-0 endpoint can still get a relay rule");

    // A third member (not the host) cannot install the rule.
    AssignView third = assign;
    third.from_member = kD;
    Check(DecideAssign(third) == AssignAction::kDrop,
          "a third member cannot assign a rule");

    // No rule when the pair has a direct link.
    AssignView direct = assign;
    direct.self_link_to_dst_active = true;
    Check(DecideAssign(direct) == AssignAction::kDrop,
          "an assignment for a directly connected pair is dropped");

    // Still inside the grace window: no rule.
    AssignView early = assign;
    early.past_grace = false;
    Check(DecideAssign(early) == AssignAction::kDrop, "no rule during the direct-path grace");

    // Flooding is bounded by the per-sender rate.
    AssignView flooded = assign;
    flooded.rate_ok = false;
    Check(DecideAssign(flooded) == AssignAction::kDrop, "rate-limited assignment is dropped");

    // Destination grants the relay; the host forwards to the source.
    AssignView grant{};
    grant.self_member = kC;
    grant.host_member = 1;
    grant.from_member = kSelf;
    grant.src_member = kA;
    grant.dst_member = kSelf;
    grant.relay_member = kC;
    grant.assigner = kSelf;
    grant.from_active = true;
    grant.src_active = true;
    grant.dst_known = true;
    grant.rate_ok = true;
    Check(DecideAssign(grant) == AssignAction::kGrant, "the destination grants the relay");
    AssignView forward = grant;
    forward.self_member = 1;
    forward.from_member = kSelf;
    forward.host_has_src_link = true;
    Check(DecideAssign(forward) == AssignAction::kForwardToSource,
          "the host forwards the destination's assignment to the source");
    AssignView forward_flood = forward;
    forward_flood.rate_ok = false;
    Check(DecideAssign(forward_flood) == AssignAction::kDrop,
          "a rate-limited host forward is dropped");

    // ---- host-in-pair authority ------------------------------------------------------
    // Destination is the host: the chosen relay records the grant and forwards the
    // destination's own assignment to the source.
    AssignView host_dst{};
    host_dst.self_member = kC;
    host_dst.host_member = kSelf;
    host_dst.from_member = kSelf; // destination == host
    host_dst.src_member = kA;
    host_dst.dst_member = kSelf;
    host_dst.relay_member = kC;
    host_dst.assigner = kSelf;
    host_dst.from_active = true;
    host_dst.src_active = true;
    host_dst.rate_ok = true;
    Check(DecideAssign(host_dst) == AssignAction::kGrantAndForward,
          "the relay grants and forwards when the destination is the host");
    AssignView host_dst_flood = host_dst;
    host_dst_flood.rate_ok = false;
    Check(DecideAssign(host_dst_flood) == AssignAction::kDrop,
          "host-in-pair forwarding is rate limited");

    // Source accepts the relay-forwarded assignment only for the pair (source, host), only from
    // a relay it can reach, and only while the host is not directly reachable.
    AssignView relayed{};
    relayed.self_member = kA;
    relayed.host_member = kSelf;
    relayed.from_member = kC; // the named relay
    relayed.src_member = kA;
    relayed.dst_member = kSelf;
    relayed.relay_member = kC;
    relayed.assigner = kSelf;
    relayed.from_active = true;
    relayed.dst_known = true;
    relayed.self_link_to_relay_active = true;
    relayed.past_grace = true;
    relayed.rate_ok = true;
    Check(DecideAssign(relayed) == AssignAction::kInstallRule,
          "the source installs a relay-forwarded host-in-pair assignment");
    AssignView relayed_no_link = relayed;
    relayed_no_link.self_link_to_relay_active = false;
    Check(DecideAssign(relayed_no_link) == AssignAction::kDrop,
          "no rule when the source cannot reach the relay");
    AssignView relayed_direct = relayed;
    relayed_direct.self_link_to_dst_active = true;
    Check(DecideAssign(relayed_direct) == AssignAction::kDrop,
          "no relayed rule once the host is directly reachable");
    AssignView relayed_not_host = relayed;
    relayed_not_host.host_member = kD; // the host is not in the pair
    Check(DecideAssign(relayed_not_host) == AssignAction::kDrop,
          "a relay-forwarded assignment is refused for a non-host pair");
    // Host is the source: the relay still forwards, and the source (itself the host) accepts
    // it from the relay.
    AssignView relayed_host_src = relayed;
    relayed_host_src.host_member = kA;
    Check(DecideAssign(relayed_host_src) == AssignAction::kInstallRule,
          "a host that is the source accepts the relay-forwarded assignment");
    AssignView host_src_grant = host_dst;
    host_src_grant.host_member = kA;
    host_src_grant.src_member = kA;
    host_src_grant.dst_member = kSelf;
    Check(DecideAssign(host_src_grant) == AssignAction::kGrantAndForward,
          "the relay grants and forwards when the host is the source");

    // ---- grace -----------------------------------------------------------------------
    Check(PastRelayGrace(true, false, false, 0, 5000, 3000),
          "a dead link is past the grace");
    Check(!PastRelayGrace(false, true, false, 0, 5000, 3000),
          "a pending handshake that never started is inside the grace");
    Check(!PastRelayGrace(false, true, true, 0, 5000, 3000),
          "started_ms == 0 is not past the grace");
    Check(!PastRelayGrace(false, true, true, 4000, 5000, 3000),
          "a handshake started 1 s ago is inside the grace");
    Check(PastRelayGrace(false, true, true, 1000, 5000, 3000),
          "a handshake pending 4 s is past the grace");

    // ---- epoch -----------------------------------------------------------------------
    Check(AcceptGeneration(1, 1), "the current epoch is accepted");
    Check(!AcceptGeneration(8, 7), "a stale pass cannot install its snapshot");
    Check(!AcceptGeneration(7, 8), "a snapshot from another epoch is refused");

    // A cleared grant set authorises nothing (session teardown).
    {
        const auto cleared = MakeSnapshot(kSelf, kMembersB, sizeof(kMembersB) / sizeof(kMembersB[0]),
                                          nullptr, 0, nullptr, 0);
        Check(DecideRoute(cleared, frame, kGameVPort, 0x1234, kAddrC, kPortC, true) ==
                  Route::kDrop,
              "after teardown the old pair authorises nothing");
    }

    // Unknown RTT must not score at the clamp floor.
    Check(ClampReported(0, 200) == kUnknownRttMs, "unknown RTT is treated as unknown");

    // ---- drop reasons -----------------------------------------------------------------
    // Every refusal above is silent towards the peers by design; the reason is what the transport
    // counts per peer and exports, so each gate must report the one it took (2026-12-09: a 2v2
    // split along the relay-rule holders and no log could say whether a frame had been dropped).
    {
        DropReason why = DropReason::kNone;
        Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA, true,
                          &why) == Route::kForward && why == DropReason::kNone,
              "a forwarded frame has no drop reason");

        Header bad = frame;
        bad.version = 9;
        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, bad, kGameVPort, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kBadHeader,
              "a bad header reports bad_header");

        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, frame, 0xFFFF, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kReservedVPort,
              "a reserved vport reports reserved_vport");

        Header dup_ids = frame;
        dup_ids.dst_member = dup_ids.src_member;
        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, dup_ids, kGameVPort, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kBadMemberIds,
              "duplicate member ids report bad_member_ids");

        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, 0x01020304, 40000, true,
                          &why) == Route::kDrop && why == DropReason::kUnknownSource,
              "a non-member UDP source reports unknown_source");

        Header unknown_src = frame;
        unknown_src.src_member = 99;
        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, unknown_src, kGameVPort, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kUnknownSrc,
              "an unknown source member reports unknown_src");

        // D is a member but its link is inactive in B's view: the relay was named but is unusable.
        MemberEntry inactive_relay[4] = {{kA, kAddrA, kPortA, false},
                                         {kC, kAddrC, kPortC, false},
                                         {kD, kAddrD, kPortD, true},
                                         {kSelf, kAddrB, kPortB, true}};
        const GrantEntry c_grant[] = {{kA, kSelf, kC}};
        const auto inactive_snapshot = MakeSnapshot(kSelf, inactive_relay, 4, nullptr, 0, c_grant, 1);
        why = DropReason::kNone;
        Check(DecideRoute(inactive_snapshot, frame, kGameVPort, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kRelayInactive,
              "an inactive relay reports relay_inactive");

        why = DropReason::kNone;
        Check(DecideRoute(inbound_snapshot, frame, kGameVPort, 0x1234, kAddrD, kPortD, true,
                          &why) == Route::kDrop && why == DropReason::kNotTheRelay,
              "delivery from a non-relay reports not_the_relay");

        why = DropReason::kNone;
        Check(DecideRoute(no_grant_inbound, frame, kGameVPort, 0x1234, kAddrC, kPortC, true,
                          &why) == Route::kDrop && why == DropReason::kNoGrant,
              "a missing grant reports no_grant");

        why = DropReason::kNone;
        Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrD, kPortD, true,
                          &why) == Route::kDrop &&
                  (why == DropReason::kNotFromSource || why == DropReason::kNoGrant),
              "a relay-leg frame from the wrong member reports its reason");

        // The relay's own budget refusing a frame is the one drop only the relayed path has.
        why = DropReason::kNone;
        Check(DecideRoute(forward_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA, false,
                          &why) == Route::kDrop && why == DropReason::kBudget,
              "a rate-budget refusal reports rate_budget");

        // A destination with an expired (zero) learned endpoint cannot be forwarded to.
        MemberEntry expired_dst[4] = {{kA, kAddrA, kPortA, true},
                                      {kC, kAddrC, kPortC, true},
                                      {kD, kAddrD, kPortD, true},
                                      {kSelf, kAddrB, 0, true}};
        const auto expired_snapshot = MakeSnapshot(kC, expired_dst, 4, nullptr, 0, c_grant, 1);
        why = DropReason::kNone;
        Check(DecideRoute(expired_snapshot, frame, kGameVPort, 0x1234, kAddrA, kPortA, true,
                          &why) == Route::kDrop && why == DropReason::kDstNoEndpoint,
              "an expired destination endpoint reports dst_no_endpoint");

        Check(std::strcmp(DropReasonName(DropReason::kBudget), "rate_budget") == 0,
              "reason names are stable for net-diag");
    }


    if (failures == 0) {
        std::printf("p2p-relay-policy: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
