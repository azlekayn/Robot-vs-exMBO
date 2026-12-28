// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/network/net.h"
#include "core/libraries/network/p2p_rewrite_policy.h"
#include "core/libraries/network/p2p_split_log.h"
#include "core/libraries/network/sockets.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_matching2/np_matching2_internal.h"
#include "core/libraries/np/np_matching2/np_matching2_mm.h"
#include "core/libraries/np/np_matching2/np_matching2_restart_queue.h"
#include "core/libraries/np/np_matching2/np_matching2_signaling.h"
#include "core/libraries/np/np_signaling/np_signaling_state.h"
#include "core/libraries/np/np_signaling/np_signaling_stubs.h"
#include "imgui/shadnet_notifications_layer.h"
#include "sanctuary_net_diag.h"

namespace Libraries::Np::NpMatching2 {

namespace {

// The handshake retry cadence, timeout and resolve/log throttles live in P2PHandshakePolicy so
// they can be unit-tested; kMatching2StunPingInterval stays here. The handshake worker is also the
// control-datagram/scan loop, so its resolver wait is short (review v4-4).
constexpr auto kMatching2StunPingInterval = std::chrono::seconds(5);
constexpr u32 kEndpointResolveTimeoutMs = 1'000;

// Milliseconds from a monotonic epoch, 0 meaning "unset". P2PHandshakePolicy works in this unit
// so the pacing rule can be unit-tested without a clock.
std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::atomic<bool> g_matching2_stop{false};
std::mutex g_matching2_thread_mutex;
std::thread g_matching2_thread;

// Restarts requested by the ShadNet notification thread. The handshake worker drains this queue
// and runs the blocking resolve itself, so notification delivery is never stalled by a slow
// matching server. Producers are deduped (a repeated 0x1107 for the same member moves the entry
// to the back) and the queue is hard-capped: the oldest request is dropped first (review v4-4).
// The queue itself lives in np_matching2_restart_queue.h so its bound and drain order are
// unit-tested; K17 was a start that ran inline here instead of through it.
Detail::PeerHandshakeRestartQueue g_pending_restarts;

std::vector<Detail::PeerHandshakeRestart> TakePendingRestarts() {
    return g_pending_restarts.Take();
}

enum class Matching2HandshakeKind : u8 {
    Offer = 1,
    Accept = 2,
    Check = 3,
    CheckAck = 4,
};

#pragma pack(push, 1)
struct Matching2HandshakePacket {
    u8 magic[4] = {'S', 'H', 'A', 'D'};
    u8 type = 0x21;
    u8 kind = 0;
    u64 room_id = 0;
    u16 from_member_id = 0;
    u16 to_member_id = 0;
    u8 online_id_from[16]{};
    u32 mapped_addr = 0;
    u16 mapped_port = 0;
    u16 reserved = 0;
    u64 nonce = 0;
};
#pragma pack(pop)
static_assert(sizeof(Matching2HandshakePacket) == 0x32);

#pragma pack(push, 1)
struct Matching2StunPing {
    u8 cmd = 0x01;
    u8 online_id[ORBIS_NP_ONLINEID_MAX_LENGTH]{};
    u32 local_ip = 0;
};
#pragma pack(pop)
static_assert(sizeof(Matching2StunPing) == 21);

bool HasMatching2Magic(const Matching2HandshakePacket& pkt) {
    return pkt.magic[0] == 'S' && pkt.magic[1] == 'H' && pkt.magic[2] == 'A' &&
           pkt.magic[3] == 'D' && pkt.type == 0x21;
}

std::string OnlineIdToString(const Libraries::Np::OrbisNpOnlineId& online_id) {
    char buf[ORBIS_NP_ONLINEID_MAX_LENGTH + 1]{};
    std::memcpy(buf, online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    return std::string(buf);
}

#ifdef EXMBO_TEST_NET
// Test builds only: EXMBO_P2P_RELAY_DROP_PAIRS="a-b,c-d" pretends those member pairs are
// unreachable so the relay can be exercised on one PC (tools/multi-instance.sh). A release build
// compiles this out; the environment variable then has no effect.
const P2PRelayPolicy::BlockedPair* BlockedPairs(size_t* out_count) {
    static constexpr size_t kMaxBlockedPairs = 8;
    static P2PRelayPolicy::BlockedPair pairs[kMaxBlockedPairs] = {};
    static const size_t count = [] {
        size_t n = 0;
        if (const char* spec = std::getenv("EXMBO_P2P_RELAY_DROP_PAIRS"); spec != nullptr) {
            n = P2PRelayPolicy::ParseBlockedPairs(spec, pairs, kMaxBlockedPairs);
        }
        return n;
    }();
    *out_count = count;
    return pairs;
}
#endif

bool ShouldConnectToPeer(const RoomCache& room, OrbisNpMatching2RoomMemberId self,
                         OrbisNpMatching2RoomMemberId peer) {
    if (peer == 0 || peer == self) {
        return false;
    }
    if (room.signaling_type == ORBIS_NP_MATCHING2_SIGNALING_TYPE_NONE) {
        return false;
    }
    if (room.signaling_type == ORBIS_NP_MATCHING2_SIGNALING_TYPE_STAR &&
        room.signaling_main_member != 0) {
        return self == room.signaling_main_member || peer == room.signaling_main_member;
    }
    return true;
}

bool ResolvePeerEndpoint(const MemberCache& member, PeerInfo& peer, bool refresh_cached,
                         u64 room_id, bool* out_from_server = nullptr,
                         bool* out_not_addressable = nullptr) {
    if (out_from_server) *out_from_server = false;
    if (out_not_addressable) *out_not_addressable = false;
    // A cached endpoint is only usable when it belongs to this room: a value learned in a previous
    // room names a NAT mapping for a peer session that is over. `AdoptServerPeerEndpoint` already
    // refuses such a value; this makes the dial/fallback path honour the same rule.
    const bool have_cached = P2PHandshakePolicy::UsableCachedEndpoint(
        peer.addr, peer.port, peer.endpoint_room_id, room_id);
    const std::int64_t now_ms = NowMs();
    // The client member cache is only a server snapshot. A stale complete copy must not be
    // dialled or used as a fallback (review v3-2).
    const bool member_complete =
        P2PHandshakePolicy::UsableEndpoint(member.addr, member.port) &&
        (P2PHandshakePolicy::MemberEndpointFresh(member.endpoint_seen_ms, now_ms) ||
         P2PHandshakePolicy::MemberEndpointFresh(peer.endpoint_confirmed_ms, now_ms));
    if (have_cached && !refresh_cached) {
        return true; // learned from this member's own handshake, or from an earlier advertisement
    }
    // A non-fresh attempt may use a fresh complete member-cache copy directly. A fresh attempt
    // must ask the server first (review v2-4).
    if (P2PHandshakePolicy::MemberEndpointShortcut(refresh_cached, have_cached,
                                                    member_complete)) {
        AdoptResolvedPeerEndpoint(peer, room_id, member.addr, member.port);
        if (peer.online_id.data[0] == 0) {
            peer.online_id = member.np_id.handle;
        }
        return true;
    }
    if (peer.online_id.data[0] == 0) {
        peer.online_id = member.np_id.handle;
    }

    // A port of 0 is "the matching server has not learned this member's UDP mapping yet", not an
    // address. A cached endpoint is not trusted forever either: a fresh attempt (join, rejoin, or
    // a pair that expired) re-asks the server, because the cached one may be from the previous
    // room/session or from a NAT mapping that has since changed. The request is throttled by
    // kResolveRetryMs: RequestSignalingInfos blocks for up to 5 s while the handshake retries
    // every 350 ms, so an unresolved member used to stall the whole worker.
    const u16 old_port = Libraries::Net::sceNetNtohs(peer.port);
    const bool old_known = have_cached;
    bool server_answered = false;
    bool server_not_addressable = false;
    if (P2PHandshakePolicy::ShouldRefreshEndpoint(refresh_cached, have_cached, now_ms,
                                                  peer.last_resolve_ms)) {
        peer.last_resolve_ms = now_ms;
        const std::string online_id(member.np_id.handle.data);
        u32 resolved_addr = 0;
        u16 resolved_port = 0;
        const auto status = online_id.empty()
                                ? SignalingInfoStatus::kFailed
                                : RequestSignalingInfosDetailed(online_id, &resolved_addr,
                                                                &resolved_port,
                                                                kEndpointResolveTimeoutMs);
        if (status == SignalingInfoStatus::kOk &&
            P2PHandshakePolicy::UsableEndpoint(resolved_addr, resolved_port)) {
            server_answered = true;
            if (out_from_server) *out_from_server = true;
            const bool changed = !old_known || resolved_addr != peer.addr ||
                                 resolved_port != peer.port;
            // Stamp the fresh answer with this room so the room-aware return below accepts it;
            // without this a port-0 first resolve would be rejected (review v2-4).
            AdoptResolvedPeerEndpoint(peer, room_id, resolved_addr, resolved_port);
            LOG_INFO(Lib_NpMatching2,
                     "Matching2 signaling: endpoint learned from the matching server member={} "
                     "changed={}",
                     peer.member_id, changed);
            if (sanctuary_net_diag_enabled() && (!old_known || changed)) {
                const std::string member_alias =
                    sanctuary_net_diag_alias("member", peer.member_id);
                const std::string fields = "\"member\":\"" + member_alias +
                                           "\",\"source\":\"server\",\"old_known\":" +
                                           (old_known ? "true" : "false") + ",\"old_port\":" +
                                           std::to_string(old_known ? old_port : 0) +
                                           ",\"port\":" +
                                           std::to_string(Libraries::Net::sceNetNtohs(peer.port));
                sanctuary_net_diag_peer_event("signaling",
                                              old_known ? "endpoint_updated"
                                                        : "endpoint_published",
                                              peer.addr, peer.port, fields.c_str());
            }
        } else if (status == SignalingInfoStatus::kNotAddressable) {
            // The server explicitly says the member has no live endpoint. Do not resurrect an
            // old member/cached copy after it (review v3-1).
            server_answered = true;
            server_not_addressable = true;
            if (out_not_addressable) *out_not_addressable = true;
        }
    }
    const bool post_refresh_cached = P2PHandshakePolicy::UsableCachedEndpoint(
        peer.addr, peer.port, peer.endpoint_room_id, room_id);
    const bool member_complete_now =
        P2PHandshakePolicy::UsableEndpoint(member.addr, member.port) &&
        (P2PHandshakePolicy::MemberEndpointFresh(member.endpoint_seen_ms, NowMs()) ||
         P2PHandshakePolicy::MemberEndpointFresh(peer.endpoint_confirmed_ms, NowMs()));
    // The member copy is only a fallback when the server did not answer and the post-refresh
    // cache is still empty. A successful server answer always wins.
    if (P2PHandshakePolicy::ShouldUseMemberFallback(server_answered, post_refresh_cached,
                                                     member_complete_now)) {
        AdoptResolvedPeerEndpoint(peer, room_id, member.addr, member.port);
        if (peer.online_id.data[0] == 0) {
            peer.online_id = member.np_id.handle;
        }
        return true;
    }
    if (server_not_addressable &&
        P2PHandshakePolicy::ShouldClearPeerEndpointOnNotAddressable(peer.endpoint_learned)) {
        // The server's "no live binding" is authoritative for its own copy, not for an endpoint
        // the peer is actively sending from (review v4-2).
        peer.addr = 0;
        peer.port = 0;
        peer.endpoint_room_id = 0;
    }
    return P2PHandshakePolicy::ShouldReturnResolvedEndpoint(
        server_answered, server_not_addressable, post_refresh_cached);
}

void MarkMatching2PeerActive(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                             OrbisNpMatching2RoomMemberId member_id, u32 addr, u16 port) {
    if (member_id == 0) {
        return;
    }

    u32 peer_addr = 0;
    u16 peer_port = 0;
    u32 ctx_id = 0;
    bool established = false;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        if (member_id == ctx.my_member_id) {
            return;
        }
        PeerInfo& peer = ctx.peers[member_id];
        peer.member_id = member_id;
        if (addr != 0) {
            peer.addr = addr;
        }
        if (port != 0) {
            peer.port = port;
        }
        if (peer.addr != 0 && peer.port != 0) {
            peer.endpoint_room_id = room_id;
        }
        const bool first_active = peer.status != kMatching2ConnActive;
        peer.status = kMatching2ConnActive;
        // A direct link is live evidence: refresh the peer and member endpoint stamps so a stable
        // pair is never aged out (review v4-2).
        const std::int64_t confirmed_ms = NowMs();
        peer.endpoint_confirmed_ms = confirmed_ms;
        if (const auto room_it = ctx.room_cache.find(room_id); room_it != ctx.room_cache.end()) {
            if (const auto member_it = room_it->second.members.find(member_id);
                member_it != room_it->second.members.end()) {
                member_it->second.endpoint_seen_ms = confirmed_ms;
            }
        }
        peer.handshake_started = true;
        peer.handshake_expired = false; // established: this attempt did not expire
        peer.handshake_started_ms = 0; // established: the expiry clock no longer applies
        peer.unresolved_suppressed = 0;
        peer.last_unresolved_log_ms = 0;
        if (first_active && !peer.sent_established) {
            peer.sent_established = true;
            established = true;
        }
        peer_addr = peer.addr;
        peer_port = peer.port;
        ctx_id = ctx.ctx_id;
    }

    Net::P2PAddKnownPeerEndpoint(peer_addr, peer_port);
    if (established) {
        // A fresh handshake starts a new P2P session for this peer. Clear both sides' ordered
        // input cursors for the peer; otherwise a restarted or rejoined client begins at
        // ordinal 0 while the peer keeps sending from the previous session's ordinal.
        Net::P2PResetPeerInput(peer_addr, peer_port);
        QueueMatching2SignalingEvent(ctx, room_id, member_id,
                                     ORBIS_NP_MATCHING2_SIGNALING_EVENT_ESTABLISHED, ORBIS_OK);
        if (sanctuary_net_diag_enabled()) {
            sanctuary_net_diag_peer_event("signaling", "p2p_established", peer_addr, peer_port,
                                          "\"state\":\"active\"");
        }
        LOG_INFO(Lib_NpMatching2,
                 "Matching2 signaling established: ctx={} room={} member={} addr={:#x}:{}",
                 ctx_id, room_id, member_id, peer_addr, Libraries::Net::sceNetNtohs(peer_port));
    }
}

bool SendMatching2Handshake(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                            OrbisNpMatching2RoomMemberId member_id, Matching2HandshakeKind kind,
                            u64 nonce) {
    MemberCache member{};
    PeerInfo peer{};
    OrbisNpMatching2RoomMemberId my_member_id = 0;
    OrbisNpOnlineId my_online_id{};
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end() || ctx.room_id != room_id) {
            return false;
        }
        auto member_it = room_it->second.members.find(member_id);
        if (member_it == room_it->second.members.end()) {
            return false;
        }
        member = member_it->second;
        peer = ctx.peers[member_id];
        peer.member_id = member_id;
        my_member_id = ctx.my_member_id;
        my_online_id = ctx.online_id;
        ctx_id = ctx.ctx_id;
    }

