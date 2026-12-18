// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Regression for the relay pass/handler glue (T1 in SECURITY-REVIEW-v4).
//
// The policy tests feed hand-built AssignViews and the transport tests drive the relay core; the
// one untested layer was the derivation from the room/peer/link-report maps. A wrong peer lookup
// (e.g. reading the relay's status for self_link_to_relay_active, or starting a relay before the
// first direct attempt) would pass the compile gate. BuildRelayAssignView / BuildRelaySnapshot are
// that glue and are linked here without the emulator.
#include "../gpu/bbnet/shadps4/core/libraries/network/p2p_relay_core.h"
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_internal.h"

#include <cstdio>
#include <cstring>

using namespace Libraries::Np::NpMatching2;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

// A counter, not assert(): the test must still fail under -DNDEBUG.
#define CHECK(expr) Check((expr), #expr)

constexpr OrbisNpMatching2RoomId kRoom = 9;
constexpr OrbisNpMatching2RoomMemberId kSelf = 5;   // destination B in the pass tests
constexpr OrbisNpMatching2RoomMemberId kHost = 1;
constexpr OrbisNpMatching2RoomMemberId kRelay = 2;
constexpr OrbisNpMatching2RoomMemberId kSrc = 3;
constexpr OrbisNpMatching2RoomMemberId kDst = 4;
constexpr OrbisNpMatching2RoomMemberId kThird = 6;

// Documentation-only endpoints (RFC 5737), never real peers.
u32 AddrOf(OrbisNpMatching2RoomMemberId id) {
    return 0xCB007100u + id;
}
u16 PortOf(OrbisNpMatching2RoomMemberId id) {
    return static_cast<u16>(40000 + id);
}

MemberCache Member(OrbisNpMatching2RoomMemberId id) {
    MemberCache m{};
    m.member_id = id;
    m.addr = AddrOf(id);
    m.port = PortOf(id);
    return m;
}

PeerInfo Peer(OrbisNpMatching2RoomMemberId id, s32 status, bool expired = false,
              bool started = false, std::int64_t started_ms = 0) {
    PeerInfo p{};
    p.member_id = id;
    p.status = status;
    p.addr = AddrOf(id);
    p.port = PortOf(id);
    p.handshake_expired = expired;
    p.handshake_started = started;
    p.handshake_started_ms = started_ms;
    p.ping_us = 5000;
    p.endpoint_room_id = kRoom;
    return p;
}

PeerLinkReport Report(OrbisNpMatching2RoomMemberId seen, bool active) {
    PeerLinkReport r{};
    r.room_id = kRoom;
    r.received_ms = 1000;
    r.active[seen] = active;
    r.rtt_ms[seen] = 10;
    return r;
}

bool HasGrant(const RelaySnapshot& snap, u16 src, u16 dst, u16 relay) {
    for (const auto& g : snap.grants) {
        if (g.src_member == src && g.dst_member == dst && g.relay_member == relay) {
            return true;
        }
    }
    return false;
}

bool HasRule(const RelaySnapshot& snap, u16 dst, u16 relay) {
    for (const auto& r : snap.rules) {
        if (r.dst_member == dst && r.relay_member == relay) {
            return true;
        }
    }
    return false;
}

void MakePassContext(ContextObject& ctx) {
    ctx.ctx_id = 1;
    ctx.my_member_id = kSelf;
    ctx.room_id = kRoom;
    RoomCache& room = ctx.room_cache[kRoom];
    room = RoomCache{};
    room.room_id = kRoom;
    room.signaling_main_member = kRelay;
    for (const auto id : {kSrc, kSelf, kRelay}) {
        room.members[id] = Member(id);
    }
    ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnInactive, /*expired=*/true);
    ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
    // The room was already established (an earlier pass set relay_room_id); an incoming link
    // report must not be discarded as "different room".
    ctx.relay_room_id = kRoom;
    ctx.link_reports[kRelay] = Report(kSrc, true);
}

