// SPDX-License-Identifier: GPL-2.0-or-later
//
// Last-mile glue gate (R3 F2a / R2 P1). Instantiates the same p2p_probe_glue.h MakeOps<T>
// template p2p_sockets.cpp uses, with a fake transport that implements the four methods. This
// executes the callback table, Reset/SetRtt/NoteRelay and the TTL refresh path that the wiring
// test's own callbacks cannot prove.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "p2p_probe_class.h"
#include "p2p_probe_glue.h"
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

struct FakeTransport {
    int sends = 0;
    int known = 0;
    int observed = 0;
    int refreshed = 0;
    std::uint32_t send_addr = 0x0a0000fe;
    std::uint16_t send_port = 60000;
    std::uint32_t last_nonce = 0;

    bool SendProbeForOps(std::uint32_t, std::uint16_t, std::uint32_t nonce, Kind) {
        ++sends;
        last_nonce = nonce;
        return true;
    }
    bool IsKnownPeer(std::uint32_t, std::uint16_t) {
        ++known;
        return true;
    }
    bool ObservedPeerEndpoint(std::uint32_t, std::uint16_t, std::uint32_t* out_addr,
                              std::uint16_t* out_port) {
        ++observed;
        *out_addr = send_addr;
        *out_port = send_port;
        return true;
    }
    void RefreshObservedEndpoint(std::uint32_t, std::uint16_t) { ++refreshed; }
};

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

} // namespace

int main() {
    FakeTransport fake;
    std::mutex mutex;
    Host host;
    const std::uint32_t addr = 0x0a000001;
    const std::uint16_t port = 40000;

    P2PProbeWiring::AddMember(host, mutex, addr, port);
    P2PProbeWiring::SetRtt(host, mutex, addr, port, 1500, 1000);
    P2PProbeWiring::NoteRelay(host, mutex, 1000);

    // Tick and Handle go through the same MakeOps<T> table p2p_sockets.cpp builds.
    P2PProbeWiring::Tick(host, mutex, 0, P2PProbeWiring::MakeOps(&fake));
    Check(fake.sends == 1, "glue: SendProbeForOps called");
    Check(fake.observed == 1, "glue: ObservedPeerEndpoint called for the target");
    const auto reply = Datagram(fake.last_nonce, Kind::kReply);
    P2PProbeWiring::Handle(host, mutex, reply.data(), reply.size(), fake.send_addr, fake.send_port,
                           0, P2PProbeWiring::MakeOps(&fake));
    Check(fake.known == 1, "glue: IsKnownPeer called");
    Check(fake.refreshed == 1, "P1: RefreshObservedEndpoint called on probe traffic");

    SanctuaryNetConnectionClass cls{};
    cls.abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    Check(P2PProbeWiring::FillClass(host, mutex, &cls, sizeof(cls), 1000) == 0,
          "glue: FillClass executes");
    Check(cls.abi == SANCTUARYNET_CONNECTION_CLASS_ABI, "glue: class ABI echoed");

    P2PProbeWiring::Reset(host, mutex);
    Check(host.PeerCount() == 0, "glue: Reset executes");
    P2PProbeWiring::RemoveMember(host, mutex, addr, port); // no identity: must be safe

    std::printf("p2p-probe-glue-test: %s\n", failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