    /* RequestSignalingInfos may wait for the server: resolve without the context lock. Every
     * attempt counts for pacing, including one that cannot resolve an endpoint. */
    bool from_server = false;
    bool not_addressable = false;
    const bool resolved = ResolvePeerEndpoint(member, peer, /*refresh_cached=*/false, room_id,
                                              &from_server, &not_addressable);
    u32 dest_addr = 0;
    u16 dest_port = 0;
    bool standard_candidate = false;
    if (resolved) {
        dest_addr = peer.addr;
        dest_port = peer.port;
    } else if (!not_addressable &&
               P2PHandshakePolicy::UseStandardPortCandidate(member.addr, member.port)) {
        // The server named the member's IP but not its UDP port yet. The standard P2P port is the
        // one candidate that is always safe to try: it is what the game self-checks and what a
        // host maps, so an address-filtering NAT can still deliver our Offer. The peer's reply
        // then teaches us its real port. This is a send destination only; it is never stored as
        // the member's endpoint.
        dest_addr = member.addr;
        dest_port = Libraries::Net::sceNetHtons(P2PRewritePolicy::kStandardP2PPort);
        standard_candidate = true;
    }

    bool log_unresolved = false;
    u32 suppressed = 0;
    bool standard_tried_first = false;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        /* Re-check after the resolve: leave/teardown, or a room change and re-join, can replace
         * the peer while it waits. The room and member must still be the ones we resolved for. */
        if (ctx.room_id != room_id || ctx.my_member_id != my_member_id) {
            return false;
        }
        const auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end() ||
            room_it->second.members.find(member_id) == room_it->second.members.end()) {
            return false;
        }
        auto peer_it = ctx.peers.find(member_id);
        if (peer_it == ctx.peers.end()) {
            return false;
        }
        if (from_server) {
            auto member_it = room_it->second.members.find(member_id);
            if (member_it != room_it->second.members.end()) {
                member_it->second.addr = peer.addr;
                member_it->second.port = peer.port;
                member_it->second.endpoint_seen_ms = NowMs();
            }
        } else if (not_addressable) {
            // The server explicitly says its own binding is gone: clear the member snapshot so it
            // is not used as a fallback. An endpoint the member is actively sending from stays
            // (review v4-2).
            auto member_it = room_it->second.members.find(member_id);
            if (member_it != room_it->second.members.end()) {
                member_it->second.addr = 0;
                member_it->second.port = 0;
                member_it->second.endpoint_seen_ms = 0;
            }
            if (P2PHandshakePolicy::ShouldClearPeerEndpointOnNotAddressable(
                    peer_it->second.endpoint_learned)) {
                peer_it->second.addr = 0;
                peer_it->second.port = 0;
                peer_it->second.endpoint_room_id = 0;
            }
        }
        const std::int64_t now_ms = NowMs();
        peer_it->second.last_attempt_ms = now_ms;
        peer_it->second.last_resolve_ms = peer.last_resolve_ms;
        if (resolved) {
            // An inbound Offer that arrived while the server request was in flight taught us the
            // member's own source endpoint; that is strictly better than the server's advertised
            // one and must not be overwritten by the older copy.
            if (P2PHandshakePolicy::ShouldAdoptResolvedEndpoint(
                    peer_it->second.endpoint_learned, peer.addr, peer.port)) {
                peer_it->second.addr = peer.addr;
                peer_it->second.port = peer.port;
                peer_it->second.endpoint_room_id = room_id;
            }
            peer_it->second.online_id = peer.online_id;
        }
        if (kind == Matching2HandshakeKind::Check) {
            peer_it->second.last_check_send = std::chrono::steady_clock::now();
        }
        if (standard_candidate) {
            standard_tried_first = !peer_it->second.standard_port_tried;
            peer_it->second.standard_port_tried = true;
        }
        if (!resolved && !standard_candidate) {
            const bool ever_logged = peer_it->second.last_unresolved_log_ms != 0;
            if (P2PHandshakePolicy::ShouldLogUnresolved(now_ms,
                                                        peer_it->second.last_unresolved_log_ms,
                                                        ever_logged)) {
                log_unresolved = true;
                suppressed = peer_it->second.unresolved_suppressed;
                peer_it->second.unresolved_suppressed = 0;
                peer_it->second.last_unresolved_log_ms = now_ms;
            } else {
                ++peer_it->second.unresolved_suppressed;
            }
        }
        if (resolved) {
            dest_addr = peer_it->second.addr;
            dest_port = peer_it->second.port;
        }
        if (peer_it->second.addr != 0) {
            peer.addr = peer_it->second.addr;
        }
    }

    if (standard_candidate && standard_tried_first) {
        LOG_INFO(Lib_NpMatching2,
                 "Matching2 signaling: member={} has no UDP port yet; trying the standard P2P "
                 "port at the advertised address",
                 member_id);
    }
    if (log_unresolved) {
        LOG_WARNING(Lib_NpMatching2,
                    "Matching2 signaling: unresolved endpoint room={} member={} (the matching "
                    "server has no UDP mapping for this member yet; suppressed {})",
                    room_id, member_id, suppressed);
        if (sanctuary_net_diag_enabled()) {
            sanctuary_net_diag_peer_event("signaling", "unresolved_endpoint", peer.addr,
                                          peer.port,
                                          "\"state\":\"pending\",\"unresolved\":true");
        }
    }
    if (dest_addr == 0 || dest_port == 0) {
        return false;
    }
    Net::P2PAddKnownPeerEndpoint(dest_addr, dest_port);

    Matching2HandshakePacket pkt{};
    pkt.kind = static_cast<u8>(kind);
    pkt.room_id = room_id;
    pkt.from_member_id = my_member_id;
    pkt.to_member_id = member_id;
    std::memcpy(pkt.online_id_from, my_online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    // Advertise the mapping the matching server echoed back for us, and nothing before it has:
    // a guessed port is worse than no port, because the peer would punch at an address that is
    // not ours. Port 0 means "not known yet" and the receiver treats it as such.
    const bool endpoint_registered = NpSignaling::Stubs::EndpointRegistered();
    pkt.mapped_addr = endpoint_registered ? Net::GetP2PAdvertisedAddr() : 0;
    pkt.mapped_port = endpoint_registered ? NpSignaling::Stubs::AdvertisedPort() : 0;
    pkt.nonce = nonce;

#ifdef EXMBO_TEST_NET
    {
        size_t blocked_count = 0;
        const auto* blocked = BlockedPairs(&blocked_count);
        if (blocked_count != 0 &&
            P2PRelayPolicy::PairBlocked(blocked, blocked_count,
                                        static_cast<u16>(my_member_id),
                                        static_cast<u16>(member_id))) {
            // Test-only: pretend this pair cannot exchange handshake packets. The attempt has
            // already started and its pacing was updated above, so the peer stays Pending and
            // the real 3 s relay grace / 10 s expiry runs.
            LOG_DEBUG(Lib_NpMatching2, "Matching2 handshake: test-blocked pair {}->{}",
                      my_member_id, member_id);
            return false;
        }
    }
#endif
    const int rc = Net::P2PMatching2SendTo(&pkt, sizeof(pkt), dest_addr, dest_port);
    LOG_DEBUG(Lib_NpMatching2,
              "Matching2 handshake send kind={} ctx={} room={} {}->{} dst={:#x}:{} rc={}",
              static_cast<u8>(kind), ctx_id, room_id, my_member_id, member_id, dest_addr,
              Libraries::Net::sceNetNtohs(dest_port), rc);
    return rc >= 0;
}

