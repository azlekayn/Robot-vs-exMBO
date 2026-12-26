// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/network/net.h"
#include "core/libraries/network/net_upnp.h"
#include "core/libraries/network/sockets.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_matching2/np_matching2_internal.h"
#include "core/libraries/np/np_matching2/np_matching2_mm.h"
#include "core/libraries/np/np_retry_policy.h"
#include "core/libraries/np/np_matching2/np_matching2_pending.h"
#include "compat_gate.h"
#include "runtime_host_api.h" // runtime_deterministic_fp (#9): advertise exact FP only if rewritten
#include "core/libraries/np/np_matching2/np_matching2_signaling.h"
#include "core/libraries/np/np_signaling/np_signaling_stubs.h"
#include "shadnet.pb.h"
#include "shadnet/client.h"
#include "sanctuary_net_diag.h"

namespace Libraries::Np::NpMatching2 {

namespace {

struct PendingRequest {
    OrbisNpMatching2ContextId ctx_id = 0;
    OrbisNpMatching2RequestId req_id = 0;
    OrbisNpMatching2Event req_event{};
    bool a_variant = false;
    OrbisNpMatching2RequestCallback request_cb = nullptr;
    void* request_cb_arg = nullptr;
    // The game-plane floor the server published at sign-in, captured when the request is submitted
    // (ShadNetClient::GetServerMinCompat). The room check judges this build against what the
    // server said, not against a compile-time constant (review 5, finding 1).
    u32 server_min_compat = 0;
};

struct MmClientState {
    std::shared_ptr<ShadNet::ShadNetClient> client;
    std::mutex mutex;
    // Serializes the whole Set/Clear lifecycle. Lock order: lifecycle_mutex -> mutex (and
    // lifecycle_mutex -> g_matching2_thread_mutex via Start/Stop). No path takes them reversed.
    std::mutex lifecycle_mutex;
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;

    std::mutex pending_mutex;
    std::map<u64, PendingRequest> pending;
    std::set<u64> cancelled; /* rolled-back pkt_ids whose late replies must not look unknown */

