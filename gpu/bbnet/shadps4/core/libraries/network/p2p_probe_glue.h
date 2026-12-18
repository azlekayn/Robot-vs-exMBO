// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The last-mile glue between the transport and the tested wiring: four plain method forwards
// with no product state. p2p_sockets.cpp uses MakeOps(this); tests/p2p_probe_glue_test.cpp
// instantiates MakeOps<FakeTransport> and drives Tick/Handle through it, so the same glue is
// executed on both sides. The methods are the thin transport operations themselves
// (SendProbeForOps, IsKnownPeer, ObservedPeerEndpoint, RefreshObservedEndpoint), not a copy.

#include "p2p_probe_wiring.h"

namespace P2PProbeWiring {

template <typename T>
Ops MakeOps(T* self) {
    return Ops{
        self,
        [](void* ctx, std::uint32_t addr, std::uint16_t port, std::uint32_t nonce,
           P2PProbe::Kind kind) {
            return static_cast<T*>(ctx)->SendProbeForOps(addr, port, nonce, kind);
        },
        [](void* ctx, std::uint32_t addr, std::uint16_t port) {
            return static_cast<T*>(ctx)->IsKnownPeer(addr, port);
        },
        [](void* ctx, std::uint32_t addr, std::uint16_t port, std::uint32_t* out_addr,
           std::uint16_t* out_port) {
            return static_cast<T*>(ctx)->ObservedPeerEndpoint(addr, port, out_addr, out_port);
        },
        [](void* ctx, std::uint32_t addr, std::uint16_t port) {
            static_cast<T*>(ctx)->RefreshObservedEndpoint(addr, port);
        },
    };
}

} // namespace P2PProbeWiring
