// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/network/p2p_handshake_policy.h"
#include "core/libraries/network/p2p_relay_policy.h"
#include "core/libraries/np/np_matching2/np_matching2.h"
#include "core/libraries/np/np_types.h"

namespace shadnet {
class CreateJoinRoomResponse;
class GetWorldInfoListReply;
class GetRoomDataExternalListReply;
class GetRoomMemberDataExternalListReply;
class GetUserInfoListReply;
class LeaveRoomReply;
class SearchRoomReply;
} // namespace shadnet

namespace Libraries::Np::NpMatching2 {

/* PeerInfo::status values shared by the handshake worker and the HLE paths. */
inline constexpr s32 kMatching2ConnInactive = 0;
inline constexpr s32 kMatching2ConnPending = 1;
inline constexpr s32 kMatching2ConnActive = 2;

// Link reports (0x23) and relay assignments (0x24) share the matching2 UDP channel and magic.
// Kept here (not in the signaling TU) so the pass/handler derivation can be unit-tested without
// linking the emulator. The values live with the shared wire classifier so the P2P internal
// channel and the NpSignaling receive thread route them consistently.
inline constexpr u8 kLinkReportType = P2PRelayPolicy::kMatching2LinkReportType;
inline constexpr u8 kRelayAssignType = P2PRelayPolicy::kMatching2RelayAssignType;

#pragma pack(push, 1)
struct LinkReportHeader {
    u8 magic[4] = {'S', 'H', 'A', 'D'};
    u8 type = kLinkReportType;
    u8 version = 1;
    u16 from_member_id = 0;
    u64 room_id = 0;
    u16 generation = 0;
    u16 count = 0;
};
struct LinkReportEntry {
    u16 member_id = 0;
    u8 active = 0;
    u8 reserved = 0;
    u32 rtt_ms = 0;
};
struct RelayAssignPacket {
    u8 magic[4] = {'S', 'H', 'A', 'D'};
    u8 type = kRelayAssignType;
    u8 version = 1;
    // The destination that made the choice; it must be the UDP source when the relay receives
    // the assignment, and the relay must be the UDP source when the sender receives it.
    u16 assigner = 0;
    u16 src_member = 0;
    u16 dst_member = 0;
    u16 relay_member = 0;
    u64 room_id = 0;
    u16 ttl_seconds = 0;
    u16 reserved = 0;
};
#pragma pack(pop)
static_assert(sizeof(LinkReportHeader) == 20);
static_assert(sizeof(LinkReportEntry) == 8);
static_assert(sizeof(RelayAssignPacket) == 26);

struct PeerInfo {
    u32 addr = 0;
    u16 port = 0;
    OrbisNpMatching2RoomMemberId member_id = 0;
    s32 conn_id = 0;
    s32 status = 0;
    Libraries::Np::OrbisNpOnlineId online_id{};
    bool handshake_started = false;
    // True only after a *started* handshake was given its full budget and expired. A fresh peer
    // (status Inactive by default, never attempted) and a pair whose handshake never starts are
    // false, so the relay never pre-empts a direct attempt that has not had its chance. Cleared
    // when StartMatching2PeerHandshake enters Pending.
    bool handshake_expired = false;
    bool sent_check = false;
    bool sent_established = false;
    // The first Offer/Accept already tried to learn this peer's observed endpoint.
    bool endpoint_learned = false;
    // Room id the current addr/port were learned or published in. A cached endpoint from another
    // room (a leave and rejoin, or a new room) is never reused. 0 = no endpoint cached.
    u64 endpoint_room_id = 0;
    u64 nonce = 0;
    u32 ping_us = 0;
    std::chrono::steady_clock::time_point last_check_send{};
    // Pacing for the handshake worker, in milliseconds from a monotonic epoch (0 = unset).
    // `handshake_started_ms` is fixed when the peer enters pending and is never refreshed by a
    // retry, so a pair that never completes expires after P2PHandshakePolicy::kTimeoutMs instead
    // of parking the game in "synchronizing" forever.
    std::int64_t handshake_started_ms = 0;
    // The last Offer/Check attempt, successful or not: paces retries even when the endpoint
    // cannot be resolved and nothing was actually sent.
    std::int64_t last_attempt_ms = 0;
    // The last blocking RequestSignalingInfos request for this member.
    std::int64_t last_resolve_ms = 0;
    // Throttles the "unresolved endpoint" warning; the playtest of 2026-12-06 had 6 339 copies of
    // one line hide everything else.
    std::int64_t last_unresolved_log_ms = 0;
    u32 unresolved_suppressed = 0;
    // The standard-P2P-port candidate was already tried (and logged) for this member.
    bool standard_port_tried = false;
    // Last time the 0x1107 handler queued a restart for this member (1 Hz per member).
    std::int64_t last_restart_ms = 0;
    // Last time this peer's endpoint was confirmed by live evidence (an established direct link
    // or a relayed game datagram from the member). Keeps a stable relay-only peer visible after
    // the 20 s member-snapshot window (review v4-2).
    std::int64_t endpoint_confirmed_ms = 0;
};

/* Marks a peer as attempting the direct handshake.
 *
 * `new_attempt` is true when the caller is starting a fresh budget: the first attempt, or traffic
 * from a peer this side had already given up on. A Check that merely keeps an in-progress
 * handshake alive passes false and keeps the old clock, so a half-open pair cannot retry forever.
 * Either way the peer is no longer "expired" — a new attempt must wait its own 3 s relay grace
 * instead of letting the flag from the previous attempt start the relay immediately. Shared by
 * StartMatching2PeerHandshake and HandleMatching2HandshakePacket. */
inline void BeginMatching2PeerAttempt(PeerInfo& peer, std::int64_t now_ms, bool new_attempt) {
    peer.handshake_started = true;
    peer.handshake_expired = false;
    if (new_attempt) {
        peer.handshake_started_ms = now_ms;
        peer.unresolved_suppressed = 0;
    }
}

struct MemberBinCache {
    OrbisNpMatching2AttributeId id = 0;
    u64 update_date = 0;
    std::vector<u8> data;
};

struct MemberCache {
    Libraries::Np::OrbisNpId np_id{};
    Libraries::Np::OrbisNpAccountId account_id = 0;
    Libraries::Np::OrbisNpPlatformType platform = Libraries::Np::OrbisNpPlatformType::None;
    u64 join_date = 0;
    OrbisNpMatching2RoomMemberId member_id = 0;
    OrbisNpMatching2TeamId team_id = 0;
    OrbisNpMatching2RoomGroupId group_id = 0;
    OrbisNpMatching2NatType nat_type = 0;
    OrbisNpMatching2Flags flag_attr = 0;
    u32 addr = 0;
    u16 port = 0;
    // Monotonic receipt time of addr/port. The server only pushes on a change, so a complete
    // copy can outlive its server-side freshness; the client ages it out after
    // kMemberEndpointFreshMs instead of dialling it forever (review v3-2).
    std::int64_t endpoint_seen_ms = 0;
    std::map<OrbisNpMatching2AttributeId, MemberBinCache> bins;
};

/* Stores a current-room endpoint in the resolver's local peer copy and stamps it. Used for a
 * fresh server result and for the member-cache fallback, so the room-aware return cannot reject
 * an answer that was just accepted (review v2-4). */
inline bool AdoptResolvedPeerEndpoint(PeerInfo& peer, u64 room_id, u32 addr, u16 port) {
    if (!P2PHandshakePolicy::UsableEndpoint(addr, port)) {
        return false;
    }
    peer.addr = addr;
    peer.port = port;
    peer.endpoint_room_id = room_id;
    return true;
}

/* Applies a matching-server member endpoint to a peer cache and reports whether the cached
 * endpoint changed. The rules are the ones the 2026-12-07 playtest needed: a port-0 advertisement
 * is never stored, an endpoint stamped with another room is never reused (a rejoin still carried
 * a 50-minute-old mapping), and an endpoint learned from the member's own datagram in *this* room
 * wins over the server's older copy. */
inline bool AdoptServerPeerEndpoint(PeerInfo& peer, u64 room_id, u32 addr, u16 port) {
    const bool same_room =
        P2PHandshakePolicy::EndpointFromThisRoom(peer.endpoint_room_id, room_id);
    if (!same_room) {
        peer.endpoint_learned = false;
    }
    if (!P2PHandshakePolicy::UsableEndpoint(addr, port) || peer.endpoint_learned) {
        return false;
    }
    const bool changed = !same_room || peer.addr != addr || peer.port != port;
    peer.addr = addr;
    peer.port = port;
    peer.endpoint_room_id = room_id;
    return changed;
}

/* What sceNpMatching2SignalingGetConnectionStatus may hand the game. Only a complete endpoint is
 * ever returned: the peer's own learned endpoint first, then the room's published one. When
 * neither is known the caller reports "not connected" instead of addr:0, so the game stops
 * sending one packet per frame to a destination the transport refuses (the 2026-12-07
 * sys_sendto 65 storm). */
inline bool Matching2GamePeerEndpoint(const PeerInfo& peer, const MemberCache& member,
                                      std::int64_t now_ms, u32* out_addr, u16* out_port) {
    if (out_addr == nullptr || out_port == nullptr) {
        return false;
    }
    if (P2PHandshakePolicy::UsableEndpoint(peer.addr, peer.port)) {
        *out_addr = peer.addr;
        *out_port = peer.port;
        return true;
    }
    // The member copy is a server snapshot: hold it out once it is stale rather than dial it.
    if (P2PHandshakePolicy::UsableEndpoint(member.addr, member.port) &&
        P2PHandshakePolicy::MemberEndpointFresh(member.endpoint_seen_ms, now_ms)) {
        *out_addr = member.addr;
        *out_port = member.port;
        return true;
    }
    *out_addr = 0;
    *out_port = 0;
    return false;
}

/* Whether the game may be told this member is reachable. A learned endpoint is always trusted; a
 * server-derived one needs recent evidence: a live direct/relay link, a fresh member snapshot or
 * recent peer traffic. This is the single decision GetConnectionStatus and the resolver both
 * apply, so a stable relay-only peer is never reported inactive after 20 s (review v4-2). */
inline bool Matching2PeerEndpointConfirmed(const PeerInfo& peer, const MemberCache& member,
                                           bool link_live, std::int64_t now_ms) {
    return P2PHandshakePolicy::PeerEndpointFresh(
        peer.endpoint_learned, link_live, member.endpoint_seen_ms,
        peer.endpoint_confirmed_ms, now_ms);
}

// Marks the member/peer whose transport endpoint produced a locally delivered relayed game
// datagram. Registered with the transport; live traffic confirms a server-derived endpoint
// without waiting for a 0x1107 (review v4-2).
void ConfirmMatching2EndpointTraffic(u32 src_addr_nbo, u16 src_port_nbo);

// Milliseconds from a monotonic epoch for client-side endpoint receipt stamps.
inline std::int64_t Matching2NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// A member's view of the room's direct links, exchanged so a destination can pick a relay for a
// member it cannot reach. Bound to the room it was received in; reports expire after 10 s.
struct PeerLinkReport {
    u64 room_id = 0;
    u16 generation = 0;
    std::int64_t received_ms = 0;
    std::map<u16, bool> active;
    std::map<u16, u32> rtt_ms;
};

// Outbound: send traffic for dst_member through relay_member (installed by the destination's
// assignment, delivered through the relay).
struct RelayRule {
    u16 dst_member = 0;
    u16 relay_member = 0;
    std::int64_t expires_ms = 0;
};

// Inbound/forward permission for one pair and one relay, refreshed by the destination.
struct RelayGrant {
    u16 src_member = 0;
    u16 dst_member = 0;
    u16 relay_member = 0;
    std::int64_t expires_ms = 0;
};

struct RoomCache {
    u32 num_slots = 0;
    u64 mask_password = 0;
    OrbisNpMatching2SignalingType signaling_type = ORBIS_NP_MATCHING2_SIGNALING_TYPE_MESH;
    OrbisNpMatching2RoomMemberId signaling_main_member = 0;
    OrbisNpMatching2ServerId server_id = 0;
    OrbisNpMatching2WorldId world_id = 0;
    OrbisNpMatching2LobbyId lobby_id = 0;
    OrbisNpMatching2RoomId room_id = 0;
    u16 max_slot = 0;
    u16 public_slots = 0;
    u16 private_slots = 0;
    u16 open_public_slots = 0;
    u16 open_private_slots = 0;
    u64 passwd_slot_mask = 0;
    u64 joined_slot_mask = 0;
    OrbisNpMatching2Flags flags = 0;
    std::vector<OrbisNpMatching2RoomBinAttrInternal> bin_attrs_internal;
    std::vector<std::vector<u8>> bin_buffers;
    std::map<OrbisNpMatching2RoomGroupId, OrbisNpMatching2RoomGroup> groups;
    std::map<OrbisNpMatching2RoomMemberId, MemberCache> members;
    bool owner = false;
};

struct CallbackPayload {
    std::unique_ptr<OrbisNpMatching2RoomDataInternal> room_data;
    std::unique_ptr<OrbisNpMatching2CreateJoinRoomResponse> create_join_response;
    std::unique_ptr<OrbisNpMatching2CreateJoinRoomResponseA> create_join_response_a;
    std::unique_ptr<OrbisNpMatching2LeaveRoomResponse> leave_room_response;
    std::unique_ptr<OrbisNpMatching2SearchRoomResponse> search_room_response;
    std::unique_ptr<OrbisNpMatching2SearchRoomResponseA> search_room_response_a;
    std::unique_ptr<OrbisNpMatching2GetRoomDataExternalListResponse>
        room_data_external_list_response;
    std::unique_ptr<OrbisNpMatching2GetRoomDataExternalListResponseA>
        room_data_external_list_response_a;
    std::unique_ptr<OrbisNpMatching2GetRoomMemberDataExternalListResponse>
        room_member_data_external_list_response;
    std::unique_ptr<OrbisNpMatching2GetRoomMemberDataExternalListResponseA>
        room_member_data_external_list_response_a;
    std::unique_ptr<OrbisNpMatching2GetUserInfoListResponse> user_info_list_response;
    std::unique_ptr<OrbisNpMatching2GetUserInfoListResponseA> user_info_list_response_a;
    std::unique_ptr<OrbisNpMatching2GetWorldInfoListResponse> world_info_response;
    std::unique_ptr<OrbisNpMatching2SignalingGetPingInfoResponse> ping_info_response;
    std::vector<OrbisNpMatching2World> world_list;
    std::vector<OrbisNpMatching2RoomMemberDataInternal> member_data;
    std::vector<OrbisNpMatching2RoomMemberDataInternalA> member_data_a;
    std::vector<OrbisNpMatching2RoomMemberDataExternal> member_data_external;
    std::vector<OrbisNpMatching2RoomMemberDataExternalA> member_data_external_a;
    std::vector<OrbisNpMatching2RoomGroup> room_groups;
    std::vector<OrbisNpMatching2RoomGroup*> room_group_ptrs;
    std::vector<OrbisNpMatching2RoomBinAttrInternal> room_bin_attrs;
    std::vector<OrbisNpMatching2RoomBinAttrInternal*> room_bin_attr_ptrs;
    std::vector<OrbisNpMatching2RoomMemberBinAttrInternal> member_bin_attrs;
    std::vector<OrbisNpMatching2RoomDataExternal> room_data_external;
    std::vector<OrbisNpMatching2RoomDataExternalA> room_data_external_a;
    std::vector<OrbisNpMatching2UserInfo> user_info;
    std::vector<OrbisNpMatching2UserInfoA> user_info_a;
    std::vector<OrbisNpMatching2BinAttr> user_bin_attrs;
    std::vector<std::vector<u8>> bin_buffers;
    std::vector<OrbisNpMatching2IntAttr> ext_int_attrs;
    std::vector<OrbisNpMatching2BinAttr> ext_bin_attrs;
    std::vector<OrbisNpMatching2RoomGroupInfo> ext_room_groups;
    std::vector<Libraries::Np::OrbisNpId> ext_owner_npids;
    void* request_data = nullptr;