ContextObject* FindContextForMatching2Packet(const Matching2HandshakePacket& pkt) {
    for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
        ContextObject* ctx =
            ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
        if (!ctx) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        if (ctx->room_id != pkt.room_id || ctx->my_member_id != pkt.to_member_id) {
            continue;
        }
        if (ctx->room_cache.find(static_cast<OrbisNpMatching2RoomId>(pkt.room_id)) !=
            ctx->room_cache.end()) {
            return ctx;
        }
    }
    return nullptr;
}

void HandleMatching2HandshakePacket(u32 from_addr, u16 from_port,
                                    const Matching2HandshakePacket& pkt) {
    if (!HasMatching2Magic(pkt)) {
        return;
    }

    ContextObject* ctx = FindContextForMatching2Packet(pkt);
    if (!ctx) {
        LOG_DEBUG(Lib_NpMatching2, "Matching2 handshake: no ctx for room={} to_member={}",
                  pkt.room_id, pkt.to_member_id);
        return;
    }

    const auto room_id = static_cast<OrbisNpMatching2RoomId>(pkt.room_id);
    const auto member_id = static_cast<OrbisNpMatching2RoomMemberId>(pkt.from_member_id);
    const auto kind = static_cast<Matching2HandshakeKind>(pkt.kind);
    if (kind < Matching2HandshakeKind::Offer || kind > Matching2HandshakeKind::CheckAck) {
        return;
    }

    u32 peer_addr = 0;
    u16 peer_port = 0;
    u64 peer_nonce = 0;
    bool learn_endpoint = false;
    u32 learn_from_addr = 0;
    u16 learn_from_port = 0;
    bool check_ack_ok = false;
    bool have_rtt = false;
    u32 rtt_addr = 0;
    u16 rtt_port = 0;
    s32 rtt_us = 0;
    const u32 observed_addr = from_addr;
    const u16 observed_port = from_port != 0 ? from_port : pkt.mapped_port;

    {
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        auto room_it = ctx->room_cache.find(room_id);
        if (room_it == ctx->room_cache.end() ||
            !ShouldConnectToPeer(room_it->second, ctx->my_member_id, member_id)) {
            return;
        }
        const auto member_it = room_it->second.members.find(member_id);
        if (member_it == room_it->second.members.end()) {
            LOG_DEBUG(Lib_NpMatching2, "Matching2 handshake: member {} not in room {}", member_id,
                      room_id);
            return;
        }

        // The matching2 handshake is not authenticated. Only a packet whose UDP source IP equals
        // the IP the server advertised for this member may move the endpoint; symmetric CGNAT
        // changes the port toward us, not the public IP.
        if (!P2PRewritePolicy::SourceIpMatches(member_it->second.addr, from_addr)) {
            LOG_DEBUG(Lib_NpMatching2,
                      "Matching2 handshake: source {:#x} differs from advertised member {:#x}",
                      from_addr, member_it->second.addr);
            return;
        }

        PeerInfo& peer = ctx->peers[member_id];
        peer.member_id = member_id;
        const bool was_connecting =
            peer.status == kMatching2ConnPending && peer.handshake_started;
        peer.status =
            peer.status == kMatching2ConnActive ? kMatching2ConnActive : kMatching2ConnPending;
        // Traffic from a member this side had given up on is a new attempt: a fresh budget and
        // no longer expired, so the relay waits this attempt's grace. A Check that keeps an
        // in-progress handshake alive does not extend the old budget.
        BeginMatching2PeerAttempt(peer, NowMs(), !was_connecting);
        SetNpOnlineId(peer.online_id,
                      std::string_view(reinterpret_cast<const char*>(pkt.online_id_from),
                                       ORBIS_NP_ONLINEID_MAX_LENGTH));

        // A symmetric NAT uses a different source port toward this client than toward the server.
        // Remember the observed endpoint so game data sent to the advertised one is redirected.
        // The same rule gates PeerInfo.addr/port and the rewrite map: only the first Offer/Accept
        // for this member in this room, only when the source IP equals the advertised member IP,
        // and only with a real observed port. Check/CheckAck never move either.
        const bool move =
            P2PRewritePolicy::MayMovePeerEndpoint(
                static_cast<unsigned>(kind), peer.endpoint_learned,
                P2PRewritePolicy::SourceIpMatches(member_it->second.addr, from_addr),
                from_port != 0);
        if (move) {
            peer.addr = observed_addr;
            peer.port = observed_port;
            peer.endpoint_learned = true;
            peer.endpoint_room_id = room_id;
            learn_endpoint = true;
            learn_from_addr = member_it->second.addr;
            learn_from_port = member_it->second.port;
            if (sanctuary_net_diag_enabled()) {
                const std::string member_alias = sanctuary_net_diag_alias("member", member_id);
                const std::string fields = "\"member\":\"" + member_alias +
                                           "\",\"source\":\"offer\",\"old_known\":" +
                                           (member_it->second.port != 0 ? "true" : "false") +
                                           ",\"old_port\":" +
                                           std::to_string(
                                               Net::sceNetNtohs(member_it->second.port)) +
                                           ",\"port\":" +
                                           std::to_string(Net::sceNetNtohs(observed_port));
                sanctuary_net_diag_peer_event(
                    "signaling",
                    member_it->second.port != 0 ? "endpoint_updated" : "endpoint_published",
                    observed_addr, observed_port, fields.c_str());
            }
        }
        if (kind == Matching2HandshakeKind::Accept) {
            peer.sent_check = true;
        }
        peer_addr = peer.addr;
        peer_port = peer.port;
        peer_nonce = peer.nonce;
        if (kind == Matching2HandshakeKind::CheckAck &&
            (pkt.nonce == 0 || pkt.nonce == peer.nonce)) {
            check_ack_ok = true;
            if (peer.last_check_send.time_since_epoch().count() != 0) {
                const auto rtt = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - peer.last_check_send);
                peer.ping_us =
                    static_cast<u32>(std::min<u64>(static_cast<u64>(std::max<s64>(0, rtt.count())),
                                                   std::numeric_limits<u32>::max()));
                peer.last_check_send = {};
                rtt_us = static_cast<s32>(std::min<u32>(
                    peer.ping_us, static_cast<u32>(std::numeric_limits<s32>::max())));
                rtt_addr = peer.addr;
                rtt_port = peer.port;
                have_rtt = true;
            }
        }
    }

    if (learn_endpoint) {
        Net::P2PLearnPeerEndpoint(learn_from_addr, learn_from_port, observed_addr, observed_port);
        Net::P2PAddKnownPeerEndpoint(observed_addr, observed_port);
    }

    switch (kind) {
    case Matching2HandshakeKind::Offer:
        SendMatching2Handshake(*ctx, room_id, member_id, Matching2HandshakeKind::Accept, 0);
        break;
    case Matching2HandshakeKind::Accept:
        SendMatching2Handshake(*ctx, room_id, member_id, Matching2HandshakeKind::Check, peer_nonce);
        break;
    case Matching2HandshakeKind::Check:
        SendMatching2Handshake(*ctx, room_id, member_id, Matching2HandshakeKind::CheckAck,
                               pkt.nonce);
        MarkMatching2PeerActive(*ctx, room_id, member_id, peer_addr, peer_port);
        break;
    case Matching2HandshakeKind::CheckAck:
        if (check_ack_ok) {
            if (have_rtt) {
                Net::P2PSetPeerRtt(rtt_addr, rtt_port, rtt_us);
            }
            MarkMatching2PeerActive(*ctx, room_id, member_id, peer_addr, peer_port);
        }
        break;
    default:
        break;
    }
}