// ---- pass: fresh vs timed out ------------------------------------------------------------
void TestPassFreshPeerIsNotRelayed() {
    ContextObject ctx{};
    MakePassContext(ctx);
    // A fresh Inactive peer has never been attempted. status == Inactive alone must not authorise
    // a relay; handshake_expired is the positive signal.
    ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnInactive, /*expired=*/false);

    const RelaySnapshot fresh = BuildRelaySnapshot(ctx, 1000, true);
    CHECK(fresh.configure);
    CHECK(!HasGrant(fresh, kSrc, kSelf, kRelay));
    CHECK(!HasRule(fresh, kSrc, kRelay));

    // Once a started attempt has actually expired, the pair may use the relay.
    ctx.peers[kSrc].handshake_expired = true;
    const RelaySnapshot expired = BuildRelaySnapshot(ctx, 2000, true);
    CHECK(HasGrant(expired, kSrc, kSelf, kRelay));
}

// ---- pass: grant refresh, retirement, rule erase, epoch bump -----------------------------
// R3 C5: an expired rule/grant must be reported (the diag row is built from these lists), not
// silently dropped, or a route change would look like a session error in a tester's log.
void TestPassExpiredRuleAndGrantAreReported() {
    ContextObject ctx{};
    MakePassContext(ctx);
    const u32 key = (static_cast<u32>(kSrc) << 16) | kSelf;
    ctx.relay_rules[kSrc] = RelayRule{kSrc, kRelay, 1500};
    ctx.relay_grants[key] = RelayGrant{kSrc, kSelf, kRelay, 1500};

    const RelaySnapshot after = BuildRelaySnapshot(ctx, 2000, true);
    CHECK(after.expired_rules.size() == 1);
    CHECK(after.expired_rules.size() == 1 && after.expired_rules[0].dst_member == kSrc &&
          after.expired_rules[0].relay_member == kRelay);
    // The grant may also be re-created by this same pass (the pair is still blocked); what
    // matters is that the expired one was reported.
    bool saw_grant = false;
    for (const auto& grant : after.expired_grants) {
        if (grant.src_member == kSrc && grant.dst_member == kSelf && grant.relay_member == kRelay) {
            saw_grant = true;
        }
    }
    CHECK(saw_grant);

    // Nothing expired on the next pass: the row is not repeated.
    const RelaySnapshot quiet = BuildRelaySnapshot(ctx, 2500, true);
    CHECK(quiet.expired_rules.empty());
}

void TestPassGrantRetirementAndRuleErase() {
    ContextObject ctx{};
    MakePassContext(ctx);

    // The blocked pair gets a grant (and an assignment) on every pass while the source is not
    // reachable.
    const RelaySnapshot first = BuildRelaySnapshot(ctx, 1000, true);
    CHECK(first.configure);
    CHECK(first.bump_epoch); // first roster hash
    CHECK(HasGrant(first, kSrc, kSelf, kRelay));
    CHECK(first.selected.size() == 1);
    CHECK(first.selected[0].dst == kSrc && first.selected[0].relay == kRelay);
    // Link report + assignment.
    bool saw_assignment = false;
    for (const auto& send : first.sends) {
        if (send.bytes.size() == sizeof(RelayAssignPacket)) {
            RelayAssignPacket packet{};
            std::memcpy(&packet, send.bytes.data(), sizeof(packet));
            saw_assignment = packet.src_member == kSrc && packet.dst_member == kSelf &&
                             packet.relay_member == kRelay && packet.assigner == kSelf;
        }
    }
    CHECK(saw_assignment);

    const RelaySnapshot second = BuildRelaySnapshot(ctx, 2000, true);
    CHECK(HasGrant(second, kSrc, kSelf, kRelay));
    CHECK(!second.bump_epoch); // same roster
    CHECK(second.selected.empty()); // same relay, no new event

    // Both sides now see the link: the grant is shortened to a 1 s grace, then the next pass
    // prunes it because the source is active and selection skips it.
    ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnActive, true, true);
    ctx.link_reports[kSrc] = Report(kSelf, true); // source reports it sees self active
    ctx.relay_rules[kSrc] = RelayRule{kSrc, kRelay, 60000};
    const RelaySnapshot switching = BuildRelaySnapshot(ctx, 3000, true);
    const u32 key = (static_cast<u32>(kSrc) << 16) | kSelf;
    const auto grant_it = ctx.relay_grants.find(key);
    CHECK(grant_it != ctx.relay_grants.end());
    CHECK(grant_it->second.expires_ms <= 4000); // now + 1 s, not now + 30 s
    CHECK(!HasRule(switching, kSrc, kRelay)); // direct link erases the rule
    CHECK(ctx.relay_rules.empty());

    const RelaySnapshot retired = BuildRelaySnapshot(ctx, 5000, true);
    CHECK(!HasGrant(retired, kSrc, kSelf, kRelay));
    CHECK(ctx.relay_grants.find(key) == ctx.relay_grants.end());

    // A membership change bumps the epoch the pass installs with.
    ctx.room_cache[kRoom].members[kThird] = Member(kThird);
    const RelaySnapshot roster = BuildRelaySnapshot(ctx, 6000, true);
    CHECK(roster.bump_epoch);
}