    std::mutex sig_mutex;
    std::condition_variable sig_cv;
    std::map<u64, std::pair<ShadNet::ErrorType, std::vector<u8>>> sig_replies;
    // pkt_ids a caller is still waiting for. OnMatchingReply stores a reply only for an id in
    // this set, so a reply that arrives after the caller timed out is dropped instead of
    // accumulating in sig_replies for the rest of the session (review n5-1).
    std::set<u64> sig_waiters;
};

MmClientState g_mm;

u32 IpStringToAddr(std::string_view ip) {
    u32 a, b, c, d;
    if (std::sscanf(std::string(ip).c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        return 0;
    }
    return a | (b << 8) | (c << 16) | (d << 24);
}

bool IsMatching2BackendDisabled() {
    std::lock_guard lock(g_mm.mutex);
    return !g_mm.matching2_enabled;
}

bool IsContextLifecycleEvent(OrbisNpMatching2Event event) {
    return event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
           event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED;
}

template <typename T>
std::vector<u8> MakeProtoPayload(const T& msg) {
    std::string bytes;
    (void)msg.SerializeToString(&bytes);
    const u32 len = static_cast<u32>(bytes.size());
    std::vector<u8> out;
    out.reserve(4 + bytes.size());
    out.push_back(static_cast<u8>(len));
    out.push_back(static_cast<u8>(len >> 8));
    out.push_back(static_cast<u8>(len >> 16));
    out.push_back(static_cast<u8>(len >> 24));
    out.insert(out.end(), bytes.begin(), bytes.end());
    return out;
}

std::string OnlineIdToString(const Libraries::Np::OrbisNpOnlineId& online_id) {
    char buf[ORBIS_NP_ONLINEID_MAX_LENGTH + 1]{};
    std::memcpy(buf, online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    return std::string(buf);
}

void AppendBinAttr(shadnet::MatchingBinAttr* dst, const OrbisNpMatching2BinAttr& src) {
    dst->set_attr_id(src.id);
    if (src.data && src.dataSize > 0) {
        dst->set_data(src.data, src.dataSize);
    }
}

void AppendIntAttr(shadnet::MatchingIntAttr* dst, const OrbisNpMatching2IntAttr& src) {
    dst->set_attr_id(src.id);
    dst->set_attr_value(src.num);
}

void AppendRoomGroupConfig(shadnet::MatchingRoomGroupConfig* dst,
                           const OrbisNpMatching2RoomGroupConfig& src) {
    dst->set_slot_count(src.slots);
    dst->set_has_label(src.hasLabel);
    dst->set_has_passwd(src.hasPassword);
    if (src.hasLabel) {
        dst->set_label(src.label.data, sizeof(src.label.data));
    }
}

void AppendCreateJoinRoomCommon(shadnet::CreateRoomRequest& req, const void* room_passwd,
                                const OrbisNpMatching2RoomPasswordSlotMask* passwd_slot_mask,
                                const void* group_config, u64 group_configs,
                                const void* join_group_label) {
    if (room_passwd) {
        const auto* password = static_cast<const OrbisNpMatching2SessionPassword*>(room_passwd);
        req.set_room_password(password->data, sizeof(password->data));
    }
    if (passwd_slot_mask) {
        req.set_has_passwd_slot_mask(true);
        req.set_passwd_slot_mask(*passwd_slot_mask);
    }
    if (group_config) {
        const auto* groups = static_cast<const OrbisNpMatching2RoomGroupConfig*>(group_config);
        for (u64 i = 0; i < group_configs; ++i) {
            AppendRoomGroupConfig(req.add_group_configs(), groups[i]);
        }
    }
    if (join_group_label) {
        const auto* label = static_cast<const OrbisNpMatching2GroupLabel*>(join_group_label);
        req.set_join_group_label(label->data, sizeof(label->data));
    }
}

std::string ExtractProtoBytes(const std::vector<u8>& payload, size_t offset = 0) {
    if (payload.size() < offset + 4) {
        return {};
    }
    const u32 len = static_cast<u32>(payload[offset]) |
                    (static_cast<u32>(payload[offset + 1]) << 8) |
                    (static_cast<u32>(payload[offset + 2]) << 16) |
                    (static_cast<u32>(payload[offset + 3]) << 24);
    if (payload.size() < offset + 4 + len) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(payload.data() + offset + 4), len);
}

void DispatchRequestComplete(const PendingRequest& pr, ShadNet::ErrorType error,
                             const std::vector<u8>& body) {
    ContextObject* ctx = ContextManager::Instance().Get(pr.ctx_id);
    if (!ctx) {
        return;
    }

    s32 error_code = (error == ShadNet::ErrorType::NoError) ? 0 : static_cast<s32>(error);

    // Mixed-version refusal at join/create (compat_gate.h). The reply that carries the room also
    // carries every member's advertised game-plane capabilities; if any of them lacks the ordered
    // input plane (0 bits = an older build that sends nothing) the room cannot start: that peer's
    // datagrams have no ordinal. The exact-FP bit is a peer capability, so a member that disagrees
    // with this build about it is refused too (an rc13 peer, this build with the rewrite off): the
    // two would not compute the console's 1/x and 1/sqrt(x) the same way. Fail the request here,
    // before any room state is built, with a message the player can act on.
    //
    // This check fails CLOSED: a reply without details(), or a details() whose member list is
    // empty, is refused rather than skipped - "nothing says otherwise" is not agreement. The
    // creator's own reply names only itself, so its real check is the member-joined path below,
    // and the server applies the same equality at join (gvnet_server.cpp CmdJoinRoom).
    if (error == ShadNet::ErrorType::NoError &&
        (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
         pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A ||
         pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
         pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A)) {
        const std::string proto = ExtractProtoBytes(body);
        shadnet::CreateJoinRoomResponse details;
        bool have_details = false;
        if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
            shadnet::CreateRoomReply reply;
            have_details = reply.ParseFromString(proto) && reply.has_details();
            if (have_details) details = reply.details();
        } else {
            shadnet::JoinRoomReply reply;
            have_details = reply.ParseFromString(proto) && reply.has_details();
            if (have_details) details = reply.details();
        }
        ShadNetCompat::Room room;
        ShadNetCompat::Verdict verdict = ShadNetCompat::Verdict::kNoMemberDetails;
        if (have_details) {
            room.min_compat = details.min_compat();
            for (const auto& m : details.members()) {
                room.members.push_back(m.compat_bits());
            }
            // What this server reported at sign-in, not kServerMinimum (review 5, finding 1): the
            // sign-in floor is the same server's minimum. Login guarantees it is non-zero.
            verdict = ShadNetCompat::Check(
                ShadNetCompat::Advertised(runtime_deterministic_fp() != 0),
                pr.server_min_compat, room);
        }
        if (!ShadNetCompat::Allowed(verdict)) {
            // Name the side that lacks a bit, and this build's own reason when it is ours.
            const std::string why = ShadNetCompat::Message(
                verdict, runtime_deterministic_fp_reason());
            LOG_ERROR(Lib_NpMatching2, "Room refused: {}", why);
            std::printf("Online: %s\n", why.c_str());
            std::fflush(stdout);
            if (sanctuary_net_diag_enabled()) {
                sanctuary_net_diag_event("matching", "compat_refused",
                                         (std::string("\"reason\":\"") + why + "\"").c_str());
            }
            error_code = static_cast<s32>(ShadNet::ErrorType::InvalidInput);
        }
    }

    // The matching server answers Unauthorized (23) for a request that arrives on a connection
    // which is not signed in. The usual cause is the same player name/ID signing in again: the
    // server closes the earlier session. A bare "23" reaches the game's error dialog, so say what
    // happened in words and record it for net-diag.
    if (error == ShadNet::ErrorType::Unauthorized) {
        LOG_WARNING(Lib_NpMatching2,
                    "matching2 request rejected: this session is not signed in (is the same player "
                    "name connected twice?). Sign in again or use a different player name");
        if (sanctuary_net_diag_enabled()) {
            sanctuary_net_diag_event("matching", "unauthorized",
                                     "\"reason\":\"session_not_signed_in\"");
        }
    }

    if (pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
        pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
        PendingEvent ev{};
        ev.type = PendingEvent::CONTEXT_CB;
        ev.ctx_id = pr.ctx_id;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.ctx_event = pr.req_event;
        ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
        ev.error_code = error_code;
        ScheduleEvent(std::move(ev));
        if (sanctuary_net_diag_enabled()) {
            const std::string context_alias = sanctuary_net_diag_alias("ctx", pr.ctx_id);
            const std::string fields = "\"context\":\"" + context_alias + "\",\"ok\":" +
                                       (error_code == 0 ? "true" : "false");
            sanctuary_net_diag_event(
                "matching",
                pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ? "context_started"
                                                                         : "context_stopped",
                fields.c_str());
        }
        return;
    }

    void* request_data = nullptr;
    std::shared_ptr<CallbackPayload> request_payload_owner;

    if (error_code == 0) {
        OrbisNpMatching2RoomId diag_room_before = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            diag_room_before = static_cast<OrbisNpMatching2RoomId>(ctx->room_id);
        }
        request_payload_owner = std::make_shared<CallbackPayload>();
        ctx->request_payload_override = request_payload_owner.get();
        const std::string proto = ExtractProtoBytes(body);
        if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
            shadnet::CreateRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant ? BuildCreateJoinRoomPayloadA(*ctx, reply.details())
                                            : BuildCreateJoinRoomPayload(*ctx, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
            shadnet::JoinRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant ? BuildCreateJoinRoomPayloadA(*ctx, reply.details())
                                            : BuildCreateJoinRoomPayload(*ctx, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
            shadnet::LeaveRoomReply reply;
            if (reply.ParseFromString(proto)) {
                QueueMatching2DeadForRoomPeers(
                    *ctx, static_cast<OrbisNpMatching2RoomId>(reply.room_id()),
                    ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_MYSELF);
                request_data = BuildLeaveRoomPayload(*ctx, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
            shadnet::GetWorldInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = BuildGetWorldInfoListPayload(*ctx, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A) {
            shadnet::SearchRoomReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildSearchRoomPayloadA(*ctx, reply)
                                            : BuildSearchRoomPayload(*ctx, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildGetRoomDataExternalListPayloadA(*ctx, reply)
                                            : BuildGetRoomDataExternalListPayload(*ctx, reply);
            }
        } else if (pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST ||
                   pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomMemberDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant
                                   ? BuildGetRoomMemberDataExternalListPayloadA(*ctx, reply)
                                   : BuildGetRoomMemberDataExternalListPayload(*ctx, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST) {
            shadnet::GetUserInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildGetUserInfoListPayloadA(*ctx, reply)
                                            : BuildGetUserInfoListPayload(*ctx, reply);
            }
        }
        if (sanctuary_net_diag_enabled()) {
            if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A ||
                pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
                const bool creating =
                    pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                    pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A;
                u32 diag_room_id = 0;
                OrbisNpMatching2WorldId diag_world_id = 0;
                OrbisNpMatching2LobbyId diag_lobby_id = 0;
                bool owner = false;
                {
                    std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
                    diag_room_id = ctx->room_id;
                    const auto room_it = ctx->room_cache.find(diag_room_id);
                    if (room_it != ctx->room_cache.end()) {
                        owner = room_it->second.owner;
                        diag_world_id = room_it->second.world_id;
                        diag_lobby_id = room_it->second.lobby_id;
                    }
                }
                const std::string room_alias = sanctuary_net_diag_alias("room", diag_room_id);
                const std::string fields =
                    "\"room\":\"" + room_alias +
                    "\",\"world\":" + std::to_string(diag_world_id) +
                    ",\"lobby\":" + std::to_string(diag_lobby_id) +
                    ",\"owner\":" + (owner ? "true" : "false");
                sanctuary_net_diag_event("matching", creating ? "room_create" : "room_join",
                                         fields.c_str());
            } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
                const std::string room_alias =
                    sanctuary_net_diag_alias("room", diag_room_before);
                const std::string fields = "\"room\":\"" + room_alias + "\"";
                sanctuary_net_diag_event("matching", "room_leave", fields.c_str());
            }
        }
        ctx->request_payload_override = nullptr;
    }

    PendingEvent ev{};
    ev.type = PendingEvent::REQUEST_CB;
    ev.ctx_id = pr.ctx_id;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.req_id = pr.req_id;
    ev.req_event = pr.req_event;
    ev.error_code = error_code;
    ev.request_cb = pr.request_cb;
    ev.request_cb_arg = pr.request_cb_arg;
    ev.request_data = request_data;
    ev.request_payload_owner = std::move(request_payload_owner);
    ScheduleEvent(std::move(ev));

    if (error_code == 0 && (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A ||
                            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                            pr.req_event ==
                                ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A)) {
        u32 room_id = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            room_id = ctx->room_id;
        }
        // Enqueues one restart per member; it must not start a handshake here. This runs on the
        // ShadNet reader thread, and a start resolves the endpoint with RequestSignalingInfos,
        // whose reply only that same thread can read: inline it always timed out and cost every
        // join exactly +1.0 s (K17).
        StartMatching2SignalingForRoomPeers(*ctx, room_id);
    }
}

void AppendEventMemberBinAttrs(CallbackPayload& p, const MemberCache& mc) {
    p.member_bin_attrs.resize(mc.bins.size());
    p.bin_buffers.reserve(mc.bins.size());
    size_t i = 0;
    for (const auto& [attr_id, bin] : mc.bins) {
        p.bin_buffers.emplace_back(bin.data.begin(), bin.data.end());
        auto& buf = p.bin_buffers.back();
        auto& dst = p.member_bin_attrs[i++];
        dst = OrbisNpMatching2RoomMemberBinAttrInternal{};
        dst.lastUpdate.tick = bin.update_date;
        dst.binAttr.id = bin.id;
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
}

void BuildMemberUpdate(CallbackPayload& p, const OrbisNpMatching2RoomGroup* group,
                       const MemberCache& mc, OrbisNpMatching2EventCause cause, bool a_variant) {
    if (group) {
        p.room_groups.resize(1);
        p.room_groups[0] = *group;
    }

    AppendEventMemberBinAttrs(p, mc);

    if (a_variant) {
        p.event_member_a = std::make_unique<OrbisNpMatching2RoomMemberDataInternalA>();
        OrbisNpMatching2RoomMemberDataInternalA& m = *p.event_member_a;
        m = OrbisNpMatching2RoomMemberDataInternalA{};
        m.memberId = mc.member_id;
        m.teamId = mc.team_id;
        m.natType = mc.nat_type;
        m.flags = mc.flag_attr;
        m.joinDateTicks.tick = mc.join_date;
        m.user.accountId = mc.account_id;
        m.user.platform = mc.platform;
        m.onlineId = mc.np_id.handle;
        m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
        m.roomMemberInternalBinAttr =
            p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
        m.roomMemberInternalBinAttrs = p.member_bin_attrs.size();

        p.room_member_update_a = std::make_unique<OrbisNpMatching2RoomMemberUpdateA>();
        OrbisNpMatching2RoomMemberUpdateA& u = *p.room_member_update_a;
        u = OrbisNpMatching2RoomMemberUpdateA{};
        u.roomMemberDataInternal = p.event_member_a.get();
        u.eventCause = cause;
        p.room_event_data = p.room_member_update_a.get();
        return;
    }

    p.event_member = std::make_unique<OrbisNpMatching2RoomMemberDataInternal>();
    OrbisNpMatching2RoomMemberDataInternal& m = *p.event_member;
    m = OrbisNpMatching2RoomMemberDataInternal{};
    m.memberId = mc.member_id;
    m.teamId = mc.team_id;
    m.natType = mc.nat_type;
    m.flagAttr = mc.flag_attr;
    m.joinDate = mc.join_date;
    m.npId = mc.np_id;
    m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    m.roomMemberBinAttrInternal = p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
    m.roomMemberBinAttrInternalNum = p.member_bin_attrs.size();

    p.room_member_update = std::make_unique<OrbisNpMatching2RoomMemberUpdate>();
    OrbisNpMatching2RoomMemberUpdate& u = *p.room_member_update;
    u = OrbisNpMatching2RoomMemberUpdate{};
    u.roomMemberDataInternal = p.event_member.get();
    u.eventCause = cause;
    p.room_event_data = p.room_member_update.get();
}

void HandleRoomEvent(const ShadNet::NotifyRoomEvent& n) {
    ContextObject* ctx =
        ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }
    const auto event = static_cast<OrbisNpMatching2Event>(n.event);
    const auto cause = static_cast<OrbisNpMatching2EventCause>(n.event_cause);
    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.member_id);