bool RelayDisabledByEnv() {
    static const bool disabled = [] {
        const char* value = std::getenv("EXMBO_P2P_RELAY");
        return value != nullptr && value[0] == '0' && value[1] == '\0';
    }();
    return disabled;
}

struct PendingRelaySend {
    u32 addr = 0;
    u16 port = 0;
    std::vector<u8> bytes;
};

// The member whose endpoint is exactly (addr, port), if any. Reports and assignments are only
// accepted from an endpoint the snapshot already knows: an IP match alone is not enough.
u16 MemberAtEndpointLocked(const ContextObject& ctx, const RoomCache& room, u32 addr, u16 port) {
    if (addr == 0 || port == 0) {
        return 0;
    }
    for (const auto& [id, peer] : ctx.peers) {
        if (peer.addr == addr && peer.port == port) {
            return static_cast<u16>(id);
        }
    }
    for (const auto& [id, member] : room.members) {
        if (member.addr == addr && member.port == port) {
            return static_cast<u16>(id);
        }
    }
    return 0;
}

void HandleMatching2LinkReport(u32 from_addr, u16 from_port, const u8* data, size_t size) {
    if (RelayDisabledByEnv() || size < sizeof(LinkReportHeader)) {
        return;
    }
    LinkReportHeader header{};
    std::memcpy(&header, data, sizeof(header));
    if (header.version != 1 || header.from_member_id == 0 ||
        header.count > P2PRelayPolicy::kMaxLinkEntries ||
        size < sizeof(header) + header.count * sizeof(LinkReportEntry)) {
        return;
    }
    for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
        ContextObject* ctx =
            ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
        if (!ctx) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        if (ctx->room_id == 0 || ctx->room_id != header.room_id) {
            continue;
        }
        const auto room_it = ctx->room_cache.find(ctx->room_id);
        if (room_it == ctx->room_cache.end()) {
            continue;
        }
        if (MemberAtEndpointLocked(*ctx, room_it->second, from_addr, from_port) !=
            header.from_member_id) {
            return; // the source endpoint is not that member's current endpoint
        }
        // Per-sender cap on reports: a member can otherwise churn the map/CPU with 1 kHz data.
        auto& rates = ctx->relay_link_rates;
        auto rate_it = rates.find(header.from_member_id);
        if (rate_it == rates.end()) {
            if (rates.size() >= P2PRelayPolicy::kMaxAssignRatePeers) {
                return;
            }
            rate_it = rates.emplace(header.from_member_id, P2PRelayPolicy::RateWindow{}).first;
        }
        if (!P2PRelayPolicy::AllowRate(rate_it->second, NowMs(),
                                       P2PRelayPolicy::kAssignRatePerSecond)) {
            return;
        }
        PeerLinkReport report{};
        report.room_id = header.room_id;
        report.generation = header.generation;
        report.received_ms = NowMs();
        const auto* entries = reinterpret_cast<const LinkReportEntry*>(data + sizeof(header));
        for (u16 i = 0; i < header.count; ++i) {
            if (entries[i].member_id == 0 || entries[i].member_id == header.from_member_id) {
                continue;
            }
            report.active[entries[i].member_id] = entries[i].active != 0;
            report.rtt_ms[entries[i].member_id] = entries[i].rtt_ms;
        }
        ctx->link_reports[header.from_member_id] = std::move(report);
        return;
    }
}

// A destination (B) sends an assignment to the relay (C) it selected; C records the grant and
// passes the same packet to the source (A), which records the outbound rule. Every hop is
// checked against the endpoint the snapshot knows, so a member cannot make this client relay a
// pair the destination did not ask for.
void HandleMatching2RelayAssign(u32 from_addr, u16 from_port, const u8* data, size_t size) {
    if (RelayDisabledByEnv() || size != sizeof(RelayAssignPacket)) {
        return;
    }
    RelayAssignPacket packet{};
    std::memcpy(&packet, data, sizeof(packet));
    if (packet.version != 1) {
        return;
    }
    const u16 ttl_seconds =
        packet.ttl_seconds == 0 ? 30 : (packet.ttl_seconds > 30 ? 30 : packet.ttl_seconds);
    const std::int64_t expires = NowMs() + static_cast<std::int64_t>(ttl_seconds) * 1000;

    for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
        ContextObject* ctx =
            ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
        if (!ctx) {
            continue;
        }
        bool forward_to_source = false;
        u32 forward_addr = 0;
        u16 forward_port = 0;
        std::vector<u8> bytes(data, data + size);
        {
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            if (ctx->room_id == 0 || ctx->room_id != packet.room_id || ctx->my_member_id == 0 ||
                RelayDisabledByEnv()) {
                continue;
            }
            const auto room_it = ctx->room_cache.find(ctx->room_id);
            if (room_it == ctx->room_cache.end()) {
                continue;
            }
            const u16 from_member =
                MemberAtEndpointLocked(*ctx, room_it->second, from_addr, from_port);
            if (from_member == 0) {
                return;
            }
            const auto src_it = ctx->peers.find(packet.src_member);

            bool rate_ok = false;
            auto& rates = ctx->relay_assign_rates;
            auto rate_it = rates.find(from_member);
            if (rate_it == rates.end()) {
                if (rates.size() < P2PRelayPolicy::kMaxAssignRatePeers) {
                    rate_it = rates.emplace(from_member, P2PRelayPolicy::RateWindow{}).first;
                }
            }
            if (rate_it != rates.end()) {
                rate_ok = P2PRelayPolicy::AllowRate(rate_it->second, NowMs(),
                                                    P2PRelayPolicy::kAssignRatePerSecond);
            }

            // The boolean mapping from the room/peer maps lives in BuildRelayAssignView next to
            // ScanMatching2Peers, so a wrong peer lookup is a test failure, not a compile-only
            // risk.
            const P2PRelayPolicy::AssignView view =
                BuildRelayAssignView(*ctx, room_it->second, packet, from_member, NowMs(),
                                     rate_ok);

            switch (P2PRelayPolicy::DecideAssign(view)) {
            case P2PRelayPolicy::AssignAction::kGrant: {
                // B -> C: the destination grants this relay for the pair.
                const u32 key = (static_cast<u32>(packet.src_member) << 16) | packet.dst_member;
                ctx->relay_grants[key] =
                    RelayGrant{packet.src_member, packet.dst_member, ctx->my_member_id, expires};
                break;
            }
            case P2PRelayPolicy::AssignAction::kForwardToSource: {
                // B -> host -> A: pass the destination's assignment on; no rule is written here.
                // A host that is also the relay records the forwarding grant as well.
                if (packet.relay_member == ctx->my_member_id) {
                    const u32 key =
                        (static_cast<u32>(packet.src_member) << 16) | packet.dst_member;
                    ctx->relay_grants[key] = RelayGrant{packet.src_member, packet.dst_member,
                                                        ctx->my_member_id, expires};
                }
                forward_to_source = true;
                forward_addr = src_it->second.addr;
                forward_port = src_it->second.port;
                break;
            }
            case P2PRelayPolicy::AssignAction::kGrantAndForward: {
                // Host-in-pair: the destination is the host, so the chosen relay records the
                // grant and passes the destination's own assignment on to the source.
                const u32 key = (static_cast<u32>(packet.src_member) << 16) | packet.dst_member;
                ctx->relay_grants[key] =
                    RelayGrant{packet.src_member, packet.dst_member, ctx->my_member_id, expires};
                forward_to_source = true;
                forward_addr = src_it->second.addr;
                forward_port = src_it->second.port;
                break;
            }
            case P2PRelayPolicy::AssignAction::kInstallRule: {
                ctx->relay_rules[packet.dst_member] =
                    RelayRule{packet.dst_member, packet.relay_member, expires};
                break;
            }
            default:
                return;
            }
        }
        if (forward_to_source) {
            Net::P2PMatching2SendTo(bytes.data(), static_cast<u32>(bytes.size()), forward_addr,
                                    forward_port);
        }
        return;
    }
}