    std::unique_ptr<OrbisNpMatching2RoomMessageInfo> room_message_info;
    std::unique_ptr<OrbisNpMatching2RoomMessageInfoA> room_message_info_a;
    std::unique_ptr<OrbisNpMatching2RoomMessageDestination> room_message_dst;
    std::unique_ptr<Libraries::Np::OrbisNpId> room_message_src_npid;
    std::unique_ptr<Libraries::Np::OrbisNpPeerAddressA> room_message_src_addr;
    std::unique_ptr<Libraries::Np::OrbisNpOnlineId> room_message_src_online_id;
    std::vector<OrbisNpMatching2RoomMemberId> room_message_multicast_members;
    std::vector<u8> room_message_data;
    void* room_message_callback_data = nullptr;

    std::unique_ptr<OrbisNpMatching2RoomMemberUpdate> room_member_update;
    std::unique_ptr<OrbisNpMatching2RoomMemberUpdateA> room_member_update_a;
    std::unique_ptr<OrbisNpMatching2RoomUpdate> room_update;
    std::unique_ptr<OrbisNpMatching2RoomDataInternalUpdate> room_data_internal_update;
    std::unique_ptr<OrbisNpMatching2FlagAttr> event_chg_flag_attr;
    std::unique_ptr<OrbisNpMatching2FlagAttr> event_prev_flag_attr;
    std::unique_ptr<OrbisNpMatching2RoomPasswordSlotMask> event_chg_passwd_slot_mask;
    std::unique_ptr<OrbisNpMatching2RoomPasswordSlotMask> event_prev_passwd_slot_mask;
    std::unique_ptr<OrbisNpMatching2RoomMemberDataInternal> event_member;
    std::unique_ptr<OrbisNpMatching2RoomMemberDataInternalA> event_member_a;
    void* room_event_data = nullptr;