// ---- pass: disabled relay clears the transport ------------------------------------------
void TestPassDisabledClears() {
    ContextObject ctx{};
    MakePassContext(ctx);
    const RelaySnapshot enabled = BuildRelaySnapshot(ctx, 1000, true);
    CHECK(!enabled.clear_transport);
    CHECK(!ctx.relay_grants.empty());

    const RelaySnapshot disabled = BuildRelaySnapshot(ctx, 2000, false);
    CHECK(disabled.clear_transport);
    CHECK(ctx.relay_grants.empty());
    CHECK(ctx.relay_rules.empty());
}

// ---- handler view: authorization mapping ------------------------------------------------
void TestAssignViewAuthorization() {
    // Host forwards the destination's assignment to the source.
    {
        ContextObject ctx{};
        RoomCache room{};
        ctx.my_member_id = kHost;
        room.signaling_main_member = kHost;
        ctx.peers[kDst] = Peer(kDst, kMatching2ConnActive, false, true);
        ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnActive, false, true);
        ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
        RelayAssignPacket packet{};
        packet.assigner = kDst;
        packet.src_member = kSrc;
        packet.dst_member = kDst;
        packet.relay_member = kRelay;
        const auto view = BuildRelayAssignView(ctx, room, packet, kDst, 1000, true);
        CHECK(view.from_active && view.src_active && view.host_has_src_link);
        CHECK(P2PRelayPolicy::DecideAssign(view) ==
               P2PRelayPolicy::AssignAction::kForwardToSource);
    }

    // Host is the destination: the relay grants and forwards (host-in-pair authority).
    {
        ContextObject ctx{};
        RoomCache room{};
        ctx.my_member_id = kRelay;
        room.signaling_main_member = kDst;
        ctx.peers[kDst] = Peer(kDst, kMatching2ConnActive, false, true);
        ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnActive, false, true);
        RelayAssignPacket packet{};
        packet.assigner = kDst;
        packet.src_member = kSrc;
        packet.dst_member = kDst;
        packet.relay_member = kRelay;
        const auto view = BuildRelayAssignView(ctx, room, packet, kDst, 1000, true);
        CHECK(P2PRelayPolicy::DecideAssign(view) ==
               P2PRelayPolicy::AssignAction::kGrantAndForward);
    }

    // A direct link to the destination means no rule, even with a valid host-in-pair packet.
    {
        ContextObject ctx{};
        RoomCache room{};
        ctx.my_member_id = kSrc;
        room.signaling_main_member = kDst;
        ctx.peers[kDst] = Peer(kDst, kMatching2ConnActive, true, true);
        ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
        RelayAssignPacket packet{};
        packet.assigner = kDst;
        packet.src_member = kSrc;
        packet.dst_member = kDst;
        packet.relay_member = kRelay;
        const auto view = BuildRelayAssignView(ctx, room, packet, kRelay, 1000, true);
        CHECK(view.self_link_to_dst_active);
        CHECK(P2PRelayPolicy::DecideAssign(view) == P2PRelayPolicy::AssignAction::kDrop);
    }

    // A third member (the host is not in the pair) cannot install a rule.
    {
        ContextObject ctx{};
        RoomCache room{};
        ctx.my_member_id = kSrc;
        room.signaling_main_member = kHost;
        ctx.peers[kDst] = Peer(kDst, kMatching2ConnInactive, true);
        ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
        ctx.peers[kThird] = Peer(kThird, kMatching2ConnActive, false, true);
        RelayAssignPacket packet{};
        packet.assigner = kDst;
        packet.src_member = kSrc;
        packet.dst_member = kDst;
        packet.relay_member = kRelay;
        const auto view = BuildRelayAssignView(ctx, room, packet, kThird, 1000, true);
        CHECK(P2PRelayPolicy::DecideAssign(view) == P2PRelayPolicy::AssignAction::kDrop);
    }
}