// One pass per second: report this client's direct links, choose a relay for every member it
// cannot reach (destination side), refresh grants/assignments, and push the transport snapshot.
// Everything that reads the maps runs under ctx.mutex; sends, transport calls and diagnostics
// run after it is dropped.
void Matching2RelayPass(ContextObject& ctx, std::int64_t now_ms) {
    // Capture the epoch before deriving. If this pass changes the roster it installs with the
    // epoch it bumps to; otherwise a context destroy that raced us bumps it further and the
    // configure is refused (safe failure).
    const u64 epoch_before = Net::P2PRelayEpoch();
    // The derivation (and the grant/rule/roster transitions) lives in BuildRelaySnapshot next to
    // ScanMatching2Peers, where the mapping from the room/peer maps has a direct test.
    const RelaySnapshot snap = BuildRelaySnapshot(ctx, now_ms, !RelayDisabledByEnv());

    for (const auto& send : snap.sends) {
        Net::P2PMatching2SendTo(send.bytes.data(), static_cast<u32>(send.bytes.size()),
                                send.addr, send.port);
    }
    if (snap.bump_epoch) {
        Net::P2PRelayBumpEpoch();
    }
    bool configure_attempted = false;
    bool configure_accepted = false;
    u64 configure_epoch = 0;
    if (snap.clear_transport) {
        Net::P2PRelayClear();
    } else if (snap.configure) {
        // The snapshot must install with the epoch it was derived under. If this pass changes
        // the roster it bumps once, so the value is epoch_before + 1; any other bump that raced
        // us (a context destroy/clear) makes that value stale and the configure is refused
        // (safe failure, rebuilt next pass).
        configure_epoch = snap.bump_epoch ? epoch_before + 1 : epoch_before;
        configure_attempted = true;
        configure_accepted = Net::P2PRelayConfigure(
            snap.self_member, snap.room_id, configure_epoch, snap.members.data(),
            static_cast<u32>(snap.members.size()), snap.rules.data(),
            static_cast<u32>(snap.rules.size()), snap.grants.data(),
            static_cast<u32>(snap.grants.size()));
        // The server's member order, for the one battle-start roster row (diagnostics only).
        Net::P2PSetRoomSeatOrder(snap.seat_order.data(), static_cast<u32>(snap.seat_order.size()));
    }
    if (sanctuary_net_diag_enabled()) {
        // A rule or grant that ran out of TTL changes a pair's route without any packet being
        // lost: log it, so a route change at a split can be told from a session error.
        for (const auto& rule : snap.expired_rules) {
            const std::string member_alias = sanctuary_net_diag_alias("member", rule.dst_member);
            const std::string relay_alias = sanctuary_net_diag_alias("member", rule.relay_member);
            const std::string fields =
                P2PSplitLog::FormatRelayExpired("rule", member_alias, member_alias, relay_alias);
            sanctuary_net_diag_event("signaling", "relay_expired", fields.c_str());
        }
        for (const auto& grant : snap.expired_grants) {
            const std::string member_alias = sanctuary_net_diag_alias("member", grant.src_member);
            const std::string dst_alias = sanctuary_net_diag_alias("member", grant.dst_member);
            const std::string relay_alias = sanctuary_net_diag_alias("member", grant.relay_member);
            const std::string fields =
                P2PSplitLog::FormatRelayExpired("grant", member_alias, dst_alias, relay_alias);
            sanctuary_net_diag_event("signaling", "relay_expired", fields.c_str());
        }
    }
    if (sanctuary_net_diag_enabled()) {
        for (const auto& event : snap.selected) {
            const std::string room_alias = sanctuary_net_diag_alias("room", event.room_id);
            const std::string member_alias = sanctuary_net_diag_alias("member", event.dst);
            const std::string relay_alias = sanctuary_net_diag_alias("member", event.relay);
            const std::string fields = "\"room\":\"" + room_alias + "\",\"member\":\"" +
                                       member_alias + "\",\"relay\":\"" + relay_alias +
                                       "\",\"basis\":\"rtt\"";
            sanctuary_net_diag_event("signaling", "relay_selected", fields.c_str());
        }
        for (const auto& [room_id, member_id] : snap.released) {
            const std::string room_alias = sanctuary_net_diag_alias("room", room_id);
            const std::string member_alias = sanctuary_net_diag_alias("member", member_id);
            sanctuary_net_diag_event("signaling", "relay_released",
                                     ("\"room\":\"" + room_alias + "\",\"member\":\"" +
                                      member_alias + "\"")
                                         .c_str());
        }
        for (const auto& skip : snap.skips) {
            const std::string room_alias = sanctuary_net_diag_alias("room", skip.room_id);
            const std::string member_alias = sanctuary_net_diag_alias("member", skip.dst);
            const std::string fields =
                "\"room\":\"" + room_alias + "\",\"member\":\"" + member_alias +
                "\",\"reason\":\"" + RelaySkipReasonName(skip.reason) +
                "\",\"wait_ms\":" + std::to_string(skip.wait_ms) +
                ",\"candidates\":" + std::to_string(skip.candidates);
            sanctuary_net_diag_event("signaling", "relay_skip", fields.c_str());
        }
        if (configure_attempted) {
            const std::string room_alias = sanctuary_net_diag_alias("room", snap.room_id);
            const std::string fields =
                "\"room\":\"" + room_alias + "\",\"epoch\":" +
                std::to_string(configure_epoch) + ",\"accepted\":" +
                (configure_accepted ? "true" : "false") +
                ",\"reason\":\"" +
                (configure_accepted
                     ? std::string("ok")
                     : std::string(snap.members.size() > 32 || snap.rules.size() > 32 ||
                                           snap.grants.size() > 64
                                       ? "bounds"
                                       : "epoch")) +
                "\",\"members\":" + std::to_string(snap.members.size()) +
                ",\"rules\":" + std::to_string(snap.rules.size()) +
                ",\"grants\":" + std::to_string(snap.grants.size());
            sanctuary_net_diag_event("signaling", "relay_configure", fields.c_str());
        }
        u16 from_member = 0;
        u16 via_member = 0;
        if (Net::P2PRelayTakeDeliveryEvent(&from_member, &via_member)) {
            const std::string member_alias = sanctuary_net_diag_alias("member", from_member);
            const std::string relay_alias = sanctuary_net_diag_alias("member", via_member);
            sanctuary_net_diag_event(
                "signaling", "relay_delivery",
                ("\"member\":\"" + member_alias + "\",\"relay\":\"" + relay_alias + "\"").c_str());
        }
        u16 dst_member = 0;
        u16 relay_member = 0;
        if (Net::P2PRelayTakeSendEvent(&dst_member, &relay_member)) {
            const std::string member_alias = sanctuary_net_diag_alias("member", dst_member);
            const std::string relay_alias = sanctuary_net_diag_alias("member", relay_member);
            sanctuary_net_diag_event(
                "signaling", "relay_traffic",
                ("\"member\":\"" + member_alias + "\",\"relay\":\"" + relay_alias + "\"").c_str());
        }
    }
}

// Two failure modes that used to be silent, both reported from the worker under the context
// lock so a teardown cannot race them:
//
//  * our own UDP endpoint is not registered with the matching server. Peers get port 0, cannot
//    dial us, and the game eventually gives up on the pair; the player is told once (log + the
//    same notice the friend events use) that UDP is probably blocked.
//  * the game re-joins the room over and over (it does that when a pair cannot connect). A burst
//    of joins inside the window means the same stuck pair: say so once instead of letting it run.
//
// `now_ms` is NowMs().
void ReportHandshakeHealth(ContextObject& ctx, std::int64_t now_ms) {
    bool report_endpoint = false;
    bool report_loop = false;
    std::int64_t missing_ms = 0;
    int joins_in_window = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        const bool in_room = ctx.room_id != 0;
        if (!in_room || ctx.self_endpoint_published) {
            ctx.self_endpoint_missing_since_ms = 0;
        } else if (ctx.self_endpoint_missing_since_ms == 0) {
            ctx.self_endpoint_missing_since_ms = now_ms;
        }
        missing_ms = ctx.self_endpoint_missing_since_ms;
        joins_in_window = ctx.room_joins_in_window;
        const auto advice = P2PHandshakePolicy::AdviseSelfEndpoint(
            in_room, ctx.self_endpoint_published, ctx.self_endpoint_missing_since_ms, now_ms,
            ctx.self_endpoint_report_ms);
        report_endpoint = advice.report;
        if (report_endpoint) {
            ctx.self_endpoint_report_ms = now_ms;
        }
        if (P2PHandshakePolicy::ShouldReportRoomJoinLoop(ctx.room_joins_in_window, now_ms,
                                                         ctx.room_join_loop_report_ms)) {
            report_loop = true;
            ctx.room_join_loop_report_ms = now_ms;
        }
    }
    if (report_endpoint) {
        LOG_WARNING(Lib_NpMatching2,
                    "Matching2 signaling: the matching server has no UDP endpoint for this "
                    "client after {} s in a room, so other players cannot reach it. Allow UDP "
                    "3658 (and the P2P port) through the firewall and router, then rejoin.",
                    static_cast<long long>(missing_ms > 0 ? (now_ms - missing_ms) / 1000 : 0));
        ImGui::ShadNetNotify::Push(
            ImGui::ShadNetNotify::Kind::Info,
            "Peers cannot reach this machine: your UDP port looks blocked. Allow UDP 3658 in the "
            "firewall/router, then rejoin the room.");
    }
    if (report_loop) {
        LOG_WARNING(Lib_NpMatching2,
                    "Matching2 signaling: this client left and rejoined a room {} times in the "
                    "last two minutes; a pair is not completing its handshake. Not repeating "
                    "this report for two minutes.",
                    joins_in_window);
        ImGui::ShadNetNotify::Push(ImGui::ShadNetNotify::Kind::Info,
                                   "Rejoining the room repeatedly: another player could not be "
                                   "reached. If it persists, one player's UDP port is blocked.");
    }
}