    CallbackPayload() = default;
    CallbackPayload(const CallbackPayload&) = delete;
    CallbackPayload& operator=(const CallbackPayload&) = delete;
    CallbackPayload(CallbackPayload&&) = delete;
    CallbackPayload& operator=(CallbackPayload&&) = delete;

    void Reset() {
        room_data.reset();
        create_join_response.reset();
        create_join_response_a.reset();
        leave_room_response.reset();
        search_room_response.reset();
        search_room_response_a.reset();
        room_data_external_list_response.reset();
        room_data_external_list_response_a.reset();
        room_member_data_external_list_response.reset();
        room_member_data_external_list_response_a.reset();
        user_info_list_response.reset();
        user_info_list_response_a.reset();
        world_info_response.reset();
        ping_info_response.reset();
        world_list.clear();
        member_data.clear();
        member_data_a.clear();
        member_data_external.clear();
        member_data_external_a.clear();
        room_groups.clear();
        room_group_ptrs.clear();
        room_bin_attrs.clear();
        room_bin_attr_ptrs.clear();
        member_bin_attrs.clear();
        room_data_external.clear();
        room_data_external_a.clear();
        user_info.clear();
        user_info_a.clear();
        user_bin_attrs.clear();
        bin_buffers.clear();
        ext_int_attrs.clear();
        ext_bin_attrs.clear();
        ext_room_groups.clear();
        ext_owner_npids.clear();
        request_data = nullptr;
        room_message_info.reset();
        room_message_info_a.reset();
        room_message_dst.reset();
        room_message_src_npid.reset();
        room_message_src_addr.reset();
        room_message_src_online_id.reset();
        room_message_multicast_members.clear();
        room_message_data.clear();
        room_message_callback_data = nullptr;
        room_member_update.reset();
        room_member_update_a.reset();
        room_update.reset();
        room_data_internal_update.reset();
        event_chg_flag_attr.reset();
        event_prev_flag_attr.reset();
        event_chg_passwd_slot_mask.reset();
        event_prev_passwd_slot_mask.reset();
        event_member.reset();
        event_member_a.reset();
        room_event_data = nullptr;
    }
};

// Error-path result for a disabled/unavailable Matching2 backend: a correctly sized, zeroed
// world list (world=null, worldNum=0). It never invents a world id or a successful list.
inline void* FillEmptyWorldInfoListPayload(CallbackPayload& p) {
    p.world_list.clear();
    p.world_info_response = std::make_unique<OrbisNpMatching2GetWorldInfoListResponse>();
    p.world_info_response->world = nullptr;
    p.world_info_response->worldNum = 0;
    p.request_data = p.world_info_response.get();
    return p.request_data;
}

struct ContextObject {
    /* Guards peers and room_cache (and the room_id/my_member_id they are keyed by). The matching2
     * handshake worker iterates peers while reply handling, member events and leave/teardown insert
     * and erase; without this lock the worker's iterator followed a freed tree node and crashed in
     * std::__tree_is_left_child at exmbonet.dll+0x169507 (rc9 online sessions). Recursive because
     * worker helpers called from the scan take it again. Lock order: ContextManager::m_mutex may be
     * held before this one (Reset/Create/Destroy), never the reverse; do not hold it across a
     * blocking network request. */
    mutable std::recursive_mutex mutex;

    OrbisNpMatching2ContextId ctx_id = 0;
    bool started = false;
    bool stop_pending = false;
    bool destroy_pending = false;
    bool a_variant = false;

    OrbisNpMatching2ServerId server_id = 1;
    OrbisNpServiceLabel service_label = 0;
    Libraries::Np::OrbisNpId owner_np_id{};
    Libraries::Np::OrbisNpOnlineId online_id{};

    u64 handler_registration_generation = 1;

    OrbisNpMatching2WorldId world_id = 0;
    OrbisNpMatching2LobbyId lobby_id = 0;
    OrbisNpMatching2RoomId room_id = 0;
    OrbisNpMatching2RoomMemberId my_member_id = 0;
    bool is_room_owner = false;
    u32 max_slot = 5;
    OrbisNpMatching2Flags flag_attr = 0;

    std::map<OrbisNpMatching2RoomMemberId, PeerInfo> peers;

    // Relay state. All of it is room-scoped and mutated only under this context's mutex; the
    // worker copies what it needs and calls the transport after the lock is dropped.
    std::map<u16, PeerLinkReport> link_reports;
    std::map<u16, RelayRule> relay_rules;   // outbound, keyed by destination member
    std::map<u32, RelayGrant> relay_grants; // inbound/forward, keyed (src<<16)|dst
    std::map<u16, P2PRelayPolicy::RateWindow> relay_assign_rates;
    std::map<u16, P2PRelayPolicy::RateWindow> relay_link_rates;
    // Per-member throttle for the relay_skip diagnostic (the pass runs at 1 Hz).
    std::map<u16, std::int64_t> relay_skip_log_ms;
    u64 relay_room_id = 0;
    // Bumped whenever the room or the member snapshot changes; a pass captures it and the
    // transport refuses an older snapshot that raced a leave/re-join.
    u64 relay_roster_hash = 0;

