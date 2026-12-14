// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>
#include "common/types.h"

namespace Libraries::Np::NpSignaling::Stubs {

struct TransportHooks {
    int (*signaling_send)(const void* data, u32 len, u32 dest_addr, u16 dest_port) = nullptr;
    int (*signaling_recv)(void* buf, u32 len, u32* from_addr, u16* from_port) = nullptr;
    int (*control_send)(const void* data, u32 len, u32 dest_addr, u16 dest_port) = nullptr;
    int (*control_recv)(void* buf, u32 len, u32* from_addr, u16* from_port) = nullptr;
    bool (*transport_ready)() = nullptr;
    u16 (*configured_port)() = nullptr;
    u32 (*advertised_addr)() = nullptr;
    bool (*ensure_transport)() = nullptr;
    // Per-session UDP binding token issued over the authenticated TCP session (0 = none).
    u64 (*session_token)() = nullptr;
};
void SetTransportHooks(const TransportHooks& hooks);

int SignalingSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port);
int SignalingRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port);
int ControlSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port);
int ControlRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port);
bool TransportIsReady();
u16 ConfiguredPort();
u32 AdvertisedAddr();
// The mapped (STUN-echoed) endpoint of our own socket, network byte order. Port 0 means the
// matching server has not confirmed a mapping yet, so nothing should be advertised to peers.
u16 AdvertisedPort();
bool EndpointRegistered();
bool EnsureTransport();

using PeerResolver = bool (*)(std::string_view online_id, u32* out_addr, u16* out_port);
void SetPeerResolver(PeerResolver fn);
// Non-blocking lookup of the endpoint the matching layer already holds for an online id (the
// member address the server advertised). Unlike ResolvePeer this never issues a server request,
// so the signaling receive thread can use it to verify a 0x07/0x10 source.
using KnownPeerLookup = bool (*)(std::string_view online_id, u32* out_addr);
void SetKnownPeerLookup(KnownPeerLookup fn);
void SetMatching2Enabled(bool enabled);
void SetMmServerEndpoint(u32 addr, u16 udp_port);

bool ResolvePeer(std::string_view online_id, u32* out_addr, u16* out_port);
bool LookupKnownPeerAddr(std::string_view online_id, u32* out_addr);
bool Matching2Enabled();
// The per-session UDP binding token (0 when the hook is unset or the server issued none).
u64 SessionToken();
u32 MmServerAddr();
u16 MmServerUdpPort();

} // namespace Libraries::Np::NpSignaling::Stubs