void Matching2HandshakeThreadMain() {
    auto last_stun_ping = std::chrono::steady_clock::time_point{};
    auto last_relay_pass = std::chrono::steady_clock::time_point{};
    while (!g_matching2_stop.load(std::memory_order_acquire)) {
        // Run queued restarts here, not on the ShadNet notification thread; each may block on
        // RequestSignalingInfos for its whole budget. This is the only place a handshake is
        // started: the room-entry and member-join callbacks queue instead (K17).
        for (const auto& restart : TakePendingRestarts()) {
            // Stop may be set while the batch runs (Stop clears the queue, but a producer can
            // re-add before the join); do not start a resolve after the request to stop.
            if (g_matching2_stop.load(std::memory_order_acquire)) {
                break;
            }
            ContextObject* restart_ctx = ContextManager::Instance().Get(
                static_cast<OrbisNpMatching2ContextId>(restart.ctx_id));
            if (restart_ctx) {
                StartMatching2PeerHandshake(*restart_ctx, restart.room_id, restart.member_id);
            }
        }
        // The same channel carries fixed-size handshake packets, link reports and relay
        // assignments; dispatch on the type byte after the shared magic.
        u8 datagram[256]{};
        u32 from_addr = 0;
        u16 from_port = 0;
        const int rc = Net::P2PMatching2RecvFrom(datagram, sizeof(datagram), &from_addr, &from_port);
        if (rc > 0) {
            DispatchMatching2ControlDatagram(from_addr, from_port, datagram,
                                             static_cast<size_t>(rc));
        }
        // Log-only desync check: the same worker drains its own bounded queue (member-gated and
        // rate-capped on the network thread) and compares on this side.
        Net::P2PDrainStateHash();

        const auto now = std::chrono::steady_clock::now();
        const std::int64_t now_ms = NowMs();
        // A client whose own UDP binding the server has not learned cannot be dialled by any
        // peer, so it must not wait a full idle interval between registration attempts: one lost
        // ping would cost most of the 10 s pair budget.
        bool endpoint_unregistered = false;
        for (u32 id = 1; id <= ContextManager::kMaxContexts && !endpoint_unregistered; ++id) {
            ContextObject* probe =
                ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
            if (!probe) {
                continue;
            }
            std::lock_guard<std::recursive_mutex> lock(probe->mutex);
            endpoint_unregistered = probe->room_id != 0 && !probe->self_endpoint_published;
        }
        const auto ping_interval =
            endpoint_unregistered
                ? std::chrono::milliseconds(P2PHandshakePolicy::kSelfEndpointRetryPingMs)
                : std::chrono::duration_cast<std::chrono::milliseconds>(kMatching2StunPingInterval);
        const bool should_stun_ping =
            last_stun_ping.time_since_epoch().count() == 0 || now - last_stun_ping >= ping_interval;
        const bool should_relay_pass = last_relay_pass.time_since_epoch().count() == 0 ||
                                       now - last_relay_pass >= std::chrono::seconds(1);
        for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
            ContextObject* ctx =
                ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
            if (!ctx) {
                continue;
            }
            if (should_stun_ping) {
                SendMatching2StunPing(*ctx);
            }
            // Player-facing health: "my endpoint is not registered" and room re-join churn, both
            // once per window (they used to fail silently for 36 minutes).
            ReportHandshakeHealth(*ctx, now_ms);
            if (should_relay_pass) {
                Matching2RelayPass(*ctx, now_ms);
            }
            /* Copy the due peers under the context lock; replies, member events and leave/teardown
             * mutate the same map on other threads. Sends and events run after it is dropped.
             * The expiry budget is anchored on entering pending, not on the last send. */
            const Matching2PeerScan scan = ScanMatching2Peers(*ctx, NowMs());
            for (const auto& due : scan.due) {
                if (due.timed_out) {
                    if (sanctuary_net_diag_enabled()) {
                        sanctuary_net_diag_peer_event(
                            "signaling", "p2p_teardown", due.peer.addr, due.peer.port,
                            "\"state\":\"inactive\",\"reason\":\"timeout\",\"budget_ms\":10000");
                        // The learned endpoint is no longer trusted after the budget; the peer
                        // falls back to the server's current one. Alias only: the peer alias is a
                        // salted hash of the endpoint, and only the port class is logged.
                        const std::string member_alias =
                            sanctuary_net_diag_alias("member", due.member_id);
                        const std::string fields =
                            "\"member\":\"" + member_alias +
                            "\",\"source\":\"expire\",\"learned_cleared\":" +
                            (due.cleared_learned ? "true" : "false") + ",\"port\":" +
                            std::to_string(Libraries::Net::sceNetNtohs(due.cleared_port));
                        // Report the endpoint that expired, not the room fallback it was
                        // replaced with (the scan already applied the fallback).
                        sanctuary_net_diag_peer_event("signaling", "endpoint_expired",
                                                      due.cleared_addr, due.cleared_port,
                                                      fields.c_str());
                    }
                    LOG_INFO(Lib_NpMatching2,
                             "Matching2 signaling: peer timed out ctx={} room={} member={} "
                             "(no reply within 10 s)",
                             ctx->ctx_id, scan.room_id, due.member_id);
                    QueueMatching2SignalingEvent(*ctx, scan.room_id, due.member_id,
                                                 ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD,
                                                 ORBIS_NP_MATCHING2_SIGNALING_ERROR_TIMEOUT);
                    continue;
                }
                SendMatching2Handshake(*ctx, scan.room_id, due.member_id,
                                       due.peer.sent_check ? Matching2HandshakeKind::Check
                                                           : Matching2HandshakeKind::Offer,
                                       due.peer.sent_check ? due.peer.nonce : 0);
            }
            // Keep a stable, unlinked peer's server snapshot from ageing out: re-resolve before
            // the 20 s gate would hold it out (review v4-2). The resolver stamps the member copy
            // when the server answers, so this runs at most once per refresh window.
            for (const auto member_id : scan.refresh) {
                if (g_matching2_stop.load(std::memory_order_acquire)) {
                    break;
                }
                RefreshMatching2MemberEndpoint(*ctx, scan.room_id, member_id);
            }
        }
        if (should_stun_ping) {
            last_stun_ping = now;
        }
        if (should_relay_pass) {
            last_relay_pass = now;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace

bool DispatchMatching2ControlDatagram(u32 from_addr, u16 from_port, const u8* data,
                                      std::size_t size) {
    return P2PRelayPolicy::DispatchMatching2Control(
        data, size,
        [&] {
            if (size != sizeof(Matching2HandshakePacket)) {
                return; // ours, malformed: drop quietly (never reach the handler)
            }
            Matching2HandshakePacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            HandleMatching2HandshakePacket(from_addr, from_port, pkt);
        },
        [&] { HandleMatching2LinkReport(from_addr, from_port, data, size); },
        [&] { HandleMatching2RelayAssign(from_addr, from_port, data, size); });
}

bool SendMatching2StunPing(const ContextObject& ctx) {
    if (!NpSignaling::Stubs::Matching2Enabled()) {
        return false;
    }
    bool started = false;
    OrbisNpOnlineId online_id{};
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        started = ctx.started;
        online_id = ctx.online_id;
        ctx_id = ctx.ctx_id;
    }
    if (!started || online_id.data[0] == '\0') {
        return false;
    }
    if (!NpSignaling::Stubs::EnsureTransport()) {
        return false;
    }

    const u32 server_addr = NpSignaling::Stubs::MmServerAddr();
    const u16 server_udp = NpSignaling::Stubs::MmServerUdpPort();
    if (server_addr == 0 || server_udp == 0) {
        return false;
    }

    Matching2StunPing ping{};
    ping.cmd = 0x01;
    std::memcpy(ping.online_id, online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    ping.local_ip = NpSignaling::Stubs::AdvertisedAddr();

    // The binding token from the authenticated TCP session follows the legacy 21-byte head, so
    // only this session can create or move the server's binding for us.
    u8 buf[sizeof(Matching2StunPing) + sizeof(u64)];
    std::memcpy(buf, &ping, sizeof(ping));
    size_t len = sizeof(ping);
    const u64 token = NpSignaling::Stubs::SessionToken();
    if (token != 0) {
        for (int i = 0; i < 8; ++i)
            buf[len + i] = static_cast<u8>(token >> (8 * i));
        len += 8;
    }
    // Arm before the send (see SendStunPing): the three STUN send sites share one transaction.
    NpSignaling::ArmStunEchoTransaction(server_addr, server_udp);
    const int rc = NpSignaling::Stubs::SignalingSendTo(buf, static_cast<u32>(len), server_addr,
                                                       server_udp);
    LOG_DEBUG(Lib_NpMatching2,
              "Matching2 STUN ping: ctx={} online_id='{}' server={:#x}:{} local_ip={:#x} rc={}",
              ctx_id, OnlineIdToString(online_id), server_addr,
              Libraries::Net::sceNetNtohs(server_udp), ping.local_ip, rc);
    return rc >= 0;
}

bool LookupKnownPeerAddr(std::string_view online_id, u32* out_addr) {
    if (out_addr == nullptr || online_id.empty()) {
        return false;
    }
    for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
        ContextObject* ctx =
            ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
        if (!ctx) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        if (!ctx->started) {
            continue;
        }
        for (const auto& [room_id, room] : ctx->room_cache) {
            for (const auto& [member_id, member] : room.members) {
                if (member.addr == 0) {
                    continue;
                }
                std::string_view held(member.np_id.handle.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
                if (const auto nul = held.find('\0'); nul != std::string_view::npos) {
                    held = held.substr(0, nul);
                }
                if (held == online_id) {
                    *out_addr = member.addr;
                    return true;
                }
            }
        }
    }
    return false;
}

void QueueMatching2SignalingEvent(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                  OrbisNpMatching2RoomMemberId member_id,
                                  OrbisNpMatching2Event event, s32 error_code) {
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        ctx_id = ctx.ctx_id;
    }
    PendingEvent ev{};
    ev.type = PendingEvent::SIGNALING_CB;
    ev.ctx_id = ctx_id;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.member_id = member_id;
    ev.sig_event = event;
    ev.error_code = error_code;
    ScheduleEvent(std::move(ev));
}

void ConfirmMatching2EndpointTraffic(u32 src_addr_nbo, u16 src_port_nbo) {
    if (src_addr_nbo == 0 || src_port_nbo == 0) {
        return;
    }
    const std::int64_t now_ms = NowMs();
    for (u32 id = 1; id <= ContextManager::kMaxContexts; ++id) {
        ContextObject* ctx =
            ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(id));
        if (!ctx) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        if (ctx->room_id == 0) {
            continue;
        }
        if (const auto room_it = ctx->room_cache.find(ctx->room_id);
            room_it != ctx->room_cache.end()) {
            for (auto& [member_id, member] : room_it->second.members) {
                if (member.addr == src_addr_nbo && member.port == src_port_nbo) {
                    member.endpoint_seen_ms = now_ms;
                }
            }
        }
        for (auto& [member_id, peer] : ctx->peers) {
            if (peer.addr == src_addr_nbo && peer.port == src_port_nbo) {
                peer.endpoint_confirmed_ms = now_ms;
            }
        }
    }
}