    std::map<OrbisNpMatching2RoomId, RoomCache> room_cache;

    /* The matching server's view of our own UDP endpoint. A member it publishes with port 0
     * cannot be dialled by any peer, and until now nothing on this side noticed: the worker now
     * keeps pinging on the retry cadence and reports once that UDP looks blocked (see
     * P2PHandshakePolicy::AdviseSelfEndpoint). Written under `mutex`: the join reply and the
     * room-member event set it, the handshake worker reads and ages it. */
    bool self_endpoint_published = false;
    std::int64_t self_endpoint_missing_since_ms = 0; // 0 = in a room with a published endpoint
    std::int64_t self_endpoint_report_ms = 0;        // last player notice (rate limit)
    /* Room create/join replies inside kRoomJoinLoopWindowMs: the game re-joins when a pair cannot
     * connect, so a burst of joins is the visible half of an unreachable member. */
    int room_joins_in_window = 0;
    std::int64_t room_join_window_start_ms = 0;
    /* The room member ids in the order the matching server listed them in the last create/join
     * reply. Diagnostics only: the transport logs it once at battle start next to the local pad
     * index. Nothing keys on the position (self is matched by member id everywhere). */
    std::vector<u16> room_seat_order;
    std::int64_t room_join_loop_report_ms = 0; // last loop notice (rate limit)

    CallbackPayload request_payload;
    CallbackPayload* request_payload_override = nullptr;
    CallbackPayload room_event_payload;

    OrbisNpMatching2ContextCallback context_callback = nullptr;
    void* context_callback_arg = nullptr;
    OrbisNpMatching2RequestCallback default_request_callback = nullptr;
    void* default_request_callback_arg = nullptr;
    OrbisNpMatching2RequestCallback per_request_callback = nullptr;
    void* per_request_callback_arg = nullptr;
    OrbisNpMatching2RoomEventCallback room_event_callback = nullptr;
    void* room_event_callback_arg = nullptr;
    OrbisNpMatching2RoomMessageCallback room_message_callback = nullptr;
    void* room_message_callback_arg = nullptr;
    OrbisNpMatching2LobbyEventCallback lobby_event_callback = nullptr;
    void* lobby_event_callback_arg = nullptr;
    OrbisNpMatching2LobbyMessageCallback lobby_message_callback = nullptr;
    void* lobby_message_callback_arg = nullptr;
    OrbisNpMatching2SignalingCallback signaling_callback = nullptr;
    void* signaling_callback_arg = nullptr;