    auto payload_owner = std::make_shared<CallbackPayload>();
    CallbackPayload& p = *payload_owner;

    switch (event) {
    case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED: {
        // The creator side of the symmetric exact-FP check. The member-joined notification carries
        // the joining player's advertised bits (MatchingRoomMemberData.compat_bits, already on the
        // wire), so a creator refuses a member whose arithmetic mode differs instead of trusting
        // the server to. The server applies the same equality at join (gvnet_server.cpp
        // CmdJoinRoom) - this closes "the creator checks only itself" when an older server does
        // not. A mismatch tears the room down before any game traffic: the same decision the
        // joiner reaches from its own Check() on the join reply.
        if (member_id && member_id != ctx->my_member_id) {
            const ShadNetCompat::Verdict peers = ShadNetCompat::PeersAgree(
                ShadNetCompat::Advertised(runtime_deterministic_fp() != 0),
                {n.member_compat_bits});
            if (!ShadNetCompat::Allowed(peers)) {
                const std::string why = ShadNetCompat::Message(peers);
                LOG_ERROR(Lib_NpMatching2, "Room refused: {}", why);
                std::printf("Online: %s\n", why.c_str());
                std::fflush(stdout);
                if (sanctuary_net_diag_enabled()) {
                    sanctuary_net_diag_event(
                        "matching", "compat_refused",
                        (std::string("\"reason\":\"") + why + "\"").c_str());
                }
                QueueMatching2DeadForRoomPeers(*ctx, room_id,
                                               static_cast<s32>(ShadNet::ErrorType::InvalidInput));
                return;
            }
        }
        MemberCache mc{};
        OrbisNpMatching2RoomGroup group{};
        bool have_group = false;
        bool is_self = false;
        u32 self_addr = 0;
        u16 self_port = 0;
        bool add_known = false;
        u32 known_addr = 0;
        u16 known_port = 0;
        bool published_endpoint = false;
        u32 published_addr = 0;
        u16 published_port = 0;
        {
            // The handshake worker iterates room_cache.members and peers: publish the new member
            // under the context lock, keep a copy for the payload, and touch the transport after.
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            auto room_it = ctx->room_cache.find(room_id);
            if (room_it == ctx->room_cache.end()) {
                return;
            }
            mc = MemberCache{};
            mc.member_id = member_id;
            mc.team_id = static_cast<OrbisNpMatching2TeamId>(n.member_team_id);
            mc.nat_type = static_cast<OrbisNpMatching2NatType>(n.member_nat_type);
            mc.flag_attr = n.member_flag_attr;
            mc.group_id = static_cast<OrbisNpMatching2RoomGroupId>(n.member_group_id);
            mc.join_date = n.member_join_date;
            mc.addr = IpStringToAddr(n.member_addr);
            mc.port = Libraries::Net::sceNetHtons(static_cast<u16>(n.member_port));
            mc.endpoint_seen_ms = Matching2NowMs();
            SetNpId(mc.np_id, n.member_npid);
            mc.account_id = static_cast<Libraries::Np::OrbisNpAccountId>(n.member_account_id);
            mc.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.member_platform);
            if (member_id == ctx->my_member_id) {
                // Only remember our own endpoint when the server actually published one: (0,0)
                // would make the self-check redirect and the "is this destination me" test
                // addressless.
                is_self = mc.addr != 0 && mc.port != 0;
                self_addr = mc.addr;
                self_port = mc.port;
                // Feeds the worker's "our UDP endpoint is not registered" report (issue: a
                // member published with port 0 is undiallable and used to fail silently).
                ctx->self_endpoint_published = is_self;
            }
            for (const auto& a : n.member_bin_attrs) {
                MemberBinCache& b = mc.bins[a.attr_id];
                b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
                b.data = a.data;
            }
            room_it->second.members[member_id] = mc;

            // A member notification repeats for every join and re-join. An endpoint learned from
            // that member's own Offer/Accept in *this* room (a symmetric-NAT source port) must
            // survive the server's older copy; only an unlearned peer takes the server's
            // endpoint. A cached endpoint stamped with another room belongs to a peer session
            // that is over and is dropped. Writing a server endpoint with port 0 is never useful.
            PeerInfo& peer = ctx->peers[member_id];
            published_endpoint = AdoptServerPeerEndpoint(peer, room_id, mc.addr, mc.port);
            if (published_endpoint) {
                published_addr = mc.addr;
                published_port = mc.port;
            }
            peer.member_id = member_id;
            SetNpOnlineId(peer.online_id, n.member_npid);
            if (member_id != ctx->my_member_id) {
                add_known = mc.addr != 0 && mc.port != 0;
                known_addr = mc.addr;
                known_port = mc.port;
            }
            if (mc.group_id != 0) {
                const auto grp_it = room_it->second.groups.find(mc.group_id);
                if (grp_it != room_it->second.groups.end()) {
                    group = grp_it->second;
                    have_group = true;
                }
            }
        }
        if (is_self) {
            Libraries::Net::SetP2PSelfEndpoint(self_addr, self_port);
        }
        if (add_known) {
            Libraries::Net::P2PAddKnownPeerEndpoint(known_addr, known_port);
            Libraries::Net::P2PAddProbeMember(known_addr, known_port);
        }

        if (sanctuary_net_diag_enabled()) {
            const std::string room_alias = sanctuary_net_diag_alias("room", room_id);
            const std::string member_alias = sanctuary_net_diag_alias("member", member_id);
            const std::string fields =
                "\"room\":\"" + room_alias + "\",\"member\":\"" + member_alias + "\"";
            sanctuary_net_diag_event("matching", "room_member_join", fields.c_str());
            if (published_endpoint) {
                const std::string endpoint_fields =
                    "\"member\":\"" + member_alias +
                    "\",\"source\":\"join\",\"known\":true,\"port\":" +
                    std::to_string(Libraries::Net::sceNetNtohs(published_port));
                sanctuary_net_diag_peer_event("signaling", "endpoint_published",
                                              published_addr, published_port,
                                              endpoint_fields.c_str());
            }
        }

        BuildMemberUpdate(p, have_group ? &group : nullptr, mc, cause, ctx->a_variant);
        break;
    }
    case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT: {
        MemberCache mc{};
        OrbisNpMatching2RoomGroup group{};
        bool have_group = false;
        u32 dead_addr = 0;
        u16 dead_port = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            auto room_it = ctx->room_cache.find(room_id);
            if (room_it == ctx->room_cache.end()) {
                return;
            }
            auto mem_it = room_it->second.members.find(member_id);
            if (mem_it == room_it->second.members.end()) {
                return;
            }
            mc = mem_it->second;
            dead_addr = mc.addr;
            dead_port = mc.port;
            if (mc.group_id != 0) {
                const auto grp_it = room_it->second.groups.find(mc.group_id);
                if (grp_it != room_it->second.groups.end()) {
                    group = grp_it->second;
                    have_group = true;
                }
            }
            room_it->second.members.erase(mem_it);
            ctx->peers.erase(member_id);
            // Drop relay rules/grants that named the departed member. A rule is keyed by its
            // destination, so a departing *relay* is removed by the relay field; leaving it
            // would keep pointing traffic at a member that is no longer in the room.
            for (auto it = ctx->relay_rules.begin(); it != ctx->relay_rules.end();) {
                it = (it->first == member_id || it->second.relay_member == member_id)
                         ? ctx->relay_rules.erase(it)
                         : std::next(it);
            }
            for (auto it = ctx->relay_grants.begin(); it != ctx->relay_grants.end();) {
                it = (it->second.src_member == member_id || it->second.dst_member == member_id ||
                      it->second.relay_member == member_id)
                         ? ctx->relay_grants.erase(it)
                         : std::next(it);
            }
            if (room_it->second.signaling_main_member == member_id) {
                // The server promotes the lowest remaining member id; mirror it so relay
                // assignments keep a valid authority after the host leaves.
                room_it->second.signaling_main_member =
                    room_it->second.members.empty()
                        ? 0
                        : static_cast<OrbisNpMatching2RoomMemberId>(
                              room_it->second.members.begin()->first);
            }
        }
        if (sanctuary_net_diag_enabled()) {
            const std::string room_alias = sanctuary_net_diag_alias("room", room_id);
            const std::string member_alias = sanctuary_net_diag_alias("member", member_id);
            const std::string fields =
                "\"room\":\"" + room_alias + "\",\"member\":\"" + member_alias + "\"";
            sanctuary_net_diag_event("matching", "room_member_leave", fields.c_str());
        }
        BuildMemberUpdate(p, have_group ? &group : nullptr, mc, cause, ctx->a_variant);
        QueueMatching2SignalingEvent(*ctx, room_id, member_id,
                                     ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD,
                                     ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_PEER);
        Libraries::Net::P2PClearPeerEndpoint(dead_addr, dead_port);
        break;
    }
    case ORBIS_NP_MATCHING2_ROOM_EVENT_KICKEDOUT: {
        p.room_update = std::make_unique<OrbisNpMatching2RoomUpdate>();
        OrbisNpMatching2RoomUpdate& u = *p.room_update;
        u = OrbisNpMatching2RoomUpdate{};
        u.eventCause = cause;
        u.errorCode = n.error_code;
        p.room_event_data = p.room_update.get();
        break;
    }
    case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL: {
        // The matching server pushes the member's live UDP binding when it appears or changes
        // (first STUN ping after a join, or a NAT rebinding). Without this a member that joined
        // with port 0 stayed unreachable for everyone until it rejoined, and a peer kept dialling
        // an endpoint that no longer existed.
        MemberCache mc{};
        OrbisNpMatching2RoomGroup group{};
        bool have_group = false;
        bool endpoint_changed = false;
        bool restart_handshake = false;
        u32 restart_ctx_id = 0;
        u32 old_addr = 0;
        u16 old_port = 0;
        u32 published_addr = 0;
        u16 published_port = 0;
        u32 new_addr = 0;
        u16 new_port = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
            auto room_it = ctx->room_cache.find(room_id);
            if (room_it == ctx->room_cache.end()) {
                return;
            }
            auto mem_it = room_it->second.members.find(member_id);
            if (mem_it == room_it->second.members.end()) {
                return;
            }
            mc = mem_it->second;
            // The endpoint the room published before this update (what a game that saw the member
            // data may still be dialling). `mc` is overwritten below, so capture it here.
            published_addr = mc.addr;
            published_port = mc.port;
            const u32 addr = IpStringToAddr(n.member_addr);
            const u16 port = Libraries::Net::sceNetHtons(static_cast<u16>(n.member_port));
            if (P2PHandshakePolicy::UsableEndpoint(addr, port)) {
                new_addr = addr;
                new_port = port;
                mc.addr = addr;
                mc.port = port;
                mc.endpoint_seen_ms = Matching2NowMs();
                mem_it->second.addr = addr;
                mem_it->second.port = port;
                mem_it->second.endpoint_seen_ms = Matching2NowMs();
                if (member_id != ctx->my_member_id) {
                    PeerInfo& peer = ctx->peers[member_id];
                    // An active direct link has proved its endpoint with traffic; a server copy
                    // does not replace it. For every other peer the pushed binding is the current
                    // one, and any previously learned endpoint is abandoned.
                    if (peer.status != kMatching2ConnActive) {
                        old_addr = peer.addr;
                        old_port = peer.port;
                        // A pushed binding supersedes any learned endpoint for a peer that is not
                        // active: it is the authoritative current mapping.
                        peer.endpoint_learned = false;
                        endpoint_changed = AdoptServerPeerEndpoint(peer, room_id, addr, port);
                        peer.standard_port_tried = false;
                        if (endpoint_changed) {
                            const std::int64_t now_ms = Matching2NowMs();
                            if (P2PHandshakePolicy::ShouldQueueHandshakeRestart(
                                    now_ms, peer.last_restart_ms)) {
                                peer.last_restart_ms = now_ms;
                                restart_handshake = true;
                                restart_ctx_id = ctx->ctx_id;
                            }
                        }
                    }
                }
            }
            if (mc.group_id != 0) {
                const auto grp_it = room_it->second.groups.find(mc.group_id);
                if (grp_it != room_it->second.groups.end()) {
                    group = grp_it->second;
                    have_group = true;
                }
            }
        }
        if (endpoint_changed) {
            if (sanctuary_net_diag_enabled()) {
                const std::string member_alias = sanctuary_net_diag_alias("member", member_id);
                const std::string fields =
                    "\"member\":\"" + member_alias +
                    "\",\"source\":\"server_update\",\"old_known\":" +
                    (P2PHandshakePolicy::UsableEndpoint(old_addr, old_port) ? "true" : "false") +
                    ",\"old_port\":" +
                    std::to_string(
                        P2PHandshakePolicy::UsableEndpoint(old_addr, old_port)
                            ? Libraries::Net::sceNetNtohs(old_port)
                            : 0) +
                    ",\"port\":" + std::to_string(Libraries::Net::sceNetNtohs(new_port));
                sanctuary_net_diag_peer_event("signaling", "endpoint_updated", new_addr,
                                              new_port, fields.c_str());
            }
            // A game that already cached an old endpoint keeps sending to it. Redirect both
            // keys it may hold -- the observed (learned) endpoint and the previously advertised
            // room endpoint -- to the live one, exactly like a symmetric-NAT learned endpoint.
            // The rewrite table bounds the entries and the transport still requires the same
            // source IP.
            P2PHandshakePolicy::PeerRedirectKey redirect_keys[2];
            const int redirect_count = P2PHandshakePolicy::PeerRedirectKeys(
                old_addr, old_port, published_addr, published_port, new_addr, new_port,
                redirect_keys);
            for (int i = 0; i < redirect_count; ++i) {
                Net::P2PLearnPeerEndpoint(redirect_keys[i].addr, redirect_keys[i].port, new_addr,
                                          new_port);
            }
            Net::P2PAddKnownPeerEndpoint(new_addr, new_port);
            // The probe keeps one identity per member: adding the redirected endpoint retires
            // the old one, so a later leave (which names the new endpoint) removes it.
            Net::P2PAddProbeMember(new_addr, new_port);
            if (restart_handshake) {
                // Never block the ShadNet notification thread on RequestSignalingInfos: the
                // handshake worker drains this queue and may take up to the 5 s server timeout.
                QueueMatching2PeerHandshakeRestart(restart_ctx_id, room_id, member_id);
            }
        }
        BuildMemberUpdate(p, have_group ? &group : nullptr, mc, cause, ctx->a_variant);
        break;
    }
    case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL: {
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        auto room_it = ctx->room_cache.find(room_id);
        if (room_it == ctx->room_cache.end()) {
            return;
        }
        RoomCache& rc = room_it->second;
        const auto prev_flags = static_cast<OrbisNpMatching2FlagAttr>(rc.flags);
        const auto prev_passwd_slot_mask = rc.passwd_slot_mask;
        rc.flags = n.flags;
        if (n.has_passwd_mask) {
            rc.passwd_slot_mask = n.passwd_slot_mask;
        }

        std::vector<OrbisNpMatching2RoomBinAttrInternal> changed_attrs;
        changed_attrs.reserve(n.bin_attrs.size());
        for (const auto& a : n.bin_attrs) {
            rc.bin_buffers.emplace_back(a.data.begin(), a.data.end());
            auto& buf = rc.bin_buffers.back();

            OrbisNpMatching2RoomBinAttrInternal updated{};
            updated.binAttr.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
            updated.binAttr.data = buf.empty() ? nullptr : buf.data();
            updated.binAttr.dataSize = buf.size();
            updated.lastUpdate.tick = a.update_date;
            updated.memberId = static_cast<OrbisNpMatching2RoomMemberId>(a.update_member_id);

            bool replaced = false;
            for (auto& existing : rc.bin_attrs_internal) {
                if (existing.binAttr.id == updated.binAttr.id) {
                    existing = updated;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                rc.bin_attrs_internal.push_back(updated);
            }
            changed_attrs.push_back(updated);
        }

        p.room_groups.reserve(rc.groups.size());
        for (const auto& [gid, group] : rc.groups) {
            p.room_groups.push_back(group);
        }
        p.room_group_ptrs.reserve(p.room_groups.size());
        for (auto& group : p.room_groups) {
            p.room_group_ptrs.push_back(&group);
        }

        p.room_bin_attrs.resize(changed_attrs.size());
        p.bin_buffers.clear();
        p.bin_buffers.reserve(changed_attrs.size());
        for (size_t i = 0; i < changed_attrs.size(); ++i) {
            const auto& src = changed_attrs[i];
            const auto* data = static_cast<const u8*>(src.binAttr.data);
            if (data && src.binAttr.dataSize > 0) {
                p.bin_buffers.emplace_back(data, data + src.binAttr.dataSize);
            } else {
                p.bin_buffers.emplace_back();
            }
            auto& buf = p.bin_buffers.back();
            auto& dst = p.room_bin_attrs[i];
            dst = OrbisNpMatching2RoomBinAttrInternal{};
            dst.lastUpdate = src.lastUpdate;
            dst.memberId = src.memberId;
            dst.binAttr.id = src.binAttr.id;
            dst.binAttr.data = buf.empty() ? nullptr : buf.data();
            dst.binAttr.dataSize = buf.size();
        }
        p.room_bin_attr_ptrs.reserve(p.room_bin_attrs.size());
        for (auto& attr : p.room_bin_attrs) {
            p.room_bin_attr_ptrs.push_back(&attr);
        }

        p.room_data = std::make_unique<OrbisNpMatching2RoomDataInternal>();
        auto& room = *p.room_data;
        room = {};
        room.publicSlots = rc.public_slots;
        room.privateSlots = rc.private_slots;
        room.openPublicSlots = rc.open_public_slots;
        room.openPrivateSlots = rc.open_private_slots;
        room.maxSlot = rc.max_slot;
        room.serverId = rc.server_id;
        room.worldId = rc.world_id;
        room.lobbyId = rc.lobby_id;
        room.roomId = rc.room_id;
        room.passwdSlotMask = rc.passwd_slot_mask;
        room.joinedSlotMask = rc.joined_slot_mask;
        room.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
        room.roomGroups = p.room_groups.size();
        room.flags = rc.flags;
        room.internalBinAttr = p.room_bin_attrs.empty() ? nullptr : p.room_bin_attrs.data();
        room.internalBinAttrs = p.room_bin_attrs.size();

        p.event_chg_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(
            static_cast<OrbisNpMatching2FlagAttr>(rc.flags));
        p.event_prev_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(prev_flags);
        p.event_chg_passwd_slot_mask =
            std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(rc.passwd_slot_mask);
        p.event_prev_passwd_slot_mask =
            std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(prev_passwd_slot_mask);

        p.room_data_internal_update = std::make_unique<OrbisNpMatching2RoomDataInternalUpdate>();
        auto& u = *p.room_data_internal_update;
        u = {};
        u.chgRoomDataInternal = p.room_data.get();
        u.chgFlagAttr = p.event_chg_flag_attr.get();
        u.prevFlagAttr = p.event_prev_flag_attr.get();
        u.chgRoomPasswordSlotMask = p.event_chg_passwd_slot_mask.get();
        u.prevRoomPasswordSlotMask = p.event_prev_passwd_slot_mask.get();
        u.chgRoomGroup = p.room_group_ptrs.empty() ? nullptr : p.room_group_ptrs.data();
        u.chgRoomGroupNum = p.room_group_ptrs.size();
        u.chgRoomBinAttrInternal =
            p.room_bin_attr_ptrs.empty() ? nullptr : p.room_bin_attr_ptrs.data();
        u.chgRoomBinAttrInternalNum = p.room_bin_attr_ptrs.size();
        p.room_event_data = p.room_data_internal_update.get();
        break;
    }
    default:
        LOG_WARNING(Lib_NpMatching2, "unhandled room event {:#x}", n.event);
        return;
    }

    LOG_DEBUG(Lib_NpMatching2, "RoomEvent ctx={} room={} event={:#x} cause={}", n.ctx_id, n.room_id,
              n.event, n.event_cause);

    OrbisNpMatching2Event fired_event = event;
    if (ctx->a_variant) {
        switch (event) {
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL_A;
            break;
        default:
            break;
        }
    }

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_EVENT_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.room_event = fired_event;
    ev.room_event_data = p.room_event_data;
    ev.request_payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));

    if (event == ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED) {
        // Queue for the handshake worker: this callback runs on the ShadNet reader thread, so a
        // blocking endpoint resolve here could never receive its own reply (K17, same as the
        // room-entry queue above).
        QueueMatching2PeerHandshakeRestart(ctx->ctx_id, room_id, member_id);
    }
}

