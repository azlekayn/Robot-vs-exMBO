// SPDX-License-Identifier: GPL-2.0-or-later
//
// Transport-wiring gate (R3 F2). This compiles and drives the same p2p_probe_wiring.cpp the
// product calls from p2p_sockets.cpp: real Tick planning/confirm, real Handle echo path, real
// AddMember rekey, real FillClass. Deleting Tick's body or the wiring calls leaves this red.
//
// F3 is asserted directly: the send callback cannot acquire the probe mutex, so a send that
// happens under the lock is detected (try_lock on the same thread fails). F4/F5 are exercised
// with a full table and a refused member; F6 with an epoch-crossing loss sample.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "p2p_probe_class.h"
#include "p2p_probe_wiring.h"

namespace {

using namespace P2PProbe;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

struct Fake {
    std::mutex* mutex = nullptr;
    bool send_ok = true;
    bool send_under_lock = false;
    bool known = true;
    bool observed = true;
    std::uint32_t observed_addr = 0x0a0000fe;
    std::uint16_t observed_port = 60000;
    int sends = 0;
    int replies = 0;
    int refreshes = 0;
    std::uint32_t last_addr = 0;
    std::uint16_t last_port = 0;
    std::uint32_t last_nonce = 0;
    Kind last_kind = Kind::kRequest;
    std::array<std::pair<std::uint32_t, std::uint16_t>, 8> aliases{};
    std::size_t alias_count = 0;
};

bool SendCb(void* ctx, std::uint32_t addr, std::uint16_t port, std::uint32_t nonce, Kind kind) {
    auto* f = static_cast<Fake*>(ctx);
    if (f->mutex != nullptr) {
        if (!f->mutex->try_lock()) {
            f->send_under_lock = true;
            return false;
        }
        f->mutex->unlock();
    }
    f->last_addr = addr;
    f->last_port = port;
    f->last_nonce = nonce;
    f->last_kind = kind;
    if (!f->send_ok) {
        return false;
    }
    if (kind == Kind::kReply) {
        ++f->replies;
    } else {
        ++f->sends;
    }
    return true;
}

bool KnownCb(void* ctx, std::uint32_t, std::uint16_t) {
    return static_cast<Fake*>(ctx)->known;
}

void RefreshCb(void* ctx, std::uint32_t, std::uint16_t) {
    ++static_cast<Fake*>(ctx)->refreshes;
}

bool ObservedCb(void* ctx, std::uint32_t, std::uint16_t, std::uint32_t* out_addr,
                std::uint16_t* out_port) {
    auto* f = static_cast<Fake*>(ctx);
    if (!f->observed) {
        return false;
    }
    *out_addr = f->observed_addr;
    *out_port = f->observed_port;
    return true;
}

std::size_t AliasCb(void* ctx, std::uint32_t, std::uint16_t, Store::PeerInfo* out,
                    std::size_t cap) {
    auto* f = static_cast<Fake*>(ctx);
    const std::size_t n = f->alias_count < cap ? f->alias_count : cap;
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = Store::PeerInfo{f->aliases[i].first, f->aliases[i].second};
    }
    return n;
}

std::array<std::uint8_t, P2PProbeWiring::kVPortHeaderSize + kWireSize> Datagram(
    std::uint32_t nonce, Kind kind) {
    std::array<std::uint8_t, P2PProbeWiring::kVPortHeaderSize + kWireSize> datagram{};
    const std::uint16_t vport = kVPort;
    std::memcpy(datagram.data(), &vport, sizeof(vport));
    std::memcpy(datagram.data() + sizeof(vport), &vport, sizeof(vport));
    const auto body = Encode(nonce, kind);
    std::memcpy(datagram.data() + P2PProbeWiring::kVPortHeaderSize, body.data(), body.size());
    return datagram;
}

bool ResolveAny(void*, std::uint32_t addr, std::uint16_t port, std::uint32_t* out_addr,
                std::uint16_t* out_port) {
    *out_addr = addr;
    *out_port = port;
    return true;
}

SanctuaryNetConnectionClass NewClass() {
    SanctuaryNetConnectionClass cls{};
    cls.abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    return cls;
}