void QueueMatching2PeerHandshakeRestart(u32 ctx_id, OrbisNpMatching2RoomId room_id,
                                        OrbisNpMatching2RoomMemberId member_id) {
    g_pending_restarts.Push(ctx_id, static_cast<u64>(room_id), static_cast<u16>(member_id));
}

// Shared by the real handshake start and by the periodic endpoint refresh: `restart_handshake`
// false re-resolves and updates the caches without touching the pending/expiry clock or sending an
// Offer, so a keepalive refresh cannot extend a dead pair's budget (review v4-2/v4-4).
static void StartMatching2PeerHandshakeImpl(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                            OrbisNpMatching2RoomMemberId member_id,
                                            bool restart_handshake) {
    MemberCache member{};
    PeerInfo peer{};
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end() ||
            !ShouldConnectToPeer(room_it->second, ctx.my_member_id, member_id)) {
            return;
        }
        auto member_it = room_it->second.members.find(member_id);
        if (member_it == room_it->second.members.end()) {
            return;
        }
        member = member_it->second;
        peer = ctx.peers[member_id];
        peer.member_id = member_id;
        if (peer.status == kMatching2ConnActive) {
            return;
        }
        ctx_id = ctx.ctx_id;
    }

    Net::EnsureP2PTransport();
    /* RequestSignalingInfos may wait: resolve outside the context lock. A fresh attempt
     * re-asks the server even when an endpoint is cached (the cached one may belong to a previous
     * room/session); the cached value is kept only if the request fails. */
    bool from_server = false;
    bool not_addressable = false;
    const bool resolved = ResolvePeerEndpoint(member, peer, /*refresh_cached=*/true, room_id,
                                              &from_server, &not_addressable);

    u32 peer_addr = 0;
    u16 peer_port = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        if (ctx.room_id != room_id) {
            return; /* the room changed while the endpoint resolved */
        }
        const auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end() ||
            room_it->second.members.find(member_id) == room_it->second.members.end()) {
            return;
        }
        auto peer_it = ctx.peers.find(member_id);
        if (peer_it == ctx.peers.end()) {
            return; /* the room was torn down while the endpoint resolved */
        }
        if (from_server) {
            auto member_it = room_it->second.members.find(member_id);
            if (member_it != room_it->second.members.end()) {
                member_it->second.addr = peer.addr;
                member_it->second.port = peer.port;
                member_it->second.endpoint_seen_ms = NowMs();
            }
        } else if (not_addressable) {
            // Same rule as the send path: the server's "no live binding" clears its member
            // snapshot, but never an endpoint this peer learned by talking to us (review v4-2).
            auto member_it = room_it->second.members.find(member_id);
            if (member_it != room_it->second.members.end()) {
                member_it->second.addr = 0;
                member_it->second.port = 0;
                member_it->second.endpoint_seen_ms = 0;
            }
            if (P2PHandshakePolicy::ShouldClearPeerEndpointOnNotAddressable(
                    peer_it->second.endpoint_learned)) {
                peer_it->second.addr = 0;
                peer_it->second.port = 0;
                peer_it->second.endpoint_room_id = 0;
            }
        }
        // An inbound Offer that arrived while the blocking server request was in flight learned
        // the peer's own source endpoint; the server's older copy must not replace it. The
        // resolver's bool and room-aware predicate are both required, so a failed/cross-room
        // resolve can never be promoted to this room (review v2-4).
        if (resolved && !peer_it->second.endpoint_learned &&
            P2PHandshakePolicy::UsableCachedEndpoint(peer.addr, peer.port,
                                                     peer.endpoint_room_id, room_id)) {
            peer_it->second.addr = peer.addr;
            peer_it->second.port = peer.port;
            peer_it->second.endpoint_room_id = room_id;
        }
        peer_it->second.online_id = peer.online_id;
        // Persist the request time: it paces the next resolve and the periodic refresh of an
        // unlinked member, so neither can retry every scan pass.
        peer_it->second.last_resolve_ms = peer.last_resolve_ms;
        if (restart_handshake) {
            peer_it->second.status = kMatching2ConnPending;
            // A fresh start gets a fresh budget and is no longer expired. Only this transition
            // sets the clock: a retry, a re-resolve or a repeated Offer from the peer must not
            // extend a pair that is already dead here.
            BeginMatching2PeerAttempt(peer_it->second, NowMs(), /*new_attempt=*/true);
            peer_it->second.sent_check = false;
            peer_it->second.standard_port_tried = false;
            peer_it->second.last_unresolved_log_ms = 0;
            if (peer_it->second.nonce == 0) {
                const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
                peer_it->second.nonce = static_cast<u64>(ticks) ^
                                        (static_cast<u64>(ctx_id) << 48) ^
                                        (static_cast<u64>(member_id) << 16);
            }
        }
        peer_addr = peer_it->second.addr;
        peer_port = peer_it->second.port;
    }
    if (!restart_handshake) {
        return; // a keepalive refresh keeps the handshake state and sends nothing
    }
    if (sanctuary_net_diag_enabled()) {
        sanctuary_net_diag_peer_event("signaling", "p2p_pending", peer_addr, peer_port,
                                      "\"state\":\"pending\"");
    }
    SendMatching2Handshake(ctx, room_id, member_id, Matching2HandshakeKind::Offer, 0);
}

void StartMatching2PeerHandshake(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                 OrbisNpMatching2RoomMemberId member_id) {
    StartMatching2PeerHandshakeImpl(ctx, room_id, member_id, /*restart_handshake=*/true);
}

void RefreshMatching2MemberEndpoint(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                    OrbisNpMatching2RoomMemberId member_id) {
    StartMatching2PeerHandshakeImpl(ctx, room_id, member_id, /*restart_handshake=*/false);
}