// ---- handler view: fresh vs timed out ---------------------------------------------------
void TestAssignViewFreshVsTimedOut() {
    ContextObject ctx{};
    RoomCache room{};
    ctx.my_member_id = kSrc;
    room.signaling_main_member = kDst;
    ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
    // Fresh: Inactive by default, never attempted.
    ctx.peers[kDst] = Peer(kDst, kMatching2ConnInactive, /*expired=*/false);
    RelayAssignPacket packet{};
    packet.assigner = kDst;
    packet.src_member = kSrc;
    packet.dst_member = kDst;
    packet.relay_member = kRelay;

    const auto fresh = BuildRelayAssignView(ctx, room, packet, kRelay, 1000, true);
    CHECK(!fresh.past_grace);
    CHECK(P2PRelayPolicy::DecideAssign(fresh) == P2PRelayPolicy::AssignAction::kDrop);

    ctx.peers[kDst].handshake_expired = true;
    const auto timed_out = BuildRelayAssignView(ctx, room, packet, kRelay, 1000, true);
    CHECK(timed_out.past_grace);
    CHECK(P2PRelayPolicy::DecideAssign(timed_out) ==
           P2PRelayPolicy::AssignAction::kInstallRule);
}

// ---- new-attempt transition clears the expired bit --------------------------------------
void TestNewAttemptClearsExpired() {
    // The shared transition used by StartMatching2PeerHandshake and the inbound handler.
    PeerInfo peer = Peer(kSrc, kMatching2ConnPending, /*expired=*/true, /*started=*/true, 1000);
    BeginMatching2PeerAttempt(peer, 5000, /*new_attempt=*/true);
    CHECK(peer.handshake_started);
    CHECK(!peer.handshake_expired);
    CHECK(peer.handshake_started_ms == 5000);
    // A Check that keeps an in-progress handshake alive must not extend the budget.
    BeginMatching2PeerAttempt(peer, 7000, /*new_attempt=*/false);
    CHECK(peer.handshake_started_ms == 5000);

    // Handler view: an expired peer that receives a new inbound attempt is inside its new 3 s
    // grace, so no rule is installed yet; after the grace it is.
    ContextObject ctx{};
    RoomCache room{};
    ctx.my_member_id = kSrc;
    room.signaling_main_member = kDst;
    ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
    PeerInfo dst = Peer(kDst, kMatching2ConnPending, /*expired=*/true, /*started=*/true, 1000);
    BeginMatching2PeerAttempt(dst, 5000, /*new_attempt=*/true);
    ctx.peers[kDst] = dst;
    RelayAssignPacket packet{};
    packet.assigner = kDst;
    packet.src_member = kSrc;
    packet.dst_member = kDst;
    packet.relay_member = kRelay;

    const auto early = BuildRelayAssignView(ctx, room, packet, kRelay, 6000, true);
    CHECK(!early.past_grace);
    CHECK(P2PRelayPolicy::DecideAssign(early) == P2PRelayPolicy::AssignAction::kDrop);
    const auto later = BuildRelayAssignView(ctx, room, packet, kRelay, 9000, true);
    CHECK(later.past_grace);
    CHECK(P2PRelayPolicy::DecideAssign(later) ==
          P2PRelayPolicy::AssignAction::kInstallRule);

    // The pass follows the same transition: no grant during the new grace, then a grant.
    ContextObject pctx{};
    MakePassContext(pctx);
    pctx.peers[kSrc] = Peer(kSrc, kMatching2ConnPending, /*expired=*/true, /*started=*/true,
                            1000);
    BeginMatching2PeerAttempt(pctx.peers[kSrc], 5000, /*new_attempt=*/true);
    const RelaySnapshot early_pass = BuildRelaySnapshot(pctx, 6000, true);
    CHECK(!HasGrant(early_pass, kSrc, kSelf, kRelay));
    const RelaySnapshot later_pass = BuildRelaySnapshot(pctx, 9000, true);
    CHECK(HasGrant(later_pass, kSrc, kSelf, kRelay));
}