void HandleRoomMessage(const ShadNet::NotifyRoomMessage& n) {
    ContextObject* ctx =
        ContextManager::Instance().Get(static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }

    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto src_member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.src_member_id);
    const MemberCache* src_member = nullptr;
    MemberCache src_snapshot{};
    {
        std::lock_guard<std::recursive_mutex> lock(ctx->mutex);
        const auto room_it = ctx->room_cache.find(room_id);
        if (room_it != ctx->room_cache.end()) {
            const auto member_it = room_it->second.members.find(src_member_id);
            if (member_it != room_it->second.members.end()) {
                src_snapshot = member_it->second;
                src_member = &src_snapshot;
            }
        }
    }

    MemberCache fallback_src{};
    if (!src_member) {
        fallback_src.member_id = src_member_id;
        SetNpId(fallback_src.np_id, n.src_npid);
        fallback_src.account_id = static_cast<Libraries::Np::OrbisNpAccountId>(n.src_account_id);
        fallback_src.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.src_platform);
        src_member = &fallback_src;
    }

    std::vector<OrbisNpMatching2RoomMemberId> dst_members;
    dst_members.reserve(n.dst_member_ids.size());
    for (const u32 member_id : n.dst_member_ids) {
        dst_members.push_back(static_cast<OrbisNpMatching2RoomMemberId>(member_id));
    }

    auto payload_owner = std::make_shared<CallbackPayload>();
    void* data = BuildRoomMessagePayload(*payload_owner, ctx->a_variant,
                                         static_cast<OrbisNpMatching2CastType>(n.cast_type),
                                         dst_members, src_member, n.msg);

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_MESSAGE_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.src_member_id = src_member_id;
    ev.msg_event = ctx->a_variant ? ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE_A
                                  : ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE;
    ev.message_data = data;
    ev.request_payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));
}

} // namespace