std::size_t SampleCount(Host& host, std::uint32_t now) {
    std::array<Store::View, kMaxPeers> views{};
    const std::size_t n = host.Snapshot(now, views.data(), views.size());
    std::size_t total = 0;
    for (std::size_t i = 0; i < n; ++i) {
        total += views[i].total;
    }
    return total;
}

} // namespace

int main() {
    Fake fake;
    std::mutex mutex;
    fake.mutex = &mutex;
    Host host(Host::Ops{&fake, nullptr, &AliasCb});
    const P2PProbeWiring::Ops ops{&fake, &SendCb, &KnownCb, &ObservedCb, &RefreshCb};

    const std::uint32_t old_addr = 0x0a000001;
    const std::uint16_t old_port = 40000;
    const std::uint32_t new_addr = 0x0a000003;
    const std::uint16_t new_port = 50000;

    // 1. Join, then the server-pushed rebind: one identity, at the new endpoint.
    P2PProbeWiring::AddMember(host, mutex, old_addr, old_port);
    fake.aliases[0] = {old_addr, old_port};
    fake.alias_count = 1;
    P2PProbeWiring::AddMember(host, mutex, new_addr, new_port);
    {
        std::array<Store::PeerInfo, kMaxPeers> peers{};
        const std::size_t n = host.Peers(peers.data(), peers.size());
        Check(n == 1 && peers[0].addr == new_addr && peers[0].port == new_port,
              "rebind: exactly one identity at the new endpoint");
    }

    // 2. Real transport cadence: Tick plans and sends to the observed mapping; the reply is
    //    consumed through Handle; eight round trips produce a valid class.
    for (std::uint32_t i = 0; i < 8; ++i) {
        const std::uint64_t now = std::uint64_t(i) * kIntervalUs;
        fake.replies = 0;
        P2PProbeWiring::Tick(host, mutex, now, ops);
        Check(fake.sends == static_cast<int>(i) + 1, "tick: one request per interval");
        Check(fake.last_addr == fake.observed_addr && fake.last_port == fake.observed_port &&
                  fake.last_kind == Kind::kRequest,
              "tick: request goes to the observed mapping");
        const auto reply = Datagram(fake.last_nonce, Kind::kReply);
        P2PProbeWiring::Handle(host, mutex, reply.data(), reply.size(), fake.observed_addr,
                               fake.observed_port, now, ops);
        Check(fake.replies == 0, "handle: a reply is consumed, not echoed");
    }
    Check(!fake.send_under_lock, "F3: no send under the probe lock");
    {
        SanctuaryNetConnectionClass cls = NewClass();
        const int rc = P2PProbeWiring::FillClass(host, mutex, &cls, sizeof(cls), 400000);
        Check(rc == 0, "class: filled");
        Check(cls.valid == 1 && cls.reason == SANCTUARYNET_CLASS_REASON_NONE,
              "class: valid after eight real transport round trips");
        Check(cls.samples == 8 && cls.peers == 1, "class: eight samples, one peer");
    }

    // 3. A refused send leaves no pending nonce, so a reply cannot be counted.
    {
        fake.send_ok = false;
        const std::uint64_t now = 8 * std::uint64_t(kIntervalUs);
        P2PProbeWiring::Tick(host, mutex, now, ops);
        Check(fake.last_kind == Kind::kRequest && fake.last_nonce != 0,
              "refused send: a nonce was planned");
        const std::uint32_t nonce = fake.last_nonce;
        fake.send_ok = true;
        const auto reply = Datagram(nonce, Kind::kReply);
        P2PProbeWiring::Handle(host, mutex, reply.data(), reply.size(), fake.observed_addr,
                               fake.observed_port, now, ops);
        Check(SampleCount(host, 400000) == 8, "refused send: no sample from its reply");
    }

    // 4. Echo: known sources only, and the echo is sent outside the lock.
    {
        fake.sends = 0;
        fake.replies = 0;
        fake.refreshes = 0;
        fake.known = false;
        const auto request = Datagram(777, Kind::kRequest);
        P2PProbeWiring::Handle(host, mutex, request.data(), request.size(), new_addr, new_port,
                               500000, ops);
        Check(fake.replies == 0, "echo: an unknown source is ignored");
        fake.known = true;
        P2PProbeWiring::Handle(host, mutex, request.data(), request.size(), new_addr, new_port,
                               500000, ops);
        Check(fake.replies == 1 && fake.last_kind == Kind::kReply, "echo: known source answered");
        Check(fake.refreshes == 1, "P1: probe traffic refreshes the observed endpoint TTL");
        Check(!fake.send_under_lock, "F3: no echo under the probe lock");
    }

    // 5. Leave removes the one identity and the class refuses by name.
    P2PProbeWiring::RemoveMember(host, mutex, new_addr, new_port);
    {
        Check(host.PeerCount() == 0, "leave: no identity remains");
        SanctuaryNetConnectionClass cls = NewClass();
        P2PProbeWiring::FillClass(host, mutex, &cls, sizeof(cls), 600000);
        Check(cls.valid == 0 && cls.reason == SANCTUARYNET_CLASS_REASON_NO_PEERS,
              "leave: no-peers refusal");
    }

    // 6. F4/F5: a full table keeps the old identity, remembers the refused one, and recovers it
    //    when a slot frees; Overflow is true until then.
    {
        fake.alias_count = 0;
        Host full(Host::Ops{&fake, nullptr, &AliasCb});
        for (std::uint32_t i = 0; i < kMaxPeers; ++i) {
            Check(full.AddMember(0x0b000000 + i, 41000), "table: member added");
        }
        Check(!full.AddMember(0x0c000001, 42000), "table: seventeenth member refused");
        Check(full.Overflow(), "table: overflow is an explicit unknown");
        full.RemoveMember(0x0b000000, 41000);
        Check(full.PeerCount() == kMaxPeers, "table: refused member recovered on free slot");
        std::array<Store::PeerInfo, kMaxPeers> peers{};
        const std::size_t n = full.Peers(peers.data(), peers.size());
        bool found = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (peers[i].addr == 0x0c000001 && peers[i].port == 42000) {
                found = true;
            }
        }
        Check(found, "table: recovered member is the refused one");
        Check(!full.Overflow(), "table: overflow clears after recovery");
    }

    // 7. F3a: a send planned in the old room must not be confirmed into the new one.
    {
        Host race(Host::Ops{&fake, nullptr, &AliasCb});
        race.AddMember(new_addr, new_port);
        Send planned{};
        Check(race.Plan(0, &ResolveAny, nullptr, &planned, 1) == 1, "F3a: one send planned");
        race.Reset();
        race.AddMember(new_addr, new_port);
        race.Confirm(planned, 1000); // epoch changed: must be dropped
        const auto reply = Datagram(planned.nonce, Kind::kReply);
        race.Handle(reply.data() + P2PProbeWiring::kVPortHeaderSize,
                    reply.size() - P2PProbeWiring::kVPortHeaderSize, new_addr, new_port, 2000,
                    true);
        Check(SampleCount(race, 3000) == 0, "F3a: old-room confirmation is dropped");
    }

    // 8. F5a: a member the pending list could not even remember keeps Overflow explicit.
    {
        fake.alias_count = 0;
        Host over(Host::Ops{&fake, nullptr, &AliasCb});
        for (std::uint32_t i = 0; i < kMaxPeers; ++i) {
            over.AddMember(0x0d000000 + i, 43000);
        }
        for (std::uint32_t i = 0; i < kMaxPeers; ++i) {
            over.AddMember(0x0e000000 + i, 44000); // fills the pending list
        }
        Check(over.AddMember(0x0f000001, 45000) == false, "F5a: overflow refused");
        over.RemoveMember(0x0d000000, 43000); // drains one, but the dropped one is unknowable
        Check(over.Overflow(), "F5a: a dropped pending member keeps overflow explicit");
    }

    // 9. F6: a loss snapshot read before Reset is discarded by the epoch.
    {
        Host loss(Host::Ops{&fake, nullptr, &AliasCb});
        loss.LossSample(10, 9, 1000000);
        const std::uint32_t epoch = loss.Epoch();
        loss.Reset();
        loss.LossSample(20, 18, 2000000, epoch); // pre-reset snapshot: must be dropped
        loss.LossSample(30, 27, 3000000, loss.Epoch()); // first post-reset snapshot
        Check(!loss.LossWindow().known, "F6: pre-reset loss snapshot discarded");
        loss.LossSample(40, 36, 4000000, loss.Epoch()); // second post-reset snapshot
        Check(loss.LossWindow().known, "F6: post-reset window still forms");
    }

    std::printf("p2p-probe-wiring-test: %s\n", failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
