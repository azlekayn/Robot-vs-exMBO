// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string_view>

#include "common/types.h"
#include "core/libraries/np/np_matching2/np_matching2.h"

namespace Libraries::Np::NpMatching2 {

struct ContextObject;

void StartMatching2HandshakeThread();
void StopMatching2HandshakeThread();

// Feed a SHAD matching2 control datagram (handshake 0x21, link report 0x23, relay assignment
// 0x24) to its handler. Used by the matching2 worker and by the NpSignaling receive thread when
// it dequeues one, so the relay control path works whichever thread reads the socket. Returns
// true when the datagram belonged to matching2 (even if it was too short and dropped).
bool DispatchMatching2ControlDatagram(u32 from_addr, u16 from_port, const u8* data,
                                      std::size_t size);

bool SendMatching2StunPing(const ContextObject& ctx);

// Non-blocking: the member address the matching server advertised for this online id, from the
// context/room caches already held. Installed as the NpSignaling known-peer lookup so a 0x07/0x10
// source can be verified without a server round trip on the receive thread.
bool LookupKnownPeerAddr(std::string_view online_id, u32* out_addr);

// Safe from any thread: enqueues a handshake start for the worker, which runs the blocking
// endpoint resolve. Callbacks on the ShadNet reader thread must use this, never the start below.
void QueueMatching2PeerHandshakeRestart(u32 ctx_id, OrbisNpMatching2RoomId room_id,
                                        OrbisNpMatching2RoomMemberId member_id);
// Blocking (up to the signaling budget). Handshake worker only: called from the queue drain.
void StartMatching2PeerHandshake(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                 OrbisNpMatching2RoomMemberId member_id);
// Enqueues one restart per member of the room. Non-blocking, so the room-entry reply path (reader
// thread) can call it; see K17 in np_matching2_mm.cpp.
void StartMatching2SignalingForRoomPeers(ContextObject& ctx, OrbisNpMatching2RoomId room_id);
void QueueMatching2DeadForRoomPeers(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                    s32 error_code);
void QueueMatching2SignalingEvent(ContextObject& ctx, OrbisNpMatching2RoomId room_id,
                                  OrbisNpMatching2RoomMemberId member_id,
                                  OrbisNpMatching2Event event, s32 error_code);

u32 GetRoomPingUs(const ContextObject& ctx, OrbisNpMatching2RoomId roomId);
void* BuildSignalingGetPingInfoPayload(ContextObject& ctx, OrbisNpMatching2RoomId roomId);
s32 FillMatching2ConnectionInfo(const ContextObject& ctx, OrbisNpMatching2RoomId roomId,
                                OrbisNpMatching2RoomMemberId memberId, u32 infoType, void* connInfo,
                                bool a_variant);

} // namespace Libraries::Np::NpMatching2
