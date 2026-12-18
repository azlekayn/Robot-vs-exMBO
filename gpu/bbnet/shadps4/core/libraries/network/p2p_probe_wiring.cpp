// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "p2p_probe_wiring.h"

#include <array>

#include "p2p_probe_class.h"

namespace P2PProbeWiring {
namespace {

struct Target {
    std::uint32_t addr;
    std::uint16_t port;
    std::uint32_t send_addr;
    std::uint16_t send_port;
};

struct Targets {
    std::array<Target, P2PProbe::kMaxPeers> items{};
    std::size_t count{0};
};

bool ResolveTarget(void* ctx, std::uint32_t addr, std::uint16_t port, std::uint32_t* out_addr,
                   std::uint16_t* out_port) {
    const auto* targets = static_cast<const Targets*>(ctx);
    if (targets == nullptr || out_addr == nullptr || out_port == nullptr) {
        return false;
    }
    for (std::size_t i = 0; i < targets->count; ++i) {
        if (targets->items[i].addr == addr && targets->items[i].port == port) {
            *out_addr = targets->items[i].send_addr;
            *out_port = targets->items[i].send_port;
            return true;
        }
    }
    return false;
}

} // namespace

void AddMember(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr,
               std::uint16_t port) {
    std::lock_guard lock(mutex);
    host.AddMember(addr, port);
}

void RemoveMember(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr,
                  std::uint16_t port) {
    std::lock_guard lock(mutex);
    host.RemoveMember(addr, port);
}

void Reset(P2PProbe::Host& host, std::mutex& mutex) {
    std::lock_guard lock(mutex);
    host.Reset();
}

void SetRtt(P2PProbe::Host& host, std::mutex& mutex, std::uint32_t addr, std::uint16_t port,
            std::int32_t rtt_us, std::uint64_t now_us) {
    if (addr == 0 || rtt_us < 0) {
        return;
    }
    std::lock_guard lock(mutex);
    host.AddSample(addr, port, static_cast<std::uint32_t>(rtt_us),
                   static_cast<std::uint32_t>(now_us));
}

void NoteRelay(P2PProbe::Host& host, std::mutex& mutex, std::uint64_t now_us) {
    std::lock_guard lock(mutex);
    host.NoteRelay(static_cast<std::uint32_t>(now_us));
}

void Tick(P2PProbe::Host& host, std::mutex& mutex, std::uint64_t now_us, const Ops& ops) {
    if (ops.send == nullptr) {
        return;
    }
    const std::uint32_t now = static_cast<std::uint32_t>(now_us);
    std::array<P2PProbe::Store::PeerInfo, P2PProbe::kMaxPeers> peers{};
    std::size_t count = 0;
    {
        std::lock_guard lock(mutex);
        count = host.Peers(peers.data(), peers.size());
    }
    if (count == 0) {
        return;
    }

    // The rewrite lookup and the observed-mapping callback are outside the probe lock.
    Targets targets{};
    for (std::size_t i = 0; i < count && targets.count < targets.items.size(); ++i) {
        Target& target = targets.items[targets.count++];
        target.addr = peers[i].addr;
        target.port = peers[i].port;
        target.send_addr = peers[i].addr;
        target.send_port = peers[i].port;
        std::uint32_t observed_addr = 0;
        std::uint16_t observed_port = 0;
        if (ops.observed != nullptr &&
            ops.observed(ops.ctx, peers[i].addr, peers[i].port, &observed_addr,
                         &observed_port)) {
            target.send_addr = observed_addr;
            target.send_port = observed_port;
        }
    }

    std::array<P2PProbe::Send, P2PProbe::kMaxPeers> sends{};
    std::size_t planned = 0;
    {
        std::lock_guard lock(mutex);
        planned = host.Plan(now, &ResolveTarget, &targets, sends.data(), sends.size());
    }
    // Socket work happens with the probe lock released, then the accepted sends are confirmed.
    for (std::size_t i = 0; i < planned; ++i) {
        if (!ops.send(ops.ctx, sends[i].send_addr, sends[i].send_port, sends[i].nonce,
                      P2PProbe::Kind::kRequest)) {
            continue;
        }
        std::lock_guard lock(mutex);
        host.Confirm(sends[i], now);
    }
}

void Handle(P2PProbe::Host& host, std::mutex& mutex, const std::uint8_t* datagram,
            std::size_t size, std::uint32_t from_addr, std::uint16_t from_port,
            std::uint64_t now_us, const Ops& ops) {
    if (datagram == nullptr || size < kVPortHeaderSize + P2PProbe::kWireSize) {
        return;
    }
    if (ops.known == nullptr || !ops.known(ops.ctx, from_addr, from_port)) {
        return;
    }
    // Real traffic from this mapping refreshes the learned endpoint's TTL, outside the lock.
    if (ops.refresh != nullptr) {
        ops.refresh(ops.ctx, from_addr, from_port);
    }
    std::uint32_t nonce = 0;
    P2PProbe::Action action = P2PProbe::Action::kNone;
    {
        std::lock_guard lock(mutex);
        action = host.PrepareReply(datagram + kVPortHeaderSize, size - kVPortHeaderSize, from_addr,
                                   from_port, static_cast<std::uint32_t>(now_us), true, &nonce);
    }
    if (action != P2PProbe::Action::kEcho || ops.send == nullptr) {
        return;
    }
    (void)ops.send(ops.ctx, from_addr, from_port, nonce, P2PProbe::Kind::kReply);
}

int FillClass(P2PProbe::Host& host, std::mutex& mutex, SanctuaryNetConnectionClass* out,
              std::uint32_t size, std::uint64_t now_us) {
    std::lock_guard lock(mutex);
    return P2PProbe::FillClass(host, out, size, static_cast<std::uint32_t>(now_us));
}

} // namespace P2PProbeWiring