// ---- resolved endpoint provenance -------------------------------------------------------
void TestResolvedEndpointProvenance() {
    // A fresh server result (or a member-copy fallback) must be stamped with the room it was
    // resolved for, or the room-aware return rejects the answer that was just accepted.
    PeerInfo server_result{};
    server_result.endpoint_room_id = kRoom - 1;
    server_result.endpoint_learned = true;
    CHECK(AdoptResolvedPeerEndpoint(server_result, kRoom, AddrOf(kDst), PortOf(kDst)));
    CHECK(server_result.addr == AddrOf(kDst) && server_result.port == PortOf(kDst));
    CHECK(server_result.endpoint_room_id == kRoom);
    CHECK(P2PHandshakePolicy::UsableCachedEndpoint(
        server_result.addr, server_result.port, server_result.endpoint_room_id, kRoom));

    // A port-0 answer is not an endpoint and is never stamped.
    PeerInfo empty{};
    CHECK(!AdoptResolvedPeerEndpoint(empty, kRoom, AddrOf(kDst), 0));
    CHECK(empty.addr == 0 && empty.port == 0 && empty.endpoint_room_id == 0);
}

// ---- endpoint adoption: stale room, port 0, game-facing endpoint -------------------------
void TestEndpointAdoption() {
    // A learned endpoint from this room survives the server's older copy.
    PeerInfo peer = Peer(kSrc, kMatching2ConnInactive);
    peer.endpoint_learned = true;
    CHECK(!AdoptServerPeerEndpoint(peer, kRoom, AddrOf(kDst), PortOf(kDst)));
    CHECK(peer.addr == AddrOf(kSrc) && peer.port == PortOf(kSrc));

    // A cached endpoint from a previous room is never reused: the rejoin gets the live binding.
    PeerInfo stale = Peer(kSrc, kMatching2ConnInactive);
    stale.endpoint_learned = true;
    stale.endpoint_room_id = kRoom - 1;
    CHECK(AdoptServerPeerEndpoint(stale, kRoom, AddrOf(kDst), PortOf(kDst)));
    CHECK(!stale.endpoint_learned && stale.endpoint_room_id == kRoom);
    CHECK(stale.addr == AddrOf(kDst) && stale.port == PortOf(kDst));

    // A port-0 advertisement is not an endpoint: never cached, never handed out.
    PeerInfo fresh{};
    CHECK(!AdoptServerPeerEndpoint(fresh, kRoom, AddrOf(kSrc), 0));
    CHECK(fresh.addr == 0 && fresh.port == 0 && fresh.endpoint_room_id == 0);

    // The game only ever sees a complete endpoint, or "not connected".
    const std::int64_t now_ms = 1'000'000;
    MemberCache member{};
    PeerInfo empty{};
    u32 addr = 1;
    u16 port = 1;
    CHECK(!Matching2GamePeerEndpoint(empty, member, now_ms, &addr, &port));
    CHECK(addr == 0 && port == 0);

    // A complete but stale member copy is not handed out (review v3-2).
    member.addr = AddrOf(kDst);
    member.port = PortOf(kDst);
    member.endpoint_seen_ms = now_ms - P2PHandshakePolicy::kMemberEndpointFreshMs - 1;
    CHECK(!Matching2GamePeerEndpoint(empty, member, now_ms, &addr, &port));
    CHECK(addr == 0 && port == 0);

    member.endpoint_seen_ms = now_ms;
    CHECK(Matching2GamePeerEndpoint(empty, member, now_ms, &addr, &port));
    CHECK(addr == AddrOf(kDst) && port == PortOf(kDst));
    empty.addr = AddrOf(kSrc);
    empty.port = PortOf(kSrc);
    CHECK(Matching2GamePeerEndpoint(empty, member, now_ms, &addr, &port));
    CHECK(addr == AddrOf(kSrc) && port == PortOf(kSrc)); // the peer's learned endpoint wins

    // v4-2: a stable relay-only peer stays visible after 30 s. The member snapshot has aged out,
    // but a live relay link (or relayed traffic) confirms the endpoint, so GetConnectionStatus
    // must not zero it. Without evidence the stale copy is still held out.
    {
        MemberCache stale_member{};
        stale_member.addr = AddrOf(kDst);
        stale_member.port = PortOf(kDst);
        stale_member.endpoint_seen_ms = now_ms - 30'000;
        PeerInfo relay_only{};
        relay_only.addr = AddrOf(kDst);
        relay_only.port = PortOf(kDst);
        relay_only.endpoint_room_id = kRoom;
        CHECK(!Matching2PeerEndpointConfirmed(relay_only, stale_member, false, now_ms));
        CHECK(Matching2PeerEndpointConfirmed(relay_only, stale_member, true, now_ms));
        relay_only.endpoint_confirmed_ms = now_ms - 1'000;
        CHECK(Matching2PeerEndpointConfirmed(relay_only, stale_member, false, now_ms));
        relay_only.endpoint_confirmed_ms = 0;
        relay_only.endpoint_learned = true;
        CHECK(Matching2PeerEndpointConfirmed(relay_only, stale_member, false, now_ms));
    }
}