void OnMatchingReply(ShadNet::CommandType cmd, u64 pkt_id, ShadNet::ErrorType error,
                     const std::vector<u8>& body) {
    if (cmd == ShadNet::CommandType::RequestSignalingInfos) {
        std::lock_guard lock(g_mm.sig_mutex);
        if (g_mm.sig_waiters.erase(pkt_id) == 0) {
            // The caller already gave up (timed out). Keeping the reply would leak one map entry
            // per abandoned request for the rest of the session (review n5-1).
            LOG_DEBUG(Lib_NpMatching2, "dropping late signaling reply pkt_id={}", pkt_id);
            return;
        }
        g_mm.sig_replies[pkt_id] = {error, body};
        g_mm.sig_cv.notify_all();
        return;
    }

    PendingRequest pr;
    {
        std::lock_guard lock(g_mm.pending_mutex);
        if (g_mm.cancelled.erase(pkt_id)) {
            // The request was rolled back/cancelled but the packet had already reached the
            // sender, so a late reply is expected. Do not dispatch it to the game.
            LOG_DEBUG(Lib_NpMatching2, "late reply for cancelled pkt_id={} cmd={}", pkt_id,
                      static_cast<u16>(cmd));
            return;
        }
        auto it = g_mm.pending.find(pkt_id);
        if (it == g_mm.pending.end()) {
            LOG_WARNING(Lib_NpMatching2, "reply pkt_id={} cmd={} has no pending entry (have {})",
                        pkt_id, static_cast<u16>(cmd), g_mm.pending.size());
            return;
        }
        pr = it->second;
        g_mm.pending.erase(it);
    }
    LOG_DEBUG(Lib_NpMatching2, "reply pkt_id={} cmd={} -> ctx={} reqId={} event={:#x}", pkt_id,
              static_cast<u16>(cmd), pr.ctx_id, pr.req_id, static_cast<u16>(pr.req_event));
    DispatchRequestComplete(pr, error, body);
}

