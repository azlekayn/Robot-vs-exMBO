// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The transport side of the pre-battle probe: the real code path p2p_sockets.cpp calls.
//
// Everything here is deliberately free-standing (Host + a mutex + four callbacks) so
// tests/p2p_probe_wiring_test.cpp compiles and drives the same functions the product uses.
// In particular the two socket calls happen outside the probe lock: Tick plans under the lock,
// sends with the lock released, then confirms; Handle decides under the lock and echoes outside.

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "bbnet.h"
#include "p2p_probe.h"

namespace P2PProbeWiring {

inline constexpr std::size_t kVPortHeaderSize = 4;

struct Ops {
    void* ctx{};
    // Send one probe datagram; true when the socket accepted it.
    bool (*send)(void*, std::uint32_t addr, std::uint16_t port, std::uint32_t nonce,
                 P2PProbe::Kind kind){};
    // The transport's known-room-peer decision.
    bool (*known)(void*, std::uint32_t addr, std::uint16_t port){};
    // Refresh the observed NAT mapping for a real datagram from this endpoint.
    bool (*observed)(void*, std::uint32_t addr, std::uint16_t port, std::uint32_t* out_addr,
                     std::uint16_t* out_port){};
    // Extend the learned endpoint's TTL for real traffic from this mapping.
    void (*refresh)(void*, std::uint32_t addr, std::uint16_t port){};
};

void AddMember(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr,
               std::uint16_t port);
void RemoveMember(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr,
                  std::uint16_t port);
void Reset(P2PProbe::Host& host, std::mutex& mutex);
void SetRtt(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr, std::uint16_t port,
            std::int32_t rtt_us, std::uint64_t now_us);
void NoteRelay(P2PProbe::Host& host, std::mutex& mutex, std::uint64_t now_us);
void Tick(P2PProbe::Host& host, std::mutex& mutex, std::uint64_t now_us, const Ops& ops);
void Handle(P2PProbe::Host& host, std::mutex& mutex, const std::uint8_t* datagram,
            std::size_t size, std::uint32_t from_addr, std::uint16_t from_port,
            std::uint64_t now_us, const Ops& ops);
int FillClass(P2PProbe::Host& host, std::mutex& mutex, SanctuaryNetConnectionClass* out,
              std::uint32_t size, std::uint64_t now_us);

} // namespace P2PProbeWiring