// ---- pass: a source published with port 0 still gets a relay grant ----------------------
void TestPassZeroEndpointSource() {
    ContextObject ctx{};
    MakePassContext(ctx);
    ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnInactive, /*expired=*/true);
    ctx.peers[kSrc].port = 0; // the matching server has no mapping for this member yet
    ctx.room_cache[kRoom].members[kSrc].port = 0;

    const RelaySnapshot snap = BuildRelaySnapshot(ctx, 1000, true);
    // The pair is a relay candidate: the relay has its own authenticated link to the source.
    CHECK(HasGrant(snap, kSrc, kSelf, kRelay));
    CHECK(snap.selected.size() == 1 && snap.selected[0].relay == kRelay);
    bool saw_assignment = false;
    for (const auto& send : snap.sends) {
        if (send.bytes.size() == sizeof(RelayAssignPacket)) {
            saw_assignment = true; // addressed to the relay/host, whose endpoints are known
        }
    }
    CHECK(saw_assignment);
    // The zero endpoint is reported (delivery cannot present addr:0 to the game) but it did not
    // stop selection.
    bool saw_zero_skip = false;
    for (const auto& skip : snap.skips) {
        saw_zero_skip = saw_zero_skip || (skip.dst == kSrc &&
                                          skip.reason == RelaySkipReason::kZeroEndpoint);
    }
    CHECK(saw_zero_skip);
    CHECK(snap.members.size() == 3);
    for (const auto& member : snap.members) {
        if (member.id == kSrc) {
            CHECK(member.port_nbo == 0); // the transport sees exactly what the room published
        }
    }

    // Skip diagnostics are throttled: the second pass inside 10 s reports nothing.
    const RelaySnapshot again = BuildRelaySnapshot(ctx, 2000, true);
    CHECK(again.skips.empty());
    // Grace is reported while the handshake has not had its 3 s.
    ContextObject grace_ctx{};
    MakePassContext(grace_ctx);
    grace_ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnPending, false, true, 500);
    const RelaySnapshot grace = BuildRelaySnapshot(grace_ctx, 1000, true);
    bool saw_grace = false;
    for (const auto& skip : grace.skips) {
        saw_grace = saw_grace || (skip.dst == kSrc && skip.reason == RelaySkipReason::kGrace);
    }
    CHECK(saw_grace);
    CHECK(!HasGrant(grace, kSrc, kSelf, kRelay));
}