// Reads the live token each ping: the server delivers it as a notification after the login
// reply, which can arrive after this session installed its transport hooks.
u64 MmSessionToken() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.client ? g_mm.client->UdpToken() : 0;
}

void SetMmShadNetClient(std::shared_ptr<ShadNet::ShadNetClient> client,
                        std::string_view server_host, u16 tcp_port) {
    std::lock_guard lifecycle(g_mm.lifecycle_mutex);
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;
    {
        std::lock_guard lock(g_mm.mutex);
        g_mm.client = client;
        g_mm.matching2_enabled = client ? client->IsMatching2Enabled() : false;
        matching2_enabled = g_mm.matching2_enabled;
        g_mm.server_addr = client ? client->GetAddrServer() : 0;
        if (g_mm.server_addr == 0) {
            g_mm.server_addr = IpStringToAddr(server_host);
        }
        g_mm.server_udp_port =
            matching2_enabled ? Libraries::Net::sceNetHtons(static_cast<u16>(tcp_port + 1)) : 0;
        server_addr = g_mm.server_addr;
        server_udp_port = g_mm.server_udp_port;
    }
    LOG_INFO(Lib_NpMatching2, "ShadNet features: matching2_enabled={}", matching2_enabled);
    if (matching2_enabled) {
        // The token-bearing ping path is now wired. Future logins may advertise capability; the
        // current login already did, or will fall back through DeclareUdpLegacy.
        ShadNet::ShadNetClient::SetUdpTokenPathWired(true);
    }
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(matching2_enabled);

    if (!client) {
        NpSignaling::Stubs::SetTransportHooks({});
        Net::P2PSetRelayDeliveredHook(nullptr);
        NpSignaling::Stubs::SetPeerResolver(nullptr);
        NpSignaling::Stubs::SetKnownPeerLookup(nullptr);
        NpSignaling::Stubs::SetMatching2Enabled(false);
        NpSignaling::Stubs::SetMmServerEndpoint(0, 0);
        StopMatching2HandshakeThread();
        return;
    }

    NpSignaling::Stubs::SetTransportHooks({
        .signaling_send = Net::P2PSignalingSendTo,
        .signaling_recv = Net::P2PSignalingRecvFrom,
        .control_send = Net::P2PControlSendTo,
        .control_recv = Net::P2PControlRecvFrom,
        .transport_ready = Net::P2PTransportIsReady,
        .configured_port = Net::GetP2PConfiguredPort,
        .advertised_addr = Net::GetP2PAdvertisedAddr,
        .ensure_transport = Net::EnsureP2PTransport,
        .session_token = MmSessionToken,
    });
    Net::P2PSetRelayDeliveredHook(matching2_enabled ? ConfirmMatching2EndpointTraffic : nullptr);
    NpSignaling::Stubs::SetPeerResolver(matching2_enabled ? RequestSignalingInfos : nullptr);
    NpSignaling::Stubs::SetKnownPeerLookup(matching2_enabled ? LookupKnownPeerAddr : nullptr);
    NpSignaling::Stubs::SetMatching2Enabled(matching2_enabled);
    NpSignaling::Stubs::SetMmServerEndpoint(server_addr, server_udp_port);
    if (matching2_enabled) {
        StartMatching2HandshakeThread();
    } else {
        StopMatching2HandshakeThread();
    }
    client->onRoomEvent = [](const ShadNet::NotifyRoomEvent& n) { HandleRoomEvent(n); };
    client->onRoomMessage = [](const ShadNet::NotifyRoomMessage& n) { HandleRoomMessage(n); };
}

void ClearMmShadNetClient(const std::shared_ptr<ShadNet::ShadNetClient>& expected) {
    std::lock_guard lifecycle(g_mm.lifecycle_mutex);
    // SetMm is serialized by lifecycle_mutex, so this comparison cannot race a newer session.
    {
        std::lock_guard lock(g_mm.mutex);
        if (!MmOwnerStillCurrent(g_mm.client, expected)) {
            LOG_DEBUG(Lib_NpMatching2,
                      "ClearMmShadNetClient: a newer session already owns matching2; keeping it");
            return;
        }
    }

    std::shared_ptr<ShadNet::ShadNetClient> old_client;
    {
        std::lock_guard lock(g_mm.mutex);
        old_client = std::move(g_mm.client);
        g_mm.server_addr = 0;
        g_mm.server_udp_port = 0;
        g_mm.matching2_enabled = false;
    }
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(false);
    if (old_client) {
        old_client->onRoomEvent = nullptr;
        old_client->onRoomMessage = nullptr;
    }
    NpSignaling::Stubs::SetTransportHooks({});
    Net::P2PSetRelayDeliveredHook(nullptr);
    NpSignaling::Stubs::SetPeerResolver(nullptr);
    NpSignaling::Stubs::SetKnownPeerLookup(nullptr);
    NpSignaling::Stubs::SetMatching2Enabled(false);
    NpSignaling::Stubs::SetMmServerEndpoint(0, 0);
    StopMatching2HandshakeThread();
    {
        std::lock_guard lock(g_mm.pending_mutex);
        g_mm.pending.clear();
        g_mm.cancelled.clear();
    }
    {
        std::lock_guard lock(g_mm.sig_mutex);
        g_mm.sig_replies.clear();
        g_mm.sig_waiters.clear();
    }
    g_mm.sig_cv.notify_all();
}

bool IsMmClientRunning() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.client && g_mm.client->IsAuthenticated();
}

void MmContextStart(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStartRequest req;
    req.set_ctx_id(ctx_id);
    MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED, MmCommand::ContextStart,
                    MakeProtoPayload(req));
    if (ContextObject* ctx = ContextManager::Instance().Get(ctx_id)) {
        SendMatching2StunPing(*ctx);
    }
}

s32 MmContextStop(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStopRequest req;
    req.set_ctx_id(ctx_id);
    return MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED,
                           MmCommand::ContextStop, MakeProtoPayload(req));
}