// Called from the room-entry request completion, i.e. on the ShadNet reader thread. It must only
// enqueue: starting a handshake here re-enters RequestSignalingInfos, whose reply this same thread
// is the only one able to read, so it would wait the whole 1 s budget on every join (K17).
void StartMatching2SignalingForRoomPeers(ContextObject& ctx, OrbisNpMatching2RoomId room_id) {
    std::vector<OrbisNpMatching2RoomMemberId> members;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        const auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end()) {
            return;
        }
        members.reserve(room_it->second.members.size());
        for (const auto& [member_id, member] : room_it->second.members) {
            members.push_back(member_id);
        }
    }
    for (const auto member_id : members) {
        QueueMatching2PeerHandshakeRestart(ctx.ctx_id, room_id, member_id);
    }
}

void QueueMatching2DeadForRoomPeers(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                    s32 error_code) {
    struct DeadPeer {
        OrbisNpMatching2RoomMemberId member_id;
        u32 addr;
        u16 port;
        bool have_peer = false;
    };
    std::vector<DeadPeer> dead;
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        const auto room_it = ctx.room_cache.find(room_id);
        if (room_it == ctx.room_cache.end()) {
            return;
        }
        ctx_id = ctx.ctx_id;
        for (const auto& [member_id, member] : room_it->second.members) {
            if (member_id == 0 || member_id == ctx.my_member_id) {
                continue;
            }
            u32 addr = 0;
            u16 port = 0;
            auto peer_it = ctx.peers.find(member_id);
            if (peer_it != ctx.peers.end()) {
                peer_it->second.status = kMatching2ConnInactive;
                peer_it->second.handshake_started = false;
                // A forced room-dead teardown is not a handshake expiry. Do not leave a stale
                // "expired" bit that a later room join could act on.
                peer_it->second.handshake_expired = false;
                peer_it->second.handshake_started_ms = 0;
                peer_it->second.sent_check = false;
                addr = peer_it->second.addr;
                port = peer_it->second.port;
            }
            dead.push_back({member_id, addr, port, peer_it != ctx.peers.end()});
        }
    }
    for (const auto& peer : dead) {
        if (peer.have_peer && sanctuary_net_diag_enabled()) {
            sanctuary_net_diag_peer_event("signaling", "p2p_teardown", peer.addr, peer.port,
                                          "\"state\":\"inactive\",\"reason\":\"room_dead\"");
        }
        QueueMatching2SignalingEvent(ctx, room_id, peer.member_id,
                                     ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD, error_code);
        LOG_INFO(Lib_NpMatching2, "Matching2 signaling dead: ctx={} room={} member={} reason={:#x}",
                 ctx_id, room_id, peer.member_id, static_cast<u32>(error_code));
    }
}

void StartMatching2HandshakeThread() {
    std::lock_guard lock(g_matching2_thread_mutex);
    // Stop() holds this mutex through join, so a joinable thread here is a live owner, never a
    // thread that a concurrent Stop is still winding down.
    if (g_matching2_thread.joinable()) {
        return;
    }
    g_matching2_stop.store(false, std::memory_order_release);
    g_matching2_thread = std::thread(Matching2HandshakeThreadMain);
}

void StopMatching2HandshakeThread() {
    std::lock_guard lock(g_matching2_thread_mutex);
    g_matching2_stop.store(true, std::memory_order_release);
    g_pending_restarts.Clear();
    if (!g_matching2_thread.joinable())
        return;
    if (g_matching2_thread.get_id() == std::this_thread::get_id()) {
        // Unsupported: the handshake worker never calls Stop. Do not detach and claim safety;
        // fail loudly in debug and leave the join to the owning lifecycle.
        LOG_ERROR(Lib_NpMatching2, "StopMatching2HandshakeThread called on its worker; refusing "
                                   "self-detach");
        assert(false);
        return;
    }
    // The worker never takes g_matching2_thread_mutex, so holding it across join serializes
    // Start against the complete Stop transition (no "joinable but stopped" gap).
    g_matching2_thread.join();
    // A producer can re-add between the pre-join clear and the worker's stop check; drop anything
    // left so it cannot run in the next session.
    g_pending_restarts.Clear();
}

u32 GetRoomPingUs(const ContextObject& ctx, OrbisNpMatching2RoomId roomId) {
    std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
    const auto room_it = ctx.room_cache.find(roomId);
    if (room_it == ctx.room_cache.end()) {
        return 0;
    }

    u64 total_ping = 0;
    u32 ping_count = 0;
    for (const auto& [member_id, member] : room_it->second.members) {
        if (member_id == ctx.my_member_id) {
            continue;
        }
        const auto peer_it = ctx.peers.find(member_id);
        if (peer_it == ctx.peers.end() || peer_it->second.ping_us == 0) {
            continue;
        }
        total_ping += peer_it->second.ping_us;
        ++ping_count;
    }

    return ping_count == 0 ? 0 : static_cast<u32>(total_ping / ping_count);
}

void* BuildSignalingGetPingInfoPayload(ContextObject& ctx, OrbisNpMatching2RoomId roomId) {
    CallbackPayload& p =
        ctx.request_payload_override ? *ctx.request_payload_override : ctx.request_payload;
    p.Reset();

    p.ping_info_response = std::make_unique<OrbisNpMatching2SignalingGetPingInfoResponse>();
    auto& out = *p.ping_info_response;
    out = {};
    u32 rtt = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        const auto room_it = ctx.room_cache.find(roomId);
        if (room_it != ctx.room_cache.end()) {
            out.serverId = room_it->second.server_id;
            out.worldId = room_it->second.world_id;
            out.roomId = room_it->second.room_id;
        } else {
            out.serverId = ctx.server_id;
            out.worldId = ctx.world_id;
            out.roomId = roomId;
        }
        rtt = GetRoomPingUs(ctx, roomId);
    }
    out.rtt = rtt;

    p.request_data = p.ping_info_response.get();
    return p.request_data;
}

s32 FillMatching2ConnectionInfo(const ContextObject& ctx, OrbisNpMatching2RoomId roomId,
                                OrbisNpMatching2RoomMemberId memberId, u32 infoType, void* connInfo,
                                bool a_variant) {
    if (!connInfo) {
        LOG_ERROR(Lib_NpMatching2, "connInfo null");
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    MemberCache member{};
    PeerInfo peer{};
    bool have_room = false;
    bool have_member = false;
    bool have_peer = false;
    u32 ctx_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
        ctx_id = ctx.ctx_id;
        const auto room_it = ctx.room_cache.find(roomId);
        if (room_it != ctx.room_cache.end()) {
            have_room = true;
            const auto member_it = room_it->second.members.find(memberId);
            if (member_it != room_it->second.members.end()) {
                member = member_it->second;
                have_member = true;
            }
        }
        const auto peer_it = ctx.peers.find(memberId);
        if (peer_it != ctx.peers.end()) {
            peer = peer_it->second;
            have_peer = true;
        }
    }
    if (!have_room) {
        LOG_INFO(Lib_NpMatching2, "room={} not cached for connection info", roomId);
        if (a_variant) {
            *static_cast<OrbisNpMatching2SignalingConnectionInfoA*>(connInfo) = {};
        } else {
            *static_cast<OrbisNpMatching2SignalingConnectionInfo*>(connInfo) = {};
        }
        return ORBIS_OK;
    }

    if (a_variant) {
        auto* out = static_cast<OrbisNpMatching2SignalingConnectionInfoA*>(connInfo);
        *out = {};
        switch (infoType) {
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_RTT:
            out->rtt = have_peer ? peer.ping_us : 0;
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_BANDWIDTH:
            out->bandwidth = 0;
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PEER_ADDR:
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_MAPPED_ADDR:
            if (have_peer) {
                out->address.addr = peer.addr;
                out->address.port = peer.port;
            } else if (have_member) {
                out->address.addr = member.addr;
                out->address.port = member.port;
            }
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PACKET_LOSS:
            out->packetLoss = 0;
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PEER_ADDRESS_A:
            if (have_member) {
                out->peerAddrA.accountId = member.account_id;
                out->peerAddrA.platform = member.platform;
            }
            break;
        default:
            LOG_WARNING(Lib_NpMatching2, "unsupported connection info A type={}", infoType);
            return ORBIS_NP_MATCHING2_SIGNALING_ERROR_INVALID_ARGUMENT;
        }
    } else {
        auto* out = static_cast<OrbisNpMatching2SignalingConnectionInfo*>(connInfo);
        *out = {};
        switch (infoType) {
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_RTT:
            out->rtt = have_peer ? peer.ping_us : 0;
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_BANDWIDTH:
            out->bandwidth = 0;
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PEER_NP_ID:
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PEER_NPID:
            if (have_member) {
                out->npId = member.np_id;
            }
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PEER_ADDR:
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_MAPPED_ADDR:
            if (have_peer) {
                out->address.addr = peer.addr;
                out->address.port = peer.port;
            } else if (have_member) {
                out->address.addr = member.addr;
                out->address.port = member.port;
            }
            break;
        case ORBIS_NP_MATCHING2_SIGNALING_CONN_INFO_PACKET_LOSS:
            out->packetLoss = 0;
            break;
        default:
            LOG_WARNING(Lib_NpMatching2, "unsupported connection info type={}", infoType);
            return ORBIS_NP_MATCHING2_SIGNALING_ERROR_INVALID_ARGUMENT;
        }
    }

    LOG_INFO(Lib_NpMatching2, "connection info{}: ctx={} room={} member={} type={} rtt={}",
             a_variant ? "A" : "", ctx_id, roomId, memberId, infoType,
             have_peer ? peer.ping_us : 0);
    return ORBIS_OK;
}

} // namespace Libraries::Np::NpMatching2