// ---- pass: four members, two blocked pairs, both carried --------------------------------
void TestPassFourMemberRoom() {
    ContextObject ctx{};
    ctx.ctx_id = 1;
    ctx.my_member_id = kSelf;
    ctx.room_id = kRoom;
    RoomCache& room = ctx.room_cache[kRoom];
    room = RoomCache{};
    room.room_id = kRoom;
    room.signaling_main_member = kHost;
    for (const auto id : {kHost, kRelay, kSrc, kSelf, kDst}) {
        room.members[id] = Member(id);
    }
    ctx.relay_room_id = kRoom;
    // Both blocked members have their own link to the host; the host reports both.
    ctx.peers[kHost] = Peer(kHost, kMatching2ConnActive, false, true);
    ctx.peers[kRelay] = Peer(kRelay, kMatching2ConnActive, false, true);
    ctx.peers[kSrc] = Peer(kSrc, kMatching2ConnInactive, true);
    ctx.peers[kDst] = Peer(kDst, kMatching2ConnInactive, true);
    PeerLinkReport host_report{};
    host_report.room_id = kRoom;
    host_report.received_ms = 1000;
    host_report.active[kSrc] = true;
    host_report.active[kDst] = true;
    host_report.rtt_ms[kSrc] = 20;
    host_report.rtt_ms[kDst] = 20;
    ctx.link_reports[kHost] = host_report;
    PeerLinkReport relay_report{};
    relay_report.room_id = kRoom;
    relay_report.received_ms = 1000;
    relay_report.active[kSrc] = true;
    relay_report.active[kDst] = true;
    relay_report.rtt_ms[kSrc] = 400; // worse than the host for both
    relay_report.rtt_ms[kDst] = 400;
    ctx.link_reports[kRelay] = relay_report;

    const RelaySnapshot snap = BuildRelaySnapshot(ctx, 4000, true);
    CHECK(snap.configure);
    CHECK(HasGrant(snap, kSrc, kSelf, kHost));
    CHECK(HasGrant(snap, kDst, kSelf, kHost));
    CHECK(snap.selected.size() == 2);

    // The destination pushes the same snapshot into the transport core; the grants authorise
    // both relays and the members list carries the room's endpoints.
    P2PRelayTransport::Core core;
    Check(core.Configure(kSelf, kRoom, core.Epoch(), snap.members.data(),
                         static_cast<std::uint32_t>(snap.members.size()), snap.rules.data(),
                         static_cast<std::uint32_t>(snap.rules.size()), snap.grants.data(),
                         static_cast<std::uint32_t>(snap.grants.size())),
          "four-member snapshot installs");

    // The source side of one blocked pair: the destination (self) is still published with port 0,
    // yet the outbound rule through the host matches and the frame goes to the relay.
    const P2PRelayPolicy::MemberEntry source_view[] = {
        {kSrc, AddrOf(kSrc), PortOf(kSrc), false},
        {kHost, AddrOf(kHost), PortOf(kHost), true},
        {kRelay, AddrOf(kRelay), PortOf(kRelay), true},
        {kSelf, AddrOf(kSelf), 0, false}, // destination advertised before its first STUN ping
    };
    const P2PRelayPolicy::RuleEntry rules[] = {{kSelf, kHost}};
    P2PRelayTransport::Core source_core;
    Check(source_core.Configure(kSrc, kRoom, source_core.Epoch(), source_view, 4, rules, 1,
                                nullptr, 0),
          "four-member source snapshot installs");
    P2PRelayTransport::SendPlan plan{};
    Check(source_core.PrepareSend(AddrOf(kSelf), 0, 5000, &plan) && plan.ok &&
              plan.dst_member == kSelf && plan.relay_member == kHost,
          "a port-0 destination in a four-member room is carried by the relay");
}

} // namespace

int main() {
    TestPassFreshPeerIsNotRelayed();
    TestPassExpiredRuleAndGrantAreReported();
    TestPassGrantRetirementAndRuleErase();
    TestPassDisabledClears();
    TestAssignViewAuthorization();
    TestAssignViewFreshVsTimedOut();
    TestNewAttemptClearsExpired();
    TestResolvedEndpointProvenance();
    TestEndpointAdoption();
    TestPassZeroEndpointSource();
    TestPassFourMemberRoom();
    if (failures == 0) {
        std::printf("PASS: matching2 relay view derives grants, rules and epoch boundaries\n");
    }
    return failures == 0 ? 0 : 1;
}