s32 MmSubmitRequest(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                    OrbisNpMatching2Event req_event, MmCommand cmd, const std::vector<u8>& payload,
                    bool a_variant) {
    std::shared_ptr<ShadNet::ShadNetClient> client;
    {
        std::lock_guard lock(g_mm.mutex);
        client = g_mm.client;
    }
    if (!client || !client->IsAuthenticated()) {
        // Normal during a reconnect: the title keeps submitting while the session is being
        // replaced. One line per second (not one per request; 2026-12-09 logged 83/s during a
        // single reconnect).
        static std::mutex not_connected_mutex;
        static Libraries::Np::RetryPolicy::ReportWindow window;
        Libraries::Np::RetryPolicy::ReportDecision decision;
        {
            std::lock_guard lock(not_connected_mutex);
            decision = Libraries::Np::RetryPolicy::Note(window, Matching2NowMs());
        }
        if (decision.report) {
            LOG_INFO(Lib_NpMatching2,
                     "MmSubmitRequest({}): no shadNet session (reconnecting?); {} request(s) "
                     "refused",
                     static_cast<u16>(cmd), decision.count);
        }
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }

    ContextObject* ctx = ContextManager::Instance().Get(ctx_id);
    if (!ctx) {
        LOG_ERROR(Lib_NpMatching2, "MmSubmitRequest({}): invalid ctx={}", static_cast<u16>(cmd),
                  ctx_id);
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }
    const RequestCallbackInfo request_cb = ConsumeRequestCallback(ctx);
    if (IsMatching2BackendDisabled() && !IsContextLifecycleEvent(req_event)) {
        LOG_INFO(Lib_NpMatching2,
                 "MmSubmitRequest: matching2 backend disabled; failing ctx={} reqId={} "
                 "event={:#x} cmd={}",
                 ctx_id, req_id, static_cast<u16>(req_event), static_cast<u16>(cmd));

        s32 error_code = ORBIS_NP_MATCHING2_ERROR_SERVER_NOT_AVAILABLE;
        void* request_data = nullptr;
        std::shared_ptr<CallbackPayload> request_payload_owner;
        if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
            // The backend is unavailable: report the upstream service error, never a successful
            // one-world list. The callback receives a correctly sized, zeroed response
            // (world=null, worldNum=0) so the game displays the failure instead of indexing a
            // short list as if it were ten worlds.
            LOG_INFO(Lib_NpMatching2, "MmSubmitRequest: matching2 backend disabled; returning "
                                      "SERVER_NOT_AVAILABLE with an empty world list");
            request_payload_owner = std::make_shared<CallbackPayload>();
            ctx->request_payload_override = request_payload_owner.get();
            request_data = BuildEmptyWorldInfoListPayload(*ctx);
            ctx->request_payload_override = nullptr;
        }

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = error_code;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = request_data;
        ev.request_payload_owner = std::move(request_payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }

    LOG_INFO(Lib_NpMatching2,
             "MmSubmitRequest: ctx={} reqId={} event={:#x} cmd={} aVariant={} callback={:#x} "
             "arg={}",
             ctx_id, req_id, static_cast<u16>(req_event), static_cast<u16>(cmd), a_variant,
             reinterpret_cast<std::uintptr_t>(request_cb.callback), fmt::ptr(request_cb.arg));

    /* Register the request before the packet can be seen by the reply thread. A loopback server
     * can answer between SubmitRequest() returning and the old code's pending insertion; the
     * reply then found an empty table, was dropped, and the game waited forever. */
    const u64 pkt_id = client->ReservePacketId();
    PendingRequest request{ctx_id,        req_id,       req_event, a_variant,
                           request_cb.callback, request_cb.arg};
    request.server_min_compat = client->GetServerMinCompat();
    const bool queued = Detail::SubmitRegistered(
        g_mm.pending, g_mm.pending_mutex, pkt_id, request, [&](u64 id) {
            return client->SubmitRequestWithId(static_cast<ShadNet::CommandType>(cmd), id, payload);
        });
    if (!queued) {
        /* Send failed before the request became visible: remove the registration and keep a
         * bounded tombstone so a late reply (if the packet did leave) is not treated as an
         * unknown id. */
        Detail::CancelPending(g_mm.cancelled, g_mm.pending, g_mm.pending_mutex, pkt_id);
        LOG_ERROR(Lib_NpMatching2,
                  "MmSubmitRequest: send failed; cancelled ctx={} reqId={} pkt_id={} cmd={}",
                  ctx_id, req_id, pkt_id, static_cast<u16>(cmd));
        return ORBIS_NP_MATCHING2_ERROR_SERVER_NOT_AVAILABLE;
    }
    LOG_DEBUG(Lib_NpMatching2, "submit cmd={} pkt_id={} ctx={} reqId={}", static_cast<u16>(cmd),
              pkt_id, ctx_id, req_id);
    return ORBIS_OK;
}

s32 MmCreateJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                     const OrbisNpMatching2CreateJoinRoomRequest& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_online_ids(OnlineIdToString(request.allowedUser[i]));
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        AppendBinAttr(req.add_internal_bin_attrs(), request.internalBinAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        AppendBinAttr(req.add_external_search_bin_attrs(), request.externalSearchBinAttr[i]);
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        AppendBinAttr(req.add_external_bin_attrs(), request.externalBinAttr[i]);
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM,
                           MmCommand::CreateRoom, MakeProtoPayload(req));
}

s32 MmCreateJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2CreateJoinRoomRequestA& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_account_ids(request.allowedUser[i]);
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        AppendBinAttr(req.add_internal_bin_attrs(), request.internalBinAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        AppendBinAttr(req.add_external_search_bin_attrs(), request.externalSearchBinAttr[i]);
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        AppendBinAttr(req.add_external_bin_attrs(), request.externalBinAttr[i]);
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A,
                           MmCommand::CreateRoom, MakeProtoPayload(req), true);
}

s32 MmJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
               const OrbisNpMatching2JoinRoomRequest& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM,
                           MmCommand::JoinRoom, MakeProtoPayload(req));
}

s32 MmJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2JoinRoomRequestA& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A,
                           MmCommand::JoinRoom, MakeProtoPayload(req), true);
}

s32 MmLeaveRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2LeaveRoomRequest& request) {
    shadnet::LeaveRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM,
                           MmCommand::LeaveRoom, MakeProtoPayload(req));
}

s32 MmGetWorldInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                       const OrbisNpMatching2GetWorldInfoListRequest& request) {
    shadnet::GetWorldInfoListRequest req;
    req.set_server_id(request.serverId);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST,
                           MmCommand::GetWorldInfoList, MakeProtoPayload(req));
}

s32 MmSearchRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                 const OrbisNpMatching2SearchRoomRequest& request, bool a_variant) {
    shadnet::SearchRoomRequest req;
    req.set_world_id(request.worldId);
    req.set_lobby_id(request.lobbyId);
    req.set_range_filter_start(request.rangeFilter.start);
    req.set_range_filter_max(request.rangeFilter.max);
    req.set_flag_filter(request.flags1);
    req.set_flag_attr(request.flags2);
    LOG_DEBUG(Lib_NpMatching2,
              "search world={} lobby={} range={}+{} flags={:#x}/{:#x} intN={} binN={} attrN={}",
              request.worldId, request.lobbyId, request.rangeFilter.start, request.rangeFilter.max,
              request.flags1, request.flags2, request.intFilters, request.binFilters,
              request.attrs);
    for (u64 i = 0; i < request.intFilters; ++i) {
        const auto& f = request.intFilter[i];
        LOG_DEBUG(Lib_NpMatching2, "  intFilter[{}] op={} id={:#x} num={}", i, f.searchOperator,
                  f.attr.id, f.attr.num);
        auto* dst = req.add_int_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        dst->set_attr_value(f.attr.num);
    }
    for (u64 i = 0; i < request.binFilters; ++i) {
        const auto& f = request.binFilter[i];
        auto* dst = req.add_bin_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        if (f.attr.data && f.attr.dataSize > 0) {
            dst->set_data(f.attr.data, f.attr.dataSize);
        }
    }
    for (u64 i = 0; i < request.attrs; ++i) {
        req.add_attr_ids(request.attr[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A
                                     : ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM,
                           MmCommand::SearchRoom, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomDataExternalList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                              const OrbisNpMatching2GetRoomDataExternalListRequest& request,
                              bool a_variant) {
    shadnet::GetRoomDataExternalListRequest req;
    for (u64 i = 0; i < request.roomIdNum; ++i) {
        req.add_room_ids(request.roomId[i]);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    LOG_DEBUG(Lib_NpMatching2, "getRoomDataExternalList roomN={} attrN={}", request.roomIdNum,
              request.attrIdNum);
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant
                               ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A
                               : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST,
                           MmCommand::GetRoomDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomMemberDataExternalList(
    OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
    const OrbisNpMatching2GetRoomMemberDataExternalListRequest& request, bool a_variant) {
    shadnet::GetRoomMemberDataExternalListRequest req;
    req.set_room_id(request.roomId);
    LOG_DEBUG(Lib_NpMatching2, "getRoomMemberDataExternalList room={}", request.roomId);
    return MmSubmitRequest(
        ctx_id, req_id,
        a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A
                  : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST,
        MmCommand::GetRoomMemberDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetUserInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2GetUserInfoListRequest& request, bool a_variant) {
    shadnet::GetUserInfoListRequest req;
    for (u64 i = 0; i < request.npIdNum; ++i) {
        req.add_npids(request.npId[i].handle.data);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    req.set_option(request.option);
    LOG_DEBUG(Lib_NpMatching2, "getUserInfoList npN={} attrN={}", request.npIdNum,
              request.attrIdNum);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST,
                           MmCommand::GetUserInfoList, MakeProtoPayload(req), a_variant);
}

s32 MmSetUserInfo(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                  const OrbisNpMatching2SetUserInfoRequest& request) {
    shadnet::SetUserInfoRequest req;
    req.set_server_id(request.serverId);
    for (u64 i = 0; request.userBinAttr && i < request.userBinAttrs; ++i) {
        AppendBinAttr(req.add_user_bin_attrs(), request.userBinAttr[i]);
    }
    LOG_DEBUG(Lib_NpMatching2, "setUserInfo server={} binAttrs={}", request.serverId,
              request.userBinAttrs);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_USER_INFO,
                           MmCommand::SetUserInfo, MakeProtoPayload(req));
}

s32 MmSendRoomMessage(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2SendRoomMessageRequest& request) {
    shadnet::SendRoomMessageRequest req;
    req.set_room_id(request.roomId);
    req.set_cast_type(request.castType);
    req.set_option(request.option);

    if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_UNICAST) {
        req.add_dst_member_ids(request.dst.unicastTarget);
    } else if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_MULTICAST &&
               request.dst.multicastTarget.memberId) {
        for (u64 i = 0; i < request.dst.multicastTarget.memberIdNum; ++i) {
            req.add_dst_member_ids(request.dst.multicastTarget.memberId[i]);
        }
    }

    if (request.msg && request.msgLen > 0) {
        req.set_msg(request.msg, request.msgLen);
    }

    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE,
                           MmCommand::SendRoomMessage, MakeProtoPayload(req));
}

s32 MmSetRoomDataInternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataInternalRequest& request) {
    shadnet::SetRoomDataInternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_flag_filter(request.flagFilter);
    req.set_flag_attr(request.flagAttr);
    for (u64 i = 0; i < request.roomBinAttrInternalNum; ++i) {
        AppendBinAttr(req.add_bin_attrs(), request.roomBinAttrInternal[i]);
    }
    if (request.passwordSlotMask) {
        req.set_has_passwd_mask(true);
        req.set_passwd_slot_mask(*request.passwordSlotMask);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL,
                           MmCommand::SetRoomDataInternal, MakeProtoPayload(req));
}

s32 MmSetRoomDataExternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataExternalRequest& request) {
    shadnet::SetRoomDataExternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    for (u64 i = 0; i < request.roomSearchableIntAttrExternalNum; ++i) {
        AppendIntAttr(req.add_search_int_attrs(), request.roomSearchableIntAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomSearchableBinAttrExternalNum; ++i) {
        AppendBinAttr(req.add_search_bin_attrs(), request.roomSearchableBinAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomBinAttrExternalNum; ++i) {
        AppendBinAttr(req.add_ext_bin_attrs(), request.roomBinAttrExternal[i]);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL,
                           MmCommand::SetRoomDataExternal, MakeProtoPayload(req));
}

s32 MmKickoutRoomMember(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                        const OrbisNpMatching2KickoutRoomMemberRequest& request) {
    shadnet::KickoutRoomMemberRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_target_member_id(request.memberId);
    req.set_block_kick_flag(request.blockKickFlag);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_KICKOUT_ROOM_MEMBER,
                           MmCommand::KickoutRoomMember, MakeProtoPayload(req));
}

u32 GetMmServerAddr() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_addr;
}