    void Reset() {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        ctx_id = 0;
        started = false;
        stop_pending = false;
        destroy_pending = false;
        a_variant = false;
        server_id = 1;
        service_label = 0;
        owner_np_id = {};
        online_id = {};
        handler_registration_generation = 1;
        world_id = 0;
        lobby_id = 0;
        room_id = 0;
        my_member_id = 0;
        is_room_owner = false;
        max_slot = 5;
        flag_attr = 0;
        peers.clear();
        room_cache.clear();
        self_endpoint_published = false;
        self_endpoint_missing_since_ms = 0;
        self_endpoint_report_ms = 0;
        room_joins_in_window = 0;
        room_join_window_start_ms = 0;
        room_join_loop_report_ms = 0;
        room_seat_order.clear();
        // A destroyed session must authorise nothing: drop all relay state and advance the
        // generation so a snapshot built before the teardown cannot be installed afterwards.
        link_reports.clear();
        relay_rules.clear();
        relay_grants.clear();
        relay_assign_rates.clear();
        relay_link_rates.clear();
        relay_skip_log_ms.clear();
        relay_room_id = 0;
        relay_roster_hash = 0;
        request_payload.Reset();
        request_payload_override = nullptr;
        room_event_payload.Reset();
        context_callback = nullptr;
        context_callback_arg = nullptr;
        default_request_callback = nullptr;
        default_request_callback_arg = nullptr;
        per_request_callback = nullptr;
        per_request_callback_arg = nullptr;
        room_event_callback = nullptr;
        room_event_callback_arg = nullptr;
        room_message_callback = nullptr;
        room_message_callback_arg = nullptr;
        lobby_event_callback = nullptr;
        lobby_event_callback_arg = nullptr;
        lobby_message_callback = nullptr;
        lobby_message_callback_arg = nullptr;
        signaling_callback = nullptr;
        signaling_callback_arg = nullptr;
    }
};

/* Peer states the matching2 handshake worker acts on, copied out under ContextObject::mutex. */
struct Matching2DuePeer {
    OrbisNpMatching2RoomMemberId member_id = 0;
    PeerInfo peer;
    bool timed_out = false;
    // On a timeout, the learned endpoint that was dropped before the fallback to the room copy.
    // The diagnostic reports this endpoint, not the fallback it was replaced with.
    u32 cleared_addr = 0;
    u16 cleared_port = 0;
    bool cleared_learned = false;
};

// Re-resolves a member still in the room and not linked, before its server snapshot expires.
// Unlike StartMatching2PeerHandshake it leaves the pending/expiry clock and the handshake sends
// alone (review v4-2).
void RefreshMatching2MemberEndpoint(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                    OrbisNpMatching2RoomMemberId member_id);

struct Matching2PeerScan {
    OrbisNpMatching2RoomId room_id = 0;
    std::vector<Matching2DuePeer> due;
    // Members still in the room, not linked, whose server-derived endpoint snapshot is close to
    // its 20 s expiry. The worker re-resolves these before the gate holds them out (v4-2).
    std::vector<OrbisNpMatching2RoomMemberId> refresh;
};

/* The handshake worker's peer pass: reads ctx.room_id and room_cache, walks peers and marks
 * timed-out peers inactive, all under the context lock, and returns the work to do after the lock
 * is dropped (sends and events must not run under it). Kept here so the unresolved-endpoint /
 * teardown race has a direct regression test. */
inline Matching2PeerScan ScanMatching2Peers(ContextObject& ctx, std::int64_t now_ms) {
    Matching2PeerScan scan;
    std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
    scan.room_id = ctx.room_id;
    if (scan.room_id == 0 || ctx.room_cache.find(scan.room_id) == ctx.room_cache.end()) {
        return scan;
    }
    // The expiry budget is anchored on entering pending (P2PHandshakePolicy::kTimeoutMs), not on
    // the last send: an attempt that "succeeds" locally while nothing comes back used to refresh
    // the old clock, so a dead pair never expired and the game sat in "synchronizing" for as long
    // as the room existed. Marking the timeout here keeps the write under the context lock; the
    // DEAD event and the sends happen after it is dropped.
    for (auto& [member_id, peer] : ctx.peers) {
        if (peer.status != kMatching2ConnPending || !peer.handshake_started) {
            continue;
        }
        const auto action = P2PHandshakePolicy::Decide(
            P2PHandshakePolicy::PeerState::kPending, peer.handshake_started, now_ms,
            peer.handshake_started_ms, peer.last_attempt_ms);
        if (action == P2PHandshakePolicy::Action::kExpire) {
            peer.status = kMatching2ConnInactive;
            peer.handshake_started = false;
            peer.handshake_expired = true;
            peer.handshake_started_ms = 0;
            // A learned endpoint that never produced a direct link expires with the handshake
            // budget: fall back to the server's current endpoint rather than dialling a dead
            // NAT mapping forever (0003 review, stale learned endpoint). Keep the dropped
            // endpoint for the diagnostic; the fallback below overwrites `peer`.
            const u32 cleared_addr = peer.addr;
            const u16 cleared_port = peer.port;
            const bool cleared_learned = peer.endpoint_learned;
            peer.endpoint_learned = false;
            if (const auto member_it = ctx.room_cache[scan.room_id].members.find(member_id);
                member_it != ctx.room_cache[scan.room_id].members.end() &&
                P2PHandshakePolicy::UsableEndpoint(member_it->second.addr,
                                                   member_it->second.port)) {
                peer.addr = member_it->second.addr;
                peer.port = member_it->second.port;
                peer.endpoint_room_id = scan.room_id;
            }
            scan.due.push_back(
                {member_id, peer, true, cleared_addr, cleared_port, cleared_learned});
            continue;
        }
        if (action == P2PHandshakePolicy::Action::kRetry) {
            scan.due.push_back({member_id, peer, false});
        }
    }
    // A stable peer whose server binding does not change produces no 0x1107, and a pending
    // handshake with a cached endpoint does not re-resolve; refresh its member stamp before the
    // 20 s window closes, but never for a member that already has a working path.
    for (const auto& [member_id, member] : ctx.room_cache[scan.room_id].members) {
        if (member_id == 0 || member_id == ctx.my_member_id) {
            continue;
        }
        const auto peer_it = ctx.peers.find(member_id);
        const auto rule_it = ctx.relay_rules.find(static_cast<u16>(member_id));
        const auto grant_it =
            ctx.relay_grants.find((static_cast<u32>(member_id) << 16) |
                                  static_cast<u32>(ctx.my_member_id));
        const bool linked =
            (peer_it != ctx.peers.end() && peer_it->second.status == kMatching2ConnActive) ||
            (rule_it != ctx.relay_rules.end() && rule_it->second.expires_ms > now_ms) ||
            (grant_it != ctx.relay_grants.end() && grant_it->second.expires_ms > now_ms);
        const std::int64_t last_refresh =
            peer_it != ctx.peers.end() ? peer_it->second.last_resolve_ms : 0;
        if (P2PHandshakePolicy::ShouldRefreshMemberEndpoint(now_ms, member.endpoint_seen_ms,
                                                            last_refresh, linked)) {
            scan.refresh.push_back(member_id);
        }
    }
    return scan;
}

/* One assignment packet (and its destination) queued by the relay pass. The pass sends these
 * after dropping the context lock; keeping the bytes typed here lets the derivation be tested
 * without the emulator's net code. */
struct RelayPassSend {
    u32 addr = 0;
    u16 port = 0;
    std::vector<u8> bytes;
};

struct RelayPassSelected {
    u64 room_id = 0;
    u16 dst = 0;
    u16 relay = 0;
};

/* Why a blocked pair did not get a relay this pass. Emitted as `relay_skip` at most once per
 * member per 10 s (the pass runs at 1 Hz). Reasons are the ones the 2026-12-07 report §5 asked
 * for: the direct path has not passed its grace, no candidate is linked to both ends, the
 * destination's advertised endpoint is not known yet, or the assignment rate table is full. */
enum class RelaySkipReason : u8 {
    kGrace = 0,
    kNoReport = 1,
    kNoLink = 2,
    kNoCandidate = 3,
    kZeroEndpoint = 4,
    kRate = 5,
};

inline const char* RelaySkipReasonName(RelaySkipReason reason) {
    switch (reason) {
    case RelaySkipReason::kGrace:
        return "grace";
    case RelaySkipReason::kNoReport:
        return "no_report";
    case RelaySkipReason::kNoLink:
        return "no_link";
    case RelaySkipReason::kNoCandidate:
        return "no_candidate";
    case RelaySkipReason::kZeroEndpoint:
        return "zero_endpoint";
    case RelaySkipReason::kRate:
        return "rate";
    }
    return "unknown";
}

struct RelaySkip {
    u64 room_id = 0;
    u16 dst = 0;
    RelaySkipReason reason = RelaySkipReason::kNoCandidate;
    // Counters only: how long the pair has been waiting and how many candidates were considered.
    u32 wait_ms = 0;
    u16 candidates = 0;
};

/* Everything the relay pass derives from the room/peer/link-report maps. Filling it also applies
 * the pass-owned state transitions (TTL prune, inbound-grant retirement/refresh, relay selection,
 * outbound-rule erase). `bump_epoch` is reported rather than applied so this header stays free of
 * the transport (and can be linked into the lightweight tests). */
struct RelaySnapshot {
    std::vector<P2PRelayPolicy::MemberEntry> members;
    std::vector<P2PRelayPolicy::RuleEntry> rules;
    std::vector<P2PRelayPolicy::GrantEntry> grants;
    std::vector<RelayPassSend> sends;
    std::vector<RelayPassSelected> selected;
    std::vector<RelaySkip> skips;
    std::vector<std::pair<u64, u16>> released;
    // Outbound rules and inbound grants that were dropped because their TTL ran out. Emitted as
    // `signaling/relay_expired` so a route change caused by an expiring grant can be told from a
    // session error in a tester's log. Members only (aliased by the writer).
    std::vector<P2PRelayPolicy::RuleEntry> expired_rules;
    std::vector<P2PRelayPolicy::GrantEntry> expired_grants;
    // The room member ids in the order the matching server listed them at the last create/join
    // reply. The transport logs it once at battle start next to the local pad index, so a reader
    // can see whether "entry 0 is me" would be true (it is not assumed anywhere).
    std::vector<u16> seat_order;
    bool configure = false;
    bool clear_transport = false;
    bool bump_epoch = false;
    u16 self_member = 0;
    u64 room_id = 0;
};

/* The relay pass derivation. Takes ContextObject::mutex itself (like ScanMatching2Peers); the
 * caller sends `sends`, bumps the epoch when asked, and configures/clears the transport after it
 * returns. Kept next to ScanMatching2Peers so the glue between the tested policy and the tested
 * transport core has a direct regression test. */
inline RelaySnapshot BuildRelaySnapshot(ContextObject& ctx, std::int64_t now_ms,
                                        bool relay_enabled) {
    RelaySnapshot snap;
    std::lock_guard<std::recursive_mutex> lock(ctx.mutex);
    bool room_valid = ctx.room_id != 0;
    const RoomCache* room = nullptr;
    if (room_valid) {
        const auto room_it = ctx.room_cache.find(ctx.room_id);
        room_valid = room_it != ctx.room_cache.end();
        if (room_valid) {
            room = &room_it->second;
        }
    }
    if (!room_valid) {
        if (!ctx.relay_rules.empty() || !ctx.relay_grants.empty() ||
            !ctx.link_reports.empty()) {
            ctx.relay_rules.clear();
            ctx.relay_grants.clear();
            ctx.link_reports.clear();
            ctx.relay_assign_rates.clear();
            ctx.relay_link_rates.clear();
            ctx.relay_skip_log_ms.clear();
            ctx.relay_room_id = 0;
            ctx.relay_roster_hash = 0;
            snap.clear_transport = true;
        }
        return snap;
    }
    if (ctx.relay_room_id != ctx.room_id) {
        // A different room: reports are keyed by member id only, so nothing from the old room
        // may be reused.
        ctx.link_reports.clear();
        ctx.relay_rules.clear();
        ctx.relay_grants.clear();
        ctx.relay_assign_rates.clear();
        ctx.relay_link_rates.clear();
        ctx.relay_skip_log_ms.clear();
        ctx.relay_room_id = ctx.room_id;
        ctx.relay_roster_hash = 0;
    }

    const bool can_relay = ctx.my_member_id != 0;
    for (auto it = ctx.relay_rules.begin(); it != ctx.relay_rules.end();) {
        if (it->second.expires_ms <= now_ms) {
            snap.expired_rules.push_back(
                P2PRelayPolicy::RuleEntry{it->second.dst_member, it->second.relay_member});
            it = ctx.relay_rules.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = ctx.relay_grants.begin(); it != ctx.relay_grants.end();) {
        if (it->second.expires_ms <= now_ms) {
            snap.expired_grants.push_back(P2PRelayPolicy::GrantEntry{
                it->second.src_member, it->second.dst_member, it->second.relay_member});
            it = ctx.relay_grants.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = ctx.link_reports.begin(); it != ctx.link_reports.end();) {
        it = (it->second.room_id != ctx.room_id || now_ms - it->second.received_ms > 10'000)
                 ? ctx.link_reports.erase(it)
                 : std::next(it);
    }

    if (!relay_enabled || !can_relay) {
        if (!ctx.relay_rules.empty() || !ctx.relay_grants.empty()) {
            ctx.relay_rules.clear();
            ctx.relay_grants.clear();
            ctx.link_reports.clear();
            ctx.relay_assign_rates.clear();
            ctx.relay_link_rates.clear();
            ctx.relay_skip_log_ms.clear();
            snap.clear_transport = true;
        }
        return snap;
    }

    // Link report for every established peer.
    LinkReportHeader report{};
    report.from_member_id = static_cast<u16>(ctx.my_member_id);
    report.room_id = ctx.room_id;
    report.generation = static_cast<u16>(now_ms / 1000);
    std::array<LinkReportEntry, P2PRelayPolicy::kMaxLinkEntries> entries{};
    u16 entry_count = 0;
    for (const auto& [id, peer] : ctx.peers) {
        if (id == 0 || id == ctx.my_member_id ||
            entry_count >= P2PRelayPolicy::kMaxLinkEntries) {
            continue;
        }
        LinkReportEntry& entry = entries[entry_count++];
        entry.member_id = static_cast<u16>(id);
        entry.active = peer.status == kMatching2ConnActive ? 1 : 0;
        entry.rtt_ms = peer.ping_us / 1000;
    }
    report.count = entry_count;
    std::vector<u8> report_bytes(sizeof(report) + entry_count * sizeof(LinkReportEntry));
    std::memcpy(report_bytes.data(), &report, sizeof(report));
    if (entry_count != 0) {
        std::memcpy(report_bytes.data() + sizeof(report), entries.data(),
                    entry_count * sizeof(LinkReportEntry));
    }
    for (auto& [id, peer] : ctx.peers) {
        if (id == 0 || id == ctx.my_member_id || peer.status != kMatching2ConnActive ||
            !P2PHandshakePolicy::UsableEndpoint(peer.addr, peer.port) ||
            !P2PHandshakePolicy::EndpointFromThisRoom(peer.endpoint_room_id, ctx.room_id)) {
            continue;
        }
        snap.sends.push_back(RelayPassSend{peer.addr, peer.port, report_bytes});
    }

    // Roster for the transport and selection input.
    for (const auto& [id, member] : room->members) {
        if (id == 0 || snap.members.size() >= 32) {
            continue;
        }
        u32 addr = member.addr;
        u16 port = member.port;
        bool active = id == ctx.my_member_id;
        if (const auto peer_it = ctx.peers.find(id); peer_it != ctx.peers.end()) {
            // A cached endpoint is only trusted for the room it was learned/published in; the
            // room copy is the fallback for a rejoin.
            if (P2PHandshakePolicy::UsableEndpoint(peer_it->second.addr, peer_it->second.port) &&
                P2PHandshakePolicy::EndpointFromThisRoom(peer_it->second.endpoint_room_id,
                                                         ctx.room_id)) {
                addr = peer_it->second.addr;
                port = peer_it->second.port;
            }
            active = active || peer_it->second.status == kMatching2ConnActive;
        }
        snap.members.push_back(
            P2PRelayPolicy::MemberEntry{static_cast<u16>(id), addr, port, active});
    }
    // Any membership/endpoint/link change invalidates snapshots in flight.
    u64 roster_hash = 1469598103934665603ull;
    for (const auto& member : snap.members) {
        roster_hash = (roster_hash ^ (member.id * 0x9E3779B97F4A7C15ull)) * 1099511628211ull;
        roster_hash = (roster_hash ^ member.addr_nbo) * 1099511628211ull;
        roster_hash = (roster_hash ^ member.port_nbo) * 1099511628211ull;
        roster_hash = (roster_hash ^ (member.active ? 1u : 0u)) * 1099511628211ull;
    }
    if (roster_hash != ctx.relay_roster_hash) {
        ctx.relay_roster_hash = roster_hash;
        snap.bump_epoch = true;
    }

    // Rebuild this client's inbound grants (dst == self); forward grants (dst != self) are the
    // relay role and stay until they expire.
    std::map<u16, u16> previous_inbound;
    for (auto it = ctx.relay_grants.begin(); it != ctx.relay_grants.end();) {
        if (it->second.dst_member != ctx.my_member_id) {
            ++it;
            continue;
        }
        const auto src_peer = ctx.peers.find(it->second.src_member);
        const bool src_active =
            src_peer != ctx.peers.end() && src_peer->second.status == kMatching2ConnActive;
        previous_inbound[it->second.src_member] = it->second.relay_member;
        if (!src_active) {
            it = ctx.relay_grants.erase(it);
            continue;
        }
        // The destination sees the link up. Asymmetric case (destination active, source not
        // yet): the source may still be relaying, so keep the grant alive. Only once the
        // source's own report says it also has the link is the grant retired, after a short
        // grace for frames still in flight.
        bool src_sees_self_active = false;
        const auto report_it = ctx.link_reports.find(it->second.src_member);
        if (report_it != ctx.link_reports.end() && report_it->second.room_id == ctx.room_id) {
            const auto link_it =
                report_it->second.active.find(static_cast<u16>(ctx.my_member_id));
            src_sees_self_active =
                link_it != report_it->second.active.end() && link_it->second;
        }
        if (src_sees_self_active) {
            it->second.expires_ms = std::min(it->second.expires_ms, now_ms + 1000);
        } else {
            it->second.expires_ms = now_ms + P2PRelayPolicy::kGrantTtlMs;
        }
        ++it;
    }

    constexpr std::int64_t kRelayGraceMs = 3000;
    // At most one relay_skip per member per 10 s: the pass is 1 Hz and a permanently blocked
    // pair must not turn the diagnostic into the thing it is meant to explain.
    constexpr std::int64_t kRelaySkipLogMs = 10'000;
    const auto note_skip = [&](u16 member_id, RelaySkipReason reason, std::int64_t wait_ms,
                               u16 candidate_count) {
        auto& last = ctx.relay_skip_log_ms[member_id];
        if (last != 0 && now_ms - last < kRelaySkipLogMs) {
            return;
        }
        last = now_ms;
        RelaySkip skip{};
        skip.room_id = ctx.room_id;
        skip.dst = member_id;
        skip.reason = reason;
        skip.wait_ms = wait_ms < 0 ? 0 : static_cast<u32>(wait_ms);
        skip.candidates = candidate_count;
        snap.skips.push_back(skip);
    };
    for (const auto& [id, peer] : ctx.peers) {
        if (id == 0 || id == ctx.my_member_id || peer.status == kMatching2ConnActive) {
            continue;
        }
        // Relay only after the direct handshake is known dead or has been pending for the whole
        // grace. A fresh peer (never attempted) is not expired, so it is not relayed yet.
        if (!P2PRelayPolicy::PastRelayGrace(
                peer.handshake_expired, peer.status == kMatching2ConnPending,
                peer.handshake_started, peer.handshake_started_ms, now_ms, kRelayGraceMs)) {
            if (peer.status == kMatching2ConnPending && peer.handshake_started_ms != 0) {
                note_skip(static_cast<u16>(id), RelaySkipReason::kGrace,
                          now_ms - peer.handshake_started_ms, 0);
            }
            continue;
        }
        // Only a current room member can be relayed for. MEMBER_LEFT erases the peer entry as
        // well, so this is a belt-and-braces roster check (no cross-room forwarding).
        const auto member_it = room->members.find(id);
        if (member_it == room->members.end()) {
            continue;
        }
        u32 dst_addr = peer.addr;
        u16 dst_port = peer.port;
        if (!P2PHandshakePolicy::UsableEndpoint(dst_addr, dst_port)) {
            dst_addr = member_it->second.addr;
            dst_port = member_it->second.port;
        }
        std::array<P2PRelayPolicy::Candidate, 16> candidates{};
        size_t candidate_count = 0;
        size_t report_count = 0;
        for (const auto& [candidate_id, candidate] : ctx.peers) {
            if (candidate_id == id || candidate_id == ctx.my_member_id ||
                candidate.status != kMatching2ConnActive ||
                !P2PHandshakePolicy::UsableEndpoint(candidate.addr, candidate.port) ||
                !P2PHandshakePolicy::EndpointFromThisRoom(candidate.endpoint_room_id,
                                                          ctx.room_id) ||
                candidate_count >= candidates.size()) {
                continue;
            }
            const auto report_it = ctx.link_reports.find(candidate_id);
            if (report_it == ctx.link_reports.end() ||
                report_it->second.room_id != ctx.room_id) {
                continue;
            }
            ++report_count;
            const auto link_it = report_it->second.active.find(id);
            if (link_it == report_it->second.active.end() || !link_it->second) {
                continue;
            }
            const auto rtt_it = report_it->second.rtt_ms.find(id);
            candidates[candidate_count++] = P2PRelayPolicy::Candidate{
                static_cast<u16>(candidate_id), true, candidate.ping_us / 1000, true,
                rtt_it != report_it->second.rtt_ms.end() ? rtt_it->second : 0};
        }
        const u16 relay = P2PRelayPolicy::ChooseRelay(candidates.data(), candidate_count);
        if (relay == 0) {
            note_skip(static_cast<u16>(id),
                      report_count == 0 ? RelaySkipReason::kNoReport : RelaySkipReason::kNoLink,
                      0, static_cast<u16>(candidate_count));
            continue;
        }
        const u32 key =
            (static_cast<u32>(id) << 16) | static_cast<u32>(ctx.my_member_id);
        ctx.relay_grants[key] =
            RelayGrant{static_cast<u16>(id), static_cast<u16>(ctx.my_member_id), relay,
                       now_ms + P2PRelayPolicy::kGrantTtlMs};
        const auto previous = previous_inbound.find(static_cast<u16>(id));
        if (previous == previous_inbound.end() || previous->second != relay) {
            snap.selected.push_back(
                RelayPassSelected{ctx.room_id, static_cast<u16>(id), relay});
        }
        if (!P2PHandshakePolicy::UsableEndpoint(dst_addr, dst_port)) {
            // Selected, but this side has no endpoint for the source. The relay still carries the
            // direction; delivery needs the game to know a source endpoint, so this is reported
            // rather than papered over with port 0 (fix 3 keeps the game from being told one).
            note_skip(static_cast<u16>(id), RelaySkipReason::kZeroEndpoint, 0,
                      static_cast<u16>(candidate_count));
        }
        // Assignment to the relay; it forwards to the source.
        const auto relay_peer = ctx.peers.find(relay);
        if (relay_peer == ctx.peers.end() ||
            !P2PHandshakePolicy::UsableEndpoint(relay_peer->second.addr,
                                                relay_peer->second.port) ||
            !P2PHandshakePolicy::EndpointFromThisRoom(relay_peer->second.endpoint_room_id,
                                                      ctx.room_id)) {
            continue;
        }
        // The assignment channel is rate-limited per sender on the receive side; the bounded
        // table must have a slot for the relay before this pass sends to it.
        if (ctx.relay_assign_rates.find(relay) == ctx.relay_assign_rates.end() &&
            ctx.relay_assign_rates.size() >= P2PRelayPolicy::kMaxAssignRatePeers) {
            note_skip(static_cast<u16>(id), RelaySkipReason::kRate, 0,
                      static_cast<u16>(candidate_count));
            continue;
        }
        RelayAssignPacket assign{};
        assign.assigner = static_cast<u16>(ctx.my_member_id);
        assign.src_member = static_cast<u16>(id);
        assign.dst_member = static_cast<u16>(ctx.my_member_id);
        assign.relay_member = relay;
        assign.room_id = ctx.room_id;
        assign.ttl_seconds = 30;
        std::vector<u8> bytes(sizeof(assign));
        std::memcpy(bytes.data(), &assign, sizeof(assign));
        // The destination's grant for the relay.
        snap.sends.push_back(
            RelayPassSend{relay_peer->second.addr, relay_peer->second.port, bytes});
        // The same assignment, addressed to the room host, which forwards it to the source.
        const u16 host_member = static_cast<u16>(room->signaling_main_member);
        if (host_member != 0 && host_member != ctx.my_member_id && host_member != relay) {
            const auto host_peer = ctx.peers.find(host_member);
            if (host_peer != ctx.peers.end() &&
                P2PHandshakePolicy::UsableEndpoint(host_peer->second.addr,
                                                   host_peer->second.port) &&
                P2PHandshakePolicy::EndpointFromThisRoom(host_peer->second.endpoint_room_id,
                                                          ctx.room_id)) {
                snap.sends.push_back(RelayPassSend{host_peer->second.addr,
                                                   host_peer->second.port, std::move(bytes)});
            }
        }
    }
    // A rule must disappear as soon as this side has a direct link.
    for (auto it = ctx.relay_rules.begin(); it != ctx.relay_rules.end();) {
        const auto dst_peer = ctx.peers.find(it->first);
        if (dst_peer != ctx.peers.end() &&
            dst_peer->second.status == kMatching2ConnActive) {
            it = ctx.relay_rules.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& [src, relay] : previous_inbound) {
        (void)relay;
        if (ctx.relay_grants.count((static_cast<u32>(src) << 16) |
                                   static_cast<u32>(ctx.my_member_id)) == 0) {
            snap.released.emplace_back(ctx.room_id, src);
        }
    }

    for (const auto& [key, grant] : ctx.relay_grants) {
        (void)key;
        snap.grants.push_back(P2PRelayPolicy::GrantEntry{grant.src_member, grant.dst_member,
                                                         grant.relay_member});
    }
    for (const auto& [dst, rule] : ctx.relay_rules) {
        (void)dst;
        snap.rules.push_back(
            P2PRelayPolicy::RuleEntry{rule.dst_member, rule.relay_member});
    }
    snap.self_member = static_cast<u16>(ctx.my_member_id);
    snap.room_id = ctx.room_id;
    for (const u16 id : ctx.room_seat_order) {
        if (snap.seat_order.size() >= 8) {
            break;
        }
        snap.seat_order.push_back(id);
    }
    snap.configure = true;
    return snap;
}

/* The assignment handler's derivation: the same booleans DecideAssign consumes, built from the
 * room/peer maps. Kept separate from the handler so a wrong peer lookup is a test failure rather
 * than a compile-only risk. `rate_ok` is computed by the caller (it owns the rate window). */
inline P2PRelayPolicy::AssignView BuildRelayAssignView(const ContextObject& ctx,
                                                       const RoomCache& room,
                                                       const RelayAssignPacket& packet,
                                                       u16 from_member,
                                                       std::int64_t now_ms, bool rate_ok) {
    P2PRelayPolicy::AssignView view{};
    const auto peer_it = ctx.peers.find(from_member);
    view.from_active =
        peer_it != ctx.peers.end() && peer_it->second.status == kMatching2ConnActive;

    const auto src_it = ctx.peers.find(packet.src_member);
    const auto dst_it = ctx.peers.find(packet.dst_member);
    view.src_active = src_it != ctx.peers.end() &&
                      src_it->second.status == kMatching2ConnActive &&
                      src_it->second.addr != 0 && src_it->second.port != 0;
    // "Known" is membership, not an advertised endpoint: the outbound rule is keyed by member id
    // and the relay needs only the id to carry the pair. A destination published with port 0 is
    // still a valid rule target (change 2); the endpoint is the relay's problem, not the source's.
    view.dst_known = dst_it != ctx.peers.end();
    view.self_link_to_dst_active =
        dst_it != ctx.peers.end() && dst_it->second.status == kMatching2ConnActive;
    view.past_grace =
        dst_it == ctx.peers.end() ||
        P2PRelayPolicy::PastRelayGrace(dst_it->second.handshake_expired,
                                       dst_it->second.status == kMatching2ConnPending,
                                       dst_it->second.handshake_started,
                                       dst_it->second.handshake_started_ms, now_ms, 3000);
    view.host_has_src_link = view.src_active;
    const auto relay_it = ctx.peers.find(packet.relay_member);
    view.self_link_to_relay_active =
        relay_it != ctx.peers.end() && relay_it->second.status == kMatching2ConnActive &&
        relay_it->second.addr != 0 && relay_it->second.port != 0;

    view.self_member = static_cast<u16>(ctx.my_member_id);
    view.host_member = static_cast<u16>(room.signaling_main_member);
    view.from_member = from_member;
    view.src_member = packet.src_member;
    view.dst_member = packet.dst_member;
    view.relay_member = packet.relay_member;
    view.assigner = packet.assigner;
    view.rate_ok = rate_ok;
    return view;
}

struct RequestCallbackInfo {
    OrbisNpMatching2RequestCallback callback = nullptr;
    void* arg = nullptr;
};

class ContextManager {
public:
    static constexpr u32 kMaxContexts = 10;

    static ContextManager& Instance();

    s32 CreateContext(const OrbisNpId* owner_np_id, OrbisNpServiceLabel service_label,
                      OrbisNpMatching2ContextId* out_ctx_id, bool a_variant = false);

    bool Check(OrbisNpMatching2ContextId ctx_id);
    ContextObject* Get(OrbisNpMatching2ContextId ctx_id);
    bool Destroy(OrbisNpMatching2ContextId ctx_id);
    void CompleteStop(OrbisNpMatching2ContextId ctx_id);

    s32 Start(OrbisNpMatching2ContextId ctx_id);
    s32 Stop(OrbisNpMatching2ContextId ctx_id);

    void ApplyContextCallback(OrbisNpMatching2ContextCallback callback, void* arg);

    void Reset();

private:
    ContextManager() = default;
    ContextObject* GetLocked(OrbisNpMatching2ContextId ctx_id);

    std::mutex m_mutex;
    std::array<ContextObject, kMaxContexts + 1> m_contexts{};
    std::array<bool, kMaxContexts + 1> m_used{};
    OrbisNpMatching2ContextId m_next_id = 1;

    OrbisNpMatching2ContextCallback m_pending_context_callback = nullptr;
    void* m_pending_context_callback_arg = nullptr;
};

struct PendingEvent {
    enum Type {
        CONTEXT_CB,
        REQUEST_CB,
        SIGNALING_CB,
        ROOM_EVENT_CB,
        LOBBY_EVENT_CB,
        LOBBY_MESSAGE_CB,
        ROOM_MESSAGE_CB,
    };
    Type type = CONTEXT_CB;
    OrbisNpMatching2ContextId ctx_id = 0;
    std::chrono::steady_clock::time_point fire_at;

    OrbisNpMatching2Event ctx_event{};
    OrbisNpMatching2EventCause ctx_event_cause{};
    s32 error_code = 0;

    OrbisNpMatching2RequestId req_id = 0;
    OrbisNpMatching2Event req_event{};
    OrbisNpMatching2RequestCallback request_cb = nullptr;
    void* request_cb_arg = nullptr;
    void* request_data = nullptr;
    std::shared_ptr<CallbackPayload> request_payload_owner;

    OrbisNpMatching2RoomId room_id = 0;
    OrbisNpMatching2RoomMemberId member_id = 0;
    OrbisNpMatching2Event sig_event{};
    u32 conn_id = 0;

    OrbisNpMatching2Event room_event{};
    void* room_event_data = nullptr;

    OrbisNpMatching2LobbyId lobby_id = 0;
    OrbisNpMatching2Event lobby_event{};
    void* lobby_event_data = nullptr;

    OrbisNpMatching2RoomMemberId src_member_id = 0;
    OrbisNpMatching2Event msg_event{};
    void* message_data = nullptr;
};

struct NpMatching2State {
    std::atomic<bool> initialized = false;

    OrbisNpMatching2RequestId next_request_id = 1;
    std::mutex mutex;

    Kernel::PthreadT dispatch_thread = nullptr;
    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::vector<PendingEvent> pending_events;
    std::atomic<bool> dispatch_running{false};
};

extern NpMatching2State g_state;

OrbisNpMatching2RequestId AllocRequestId();

bool IsInitialized();
void SetInitialized(bool initialized);
void StoreRequestCallback(ContextObject* ctx, const OrbisNpMatching2RequestOptParam* requestOpt);
RequestCallbackInfo ConsumeRequestCallback(ContextObject* ctx);

void* BuildCreateJoinRoomPayload(ContextObject& ctx, const shadnet::CreateJoinRoomResponse& resp);
void* BuildCreateJoinRoomPayloadA(ContextObject& ctx, const shadnet::CreateJoinRoomResponse& resp);
void* BuildLeaveRoomPayload(ContextObject& ctx, const shadnet::LeaveRoomReply& resp);
void* BuildGetWorldInfoListPayload(ContextObject& ctx, const shadnet::GetWorldInfoListReply& resp);
// Error-path result for a disabled/unavailable Matching2 backend: a correctly sized, zeroed
// world list (world=null, worldNum=0). It never invents a world id or a successful list.
void* BuildEmptyWorldInfoListPayload(ContextObject& ctx);
void* BuildSearchRoomPayload(ContextObject& ctx, const shadnet::SearchRoomReply& resp);
void* BuildSearchRoomPayloadA(ContextObject& ctx, const shadnet::SearchRoomReply& resp);
void* BuildGetRoomDataExternalListPayload(ContextObject& ctx,
                                          const shadnet::GetRoomDataExternalListReply& resp);
void* BuildGetRoomDataExternalListPayloadA(ContextObject& ctx,
                                           const shadnet::GetRoomDataExternalListReply& resp);
void* BuildGetRoomMemberDataExternalListPayload(
    ContextObject& ctx, const shadnet::GetRoomMemberDataExternalListReply& resp);
void* BuildGetRoomMemberDataExternalListPayloadA(
    ContextObject& ctx, const shadnet::GetRoomMemberDataExternalListReply& resp);
void* BuildGetUserInfoListPayload(ContextObject& ctx, const shadnet::GetUserInfoListReply& resp);
void* BuildGetUserInfoListPayloadA(ContextObject& ctx, const shadnet::GetUserInfoListReply& resp);
void* BuildGetRoomDataInternalPayload(ContextObject& ctx, OrbisNpMatching2RoomId room_id);
void* BuildRoomMessagePayload(CallbackPayload& p, bool a_variant, OrbisNpMatching2CastType castType,
                              const std::vector<OrbisNpMatching2RoomMemberId>& dstMembers,
                              const MemberCache* srcMember, const std::vector<u8>& msg);

void InitEventDispatcher();
void TermEventDispatcher();

void ScheduleEvent(PendingEvent ev);

PS4_SYSV_ABI void* EventDispatcherThreadMain(void* arg);

} // namespace Libraries::Np::NpMatching2