u16 GetMmServerUdpPort() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_udp_port;
}

SignalingInfoStatus RequestSignalingInfosDetailed(std::string_view target_online_id,
                                                  u32* out_addr, u16* out_port,
                                                  u32 timeout_ms) {
    if (!out_addr || !out_port) {
        return SignalingInfoStatus::kFailed;
    }
    if (IsMatching2BackendDisabled()) {
        return SignalingInfoStatus::kFailed;
    }
    std::shared_ptr<ShadNet::ShadNetClient> client;
    {
        std::lock_guard lock(g_mm.mutex);
        client = g_mm.client;
    }
    if (!client || !client->IsAuthenticated()) {
        return SignalingInfoStatus::kFailed;
    }

    shadnet::RequestSignalingInfosRequest req;
    req.set_target_npid(std::string(target_online_id));
    // Reserve the id and register the waiter before the packet is visible to the reply thread,
    // so an immediate reply cannot be mistaken for a late one (review n5-1).
    const u64 pkt_id = client->ReservePacketId();
    {
        std::lock_guard lock(g_mm.sig_mutex);
        g_mm.sig_waiters.insert(pkt_id);
    }
    if (!client->SubmitRequestWithId(ShadNet::CommandType::RequestSignalingInfos, pkt_id,
                                     MakeProtoPayload(req))) {
        std::lock_guard lock(g_mm.sig_mutex);
        g_mm.sig_waiters.erase(pkt_id);
        return SignalingInfoStatus::kFailed;
    }

    std::pair<ShadNet::ErrorType, std::vector<u8>> reply;
    {
        // The handshake worker also dispatches control datagrams and scans peers, so it must not
        // sit on a 5 s request; callers that can afford it keep the default (review v4-4).
        //
        // The reply travels on the authenticated TCP link, so a timeout is nearly always the
        // reader thread being busy rather than a lost packet ("benign race" on every join in the
        // 2026-12-09 session, 49 times on one client). Wait half the caller's budget, ask again
        // with the same id, then use the rest: the worst case is unchanged and a request that
        // raced a stalled reader still gets its answer. A reply for an id whose waiter is gone is
        // dropped by OnMatchingReply (review n5-1).
        const auto budget = std::chrono::milliseconds(timeout_ms == 0 ? 1 : timeout_ms);
        const auto half = budget / 2;
        bool answered = false;
        int attempts = 1;
        {
            std::unique_lock lock(g_mm.sig_mutex);
            answered =
                g_mm.sig_cv.wait_for(lock, half, [&] { return g_mm.sig_replies.count(pkt_id) > 0; });
        }
        if (!answered && client->SubmitRequestWithId(ShadNet::CommandType::RequestSignalingInfos,
                                                     pkt_id, MakeProtoPayload(req))) {
            ++attempts;
            std::unique_lock lock(g_mm.sig_mutex);
            answered =
                g_mm.sig_cv.wait_for(lock, budget - half,
                                     [&] { return g_mm.sig_replies.count(pkt_id) > 0; });
        }
        if (!answered) {
            // Abandon the id: drop a reply that already arrived, and make OnMatchingReply drop
            // any later one (review n5-1).
            static std::mutex timeout_log_mutex;
            static Libraries::Np::RetryPolicy::ReportWindow timeout_window;
            Libraries::Np::RetryPolicy::ReportDecision report;
            {
                std::lock_guard lock(g_mm.sig_mutex);
                g_mm.sig_waiters.erase(pkt_id);
                g_mm.sig_replies.erase(pkt_id);
                std::lock_guard log_lock(timeout_log_mutex);
                report = Libraries::Np::RetryPolicy::Note(timeout_window, Matching2NowMs(), 30'000);
            }
            LOG_DEBUG(Lib_NpMatching2, "no reply for '{}' within {} ms ({} attempt(s))",
                      target_online_id, budget.count(), attempts);
            if (report.report) {
                LOG_WARNING(Lib_NpMatching2,
                            "signaling info for '{}' timed out {} time(s) in the last 30 s; the "
                            "member stays unresolved and is retried",
                            target_online_id, report.count);
            }
            return SignalingInfoStatus::kFailed;
        }
        {
            std::lock_guard lock(g_mm.sig_mutex);
            g_mm.sig_waiters.erase(pkt_id);
            reply = std::move(g_mm.sig_replies[pkt_id]);
            g_mm.sig_replies.erase(pkt_id);
        }
    }
    if (reply.first != ShadNet::ErrorType::NoError) {
        // The server deliberately answers NotFound when the member's live binding is absent or
        // stale. That is authoritative: the caller must not fall back to an old member copy.
        return reply.first == ShadNet::ErrorType::NotFound ? SignalingInfoStatus::kNotAddressable
                                                           : SignalingInfoStatus::kFailed;
    }

    shadnet::RequestSignalingInfosReply rep;
    const std::string proto = ExtractProtoBytes(reply.second);
    if (proto.empty() || !rep.ParseFromString(proto)) {
        return SignalingInfoStatus::kFailed;
    }
    const std::string addr_str = rep.target_ip();
    const u16 port_host = static_cast<u16>(rep.target_port());
    if (addr_str.empty() || port_host == 0) {
        // A successful reply with no complete endpoint means "not addressable right now".
        return SignalingInfoStatus::kNotAddressable;
    }

    u32 addr_nbo = 0;
    if (Libraries::Net::sceNetInetPton(Net::ORBIS_NET_AF_INET, addr_str.c_str(), &addr_nbo) <= 0) {
        return SignalingInfoStatus::kFailed;
    }
    *out_addr = addr_nbo;
    *out_port = Libraries::Net::sceNetHtons(port_host);
    LOG_DEBUG(Lib_NpMatching2, "'{}' -> {}:{}", target_online_id, addr_str, port_host);
    return SignalingInfoStatus::kOk;
}

bool RequestSignalingInfos(std::string_view target_online_id, u32* out_addr, u16* out_port) {
    return RequestSignalingInfosDetailed(target_online_id, out_addr, out_port) ==
           SignalingInfoStatus::kOk;
}

} // namespace Libraries::Np::NpMatching2
