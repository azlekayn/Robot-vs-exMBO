// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the pre-battle RTT probe (p2p_probe.h) and the per-peer connection class
// (p2p_connection_class.h ComputePeers): the transport-facing engine driven by a fake clock and
// resolver (real cadence, echo, nonce replay and wrong-source refusal, alias/r eviction, reset,
// relay and loss), freshness, unknown/overflow peers, multi-peer, LAN, jitter and loss. Header
// only: no socket, no clock, no guest.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "p2p_connection_class.h"
#include "p2p_probe.h"

namespace {

using namespace P2PConnectionClass;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

constexpr std::uint32_t kStepUs = P2PProbe::kIntervalUs;

// Stand-in for the transport's observed-mapping lookup, so the engine's real plan/handle path
// (not a fabricated sample vector) is what the cadence checks exercise.
struct FakeNet {
    std::uint32_t addr;
    std::uint16_t port;
    bool resolved = true;
};

bool Resolve(void* ctx, std::uint32_t, std::uint16_t, std::uint32_t* addr, std::uint16_t* port) {
    auto* net = static_cast<FakeNet*>(ctx);
    if (!net->resolved) return false;
    *addr = net->addr;
    *port = net->port;
    return true;
}

// 50 ms cadence for `seconds`: how many genuine samples a room phase of that length yields.
std::vector<std::uint32_t> CadenceSamples(std::uint32_t rtt_us, std::uint32_t span_us) {
    std::vector<std::uint32_t> out;
    for (std::uint32_t t = kStepUs; t <= span_us; t += kStepUs) {
        out.push_back(rtt_us);
    }
    return out;
}

std::vector<std::vector<std::uint32_t>> Peers(std::initializer_list<std::vector<std::uint32_t>> p) {
    return std::vector<std::vector<std::uint32_t>>(p);
}

} // namespace

int main() {
    // 1. The wire frame round-trips, and anything else is refused.
    {
        const auto request = P2PProbe::Encode(7, P2PProbe::Kind::kRequest);
        P2PProbe::Frame frame{};
        Check(P2PProbe::Decode(request.data(), request.size(), &frame), "wire: decodes own frame");
        Check(frame.magic == P2PProbe::kMagic && frame.nonce == 7 &&
                  frame.kind == static_cast<std::uint8_t>(P2PProbe::Kind::kRequest),
              "wire: nonce and kind survive");
        Check(!P2PProbe::Decode(request.data(), P2PProbe::kWireSize - 1, &frame),
              "wire: short frame refused");
        auto bad = request;
        bad[0] ^= 0xff;
        Check(!P2PProbe::Decode(bad.data(), bad.size(), &frame), "wire: bad magic refused");
        auto bad_kind = request;
        bad_kind[8] = 9;
        Check(!P2PProbe::Decode(bad_kind.data(), bad_kind.size(), &frame),
              "wire: unknown kind refused");
    }

    // 1b. The reserved vport is recognised in network byte order and cannot collide with a game
    //     vport; an older build drops the datagram as an unknown vport.
    {
        Check(P2PProbe::IsProbeVPort(P2PProbe::kVPort), "vport: recognised as sent");
        Check(static_cast<std::uint16_t>((P2PProbe::kVPort >> 8) | (P2PProbe::kVPort << 8)) ==
                  P2PProbe::kVPort,
              "vport: byte-order symmetric");
        Check(!P2PProbe::IsProbeVPort(0x0e10) && !P2PProbe::IsProbeVPort(0xffff),
              "vport: a game or signaling vport is not a probe");
    }

    // 2. Real cadence through the engine: the room phase yields a sample every 50 ms, each one a
    //    request the engine planned and a reply it consumed. A deleted tick leaves no samples.
    {
        Check(400000u / kStepUs == 8, "cadence: 8 samples in 400 ms");
        P2PProbe::Engine engine;
        Check(engine.AddPeer(0x0a000001, 40000, false), "cadence: peer added");
        FakeNet net{0x0a000003, 50001};
        std::array<P2PProbe::Send, P2PProbe::kMaxPeers> sends{};
        std::size_t sent = 0;
        for (std::uint32_t t = kStepUs; t <= 1100000; t += kStepUs) {
            const std::size_t n = engine.Tick(t, &Resolve, &net, sends.data(), sends.size());
            if (n != 1) {
                Check(false, "cadence: one request per peer per tick");
                continue;
            }
            Check(sends[0].send_addr == net.addr && sends[0].send_port == net.port &&
                      sends[0].nonce != 0,
                  "cadence: the request goes to the observed mapping");
            engine.ConfirmSent(sends[0], t); // the socket accepted it
            Check(engine.Tick(t, &Resolve, &net, sends.data(), sends.size()) == 0,
                  "cadence: the 50 ms gate is inside the engine");
            const auto reply = P2PProbe::Encode(sends[0].nonce, P2PProbe::Kind::kReply);
            std::uint32_t echoed = 0;
            Check(engine.HandleDatagram(reply.data(), reply.size(), net.addr, net.port,
                                        t + 30000, true, &echoed) == P2PProbe::Action::kNone,
                  "cadence: a reply is consumed, never echoed");
            ++sent;
        }
        std::array<P2PProbe::Store::View, P2PProbe::kMaxPeers> views{};
        const std::size_t n = engine.Snapshot(1100000 + 30000, views.data(), views.size());
        Check(n == 1 && views[0].count == sent && sent >= 20,
              "cadence: the 1.1 s room phase yields its real samples");
        const Result r = Compute(std::vector<std::uint32_t>(views[0].rtt_us.begin(),
                                                            views[0].rtt_us.begin() +
                                                                views[0].count),
                                  0, 0, false);
        Check(r.valid && r.suggested_frames == 4, "cadence: the class comes from those samples");
        // A reply is never echoed, and an unknown source does not even get an echo.
        const auto request = P2PProbe::Encode(99, P2PProbe::Kind::kRequest);
        std::uint32_t echoed = 0;
        Check(engine.HandleDatagram(request.data(), request.size(), 0x0a0000ff, 40000, 1200000,
                                    false, &echoed) == P2PProbe::Action::kNone,
              "echo: an unknown source is ignored");
        Check(engine.HandleDatagram(request.data(), request.size(), 0x0a0000ff, 40000, 1200000,
                                    true, &echoed) == P2PProbe::Action::kEcho &&
                  echoed == 99,
              "echo: a known peer gets its nonce back");
    }

    // 2b. The observed mapping is a send target for one member, not a second peer: the peer count
    //     and the 8-sample clock stay per member, and removing the member removes its alias.
    {
        P2PProbe::Engine engine;
        const std::uint32_t advertised = 0x0a000001;
        const std::uint32_t observed = 0x0a000003;
        Check(engine.AddPeer(advertised, 40000, false), "alias: member added");
        Check(engine.AddPeer(observed, 50001, true), "alias: observed mapping accepted");
        Check(engine.PeerCount() == 1, "alias: the observed mapping is not a second peer");
        engine.AddSample(advertised, 40000, 40000, 1000);
        Check(engine.PeerCount() == 1, "alias: a sample does not create one either");
        engine.RemovePeer(advertised, 40000);
        Check(engine.PeerCount() == 0, "alias: removing the member leaves no ghost");
    }

    // 2c. The overflow flag is not sticky: a slot that frees lets the refused peer in, so one
    //     transient join-time overflow does not disable the class for the rest of the room.
    {
        P2PProbe::Engine engine;
        for (std::uint32_t i = 0; i < P2PProbe::kMaxPeers; ++i) {
            Check(engine.AddPeer(0x0a000100 + i, 40000, false), "overflow: peer fits");
        }
        Check(!engine.AddPeer(0x0a000200, 40000), "overflow: a full table refuses");
        Check(engine.PeerOverflow(), "overflow: flagged");
        engine.RemovePeer(0x0a000100, 40000);
        Check(!engine.PeerOverflow(), "overflow: a freed slot clears the flag");
        Check(engine.AddPeer(0x0a000200, 40000), "overflow: the refused peer now fits");
    }

    // 2c2. The loss window and the relay evidence are reset with the room (a previous opponent's
    //      loss must not add frames to this battle).
    {
        P2PProbe::Engine engine;
        engine.LossSample(100, 90, 1000000);
        engine.LossSample(500, 480, 2000000);
        const P2PProbe::Engine::Loss loss = engine.LossWindow();
        Check(loss.known && loss.seen == 400 && loss.delivered == 390,
              "loss: the window spans its snapshots");
        engine.NoteRelay(5000);
        Check(engine.RelayRecent(5000 + P2PProbe::kFreshUs), "relay: fresh evidence counts");
        Check(!engine.RelayRecent(5000 + P2PProbe::kFreshUs + 1), "relay: it expires");
        engine.Reset();
        Check(!engine.LossWindow().known && !engine.RelayRecent(6000),
              "reset: loss and relay evidence do not survive a room change");
    }

    // 2d. The transport-shaped Host: one identity per member across an endpoint update, a leave
    //     that removes it, echo only for a known peer and at a bounded rate, and no outstanding
    //     nonce for a send the socket refused. This drives the same policy the product uses.
    {
        struct FakeHost {
            std::array<std::pair<std::uint32_t, std::uint16_t>, 8> aliases{};
            std::size_t alias_count = 0;
            std::size_t sends = 0;
            std::uint32_t last_addr = 0;
            std::uint16_t last_port = 0;
            std::uint32_t last_nonce = 0;
            P2PProbe::Kind last_kind = P2PProbe::Kind::kRequest;
            bool send_ok = true;
        };
        struct Ctx {
            static bool Send(void* ctx, std::uint32_t addr, std::uint16_t port,
                             std::uint32_t nonce, P2PProbe::Kind kind) {
                auto* f = static_cast<FakeHost*>(ctx);
                f->last_addr = addr;
                f->last_port = port;
                f->last_nonce = nonce;
                f->last_kind = kind;
                if (!f->send_ok) return false;
                ++f->sends;
                return true;
            }
            static std::size_t Aliases(void* ctx, std::uint32_t, std::uint16_t,
                                       P2PProbe::Store::PeerInfo* out, std::size_t cap) {
                auto* f = static_cast<FakeHost*>(ctx);
                const std::size_t n = f->alias_count < cap ? f->alias_count : cap;
                for (std::size_t i = 0; i < n; ++i) {
                    out[i] = P2PProbe::Store::PeerInfo{f->aliases[i].first, f->aliases[i].second};
                }
                return n;
            }
        };
        FakeHost fake;
        P2PProbe::Host host(
            P2PProbe::Host::Ops{&fake, &Ctx::Send, &Ctx::Aliases});
        const std::uint32_t old_addr = 0x0a000001;
        const std::uint32_t new_addr = 0x0a000003;
        Check(host.AddMember(old_addr, 40000), "host: member added");
        fake.aliases[0] = {old_addr, 40000}; // the server redirected old -> new
        fake.alias_count = 1;
        Check(host.AddMember(new_addr, 50000), "host: redirected endpoint added");
        std::array<P2PProbe::Store::PeerInfo, P2PProbe::kMaxPeers> peers{};
        const std::size_t n = host.Peers(peers.data(), peers.size());
        Check(n == 1 && peers[0].addr == new_addr && peers[0].port == 50000,
              "host: exactly one identity, at the new endpoint");

        // Echo: unknown source is ignored, known source is answered, and the rate is bounded.
        const auto request = P2PProbe::Encode(1234, P2PProbe::Kind::kRequest);
        Check(host.Handle(request.data(), request.size(), new_addr, 50000, 2000000, false) ==
                  P2PProbe::Action::kNone &&
                  fake.sends == 0,
              "host: an unknown source is not echoed");
        std::size_t echoed = 0;
        for (int i = 0; i < 200; ++i) {
            if (host.Handle(request.data(), request.size(), new_addr, 50000, 2000000, true) ==
                P2PProbe::Action::kEcho) {
                ++echoed;
            }
        }
        Check(echoed <= 100, "host: at most 100 echoes per source per second");
        Check(echoed >= 90, "host: a burst is mostly answered");

        // A refused send leaves no outstanding nonce, so its reply cannot count.
        fake.send_ok = false;
        std::array<P2PProbe::Send, P2PProbe::kMaxPeers> sends{};
        FakeNet net{0x0a000004, 50002};
        Check(host.Tick(3000000, &Resolve, &net, sends.data(), sends.size()) == 0,
              "host: a refused send is not counted as sent");
        Check(fake.last_kind == P2PProbe::Kind::kRequest && fake.last_nonce != 0,
              "host: the request carried a nonce");
        const auto reply = P2PProbe::Encode(fake.last_nonce, P2PProbe::Kind::kReply);
        Check(host.Handle(reply.data(), reply.size(), net.addr, net.port, 3000000, true) ==
                  P2PProbe::Action::kNone,
              "host: a reply to an unsent request is ignored");

        // The leave names the current endpoint; the identity is gone.
        host.RemoveMember(new_addr, 50000);
        Check(host.PeerCount() == 0, "host: a leave removes the member");

        // The loss counters are read at most once a second.
        Check(host.SampleDue(1000000), "host: the first sample is due");
        host.LossSample(100, 90, 1000000);
        Check(!host.SampleDue(1500000), "host: a second call inside the second is suppressed");
        Check(!host.LossWindow().known, "host: one snapshot is not a window");
        host.LossSample(500, 480, 2000000);
        const P2PProbe::Host::Loss loss = host.LossWindow();
        Check(loss.known && loss.seen == 400, "host: two samples make the loss window");
        host.Reset();
        Check(!host.LossWindow().known, "host: a reset clears the loss window");
    }

    // 3. A peer is measured from the moment the room names it, and the reply must come from the
    //    endpoint the request went to (the observed NAT mapping when one is known).
    {
        P2PProbe::Store store;
        const std::uint32_t advertised = 0x0a000001;
        const std::uint32_t observed = 0x0a000002;
        Check(store.AddPeer(advertised, 40000), "store: peer added");
        const std::uint32_t nonce = store.NextNonce();
        store.NoteSent(nonce, advertised, 40000, observed, 50001, 1000);
        Check(!store.OnReply(nonce, advertised, 40000, 2000), "nonce: wrong source refused");
        Check(store.OnReply(nonce, observed, 50001, 30000), "nonce: right source accepted");
        std::array<P2PProbe::Store::View, P2PProbe::kMaxPeers> views{};
        const std::size_t n = store.Snapshot(30000, views.data(), views.size());
        Check(n == 1 && views[0].count == 1 && views[0].rtt_us[0] == 29000,
              "nonce: the RTT is computed from the request time");
        Check(!store.OnReply(nonce, observed, 50001, 30001), "nonce: a replayed reply refused");
        const std::uint32_t stale = store.NextNonce();
        store.NoteSent(stale, advertised, 40000, observed, 50001, 40000);
        Check(!store.OnReply(stale, observed, 50001, 40000 + P2PProbe::kPendingUs + 1),
              "nonce: a reply after the pending window refused");
    }

    // 4. Freshness: an old ring is an explicit stale unknown, not a measurement of now.
    {
        P2PProbe::Store store;
        const std::uint32_t addr = 0x0a000001;
        store.AddPeer(addr, 40000);
        for (std::size_t i = 0; i < 12; ++i) {
            store.AddSample(addr, 40000, 40000, static_cast<std::uint32_t>(i * kStepUs));
        }
        std::array<P2PProbe::Store::View, P2PProbe::kMaxPeers> views{};
        const std::uint32_t now = 12 * kStepUs + P2PProbe::kFreshUs + 1;
        const std::size_t n = store.Snapshot(now, views.data(), views.size());
        Check(n == 1 && views[0].count == 0 && views[0].total == 12,
              "freshness: no fresh samples, but the ring is not lost");
        const MultiResult mr = ComputePeers(Peers({{}}), 0, 0, false, false,
                                            views[0].newest_age_us, 1);
        Check(mr.reason == Reason::kStale && !mr.result.valid, "freshness: reason is stale");
    }

    // 5. Reset / identity: a new room starts empty; an old opponent's samples never reappear.
    {
        P2PProbe::Store store;
        const std::uint32_t old_peer = 0x0a000001;
        store.AddPeer(old_peer, 40000);
        store.AddSample(old_peer, 40000, 20000, 1000);
        store.Reset();
        Check(store.PeerCount() == 0 && !store.Overflow(), "reset: peers cleared");
        const std::uint32_t new_peer = 0x0a000002;
        store.AddPeer(new_peer, 40001);
        store.AddSample(new_peer, 40001, 90000, 2000);
        std::array<P2PProbe::Store::View, P2PProbe::kMaxPeers> views{};
        const std::size_t n = store.Snapshot(2000, views.data(), views.size());
        Check(n == 1 && views[0].addr == new_peer && views[0].count == 1 &&
                  views[0].rtt_us[0] == 90000,
              "reset: only the new room's peer is measured");
    }

    // 6. Unknown peers and a full table are explicit unknowns.
    {
        P2PProbe::Store store;
        store.AddSample(0x0a000009, 40000, 10000, 1000); // not a current peer
        std::array<P2PProbe::Store::View, P2PProbe::kMaxPeers> views{};
        Check(store.Snapshot(1000, views.data(), views.size()) == 0,
              "unknown: a sample from a non-peer is ignored");
        for (std::uint32_t i = 0; i < P2PProbe::kMaxPeers; ++i) {
            Check(store.AddPeer(0x0a000100 + i, 40000), "overflow: peer fits");
        }
        Check(!store.AddPeer(0x0a000200, 40000), "overflow: the table refuses instead of evicting");
        Check(store.Overflow(), "overflow: flagged");
        const MultiResult mr =
            ComputePeers(Peers({CadenceSamples(20000, 400000)}), 0, 0, false, false, 0);
        Check(mr.reason == Reason::kNone, "overflow: a normal class is not affected");
    }

    // 7. Multi-peer: the slowest leg sizes the wait, LAN needs every leg to be LAN, and a peer
    //    without a usable sample makes the class unusable.
    {
        const auto lan = Peers({CadenceSamples(1000, 400000), CadenceSamples(1500, 400000)});
        const MultiResult lan_mr = ComputePeers(lan, 0, 0, false, false, 0);
        Check(lan_mr.reason == Reason::kNone && lan_mr.result.lan,
              "multi: both LAN legs are LAN-class");
        Check(lan_mr.result.suggested_frames == 4, "multi: LAN never raises");

        const auto mixed = Peers({CadenceSamples(1000, 400000), CadenceSamples(200000, 400000)});
        const MultiResult mixed_mr = ComputePeers(mixed, 0, 0, false, false, 0);
        Check(mixed_mr.reason == Reason::kNone && !mixed_mr.result.lan,
              "multi: one WAN leg makes the room non-LAN");
        Check(mixed_mr.result.suggested_frames == 6, "multi: the slow leg sets 6 frames");

        const auto short_peer = Peers({CadenceSamples(1000, 400000), CadenceSamples(1000, 350000)});
        const MultiResult short_mr = ComputePeers(short_peer, 0, 0, false, false, 0);
        Check(short_mr.reason == Reason::kSamples && short_mr.peers_missing == 1,
              "multi: a 7-sample peer refuses the class");

        const auto relay_mr = ComputePeers(lan, 0, 0, false, true, 0);
        Check(relay_mr.reason == Reason::kRelay, "multi: relayed traffic refuses the class");
        const MultiResult none = ComputePeers(Peers({}), 0, 0, false, false, 0);
        Check(none.reason == Reason::kNoPeers, "multi: no peers refuses the class");
    }

    // 8. What the tests would show if the probe did nothing: a fresh empty store yields no class,
    //    so the controller would store nothing. A LAN trace's 20 ms handshake sample alone is one
    //    sample and still refuses; only repeated genuine samples make the class valid.
    {
        const Result one = Compute({20000}, 0, 0, false);
        Check(!one.valid, "nothing: one handshake sample is not a class");
        const MultiResult empty = ComputePeers(Peers({{}}), 0, 0, false, false, 0);
        Check(empty.reason == Reason::kSamples, "nothing: an empty ring is a named refusal");
    }

    // 9. Jitter and loss arithmetic on a WAN cadence.
    {
        std::vector<std::uint32_t> jitter;
        for (int i = 0; i < 20; ++i) {
            jitter.push_back(static_cast<std::uint32_t>(180000 + (i % 5) * 5000));
        }
        const MultiResult mr = ComputePeers(Peers({jitter}), 10000, 500, true, false, 0);
        Check(mr.reason == Reason::kNone && !mr.result.lan, "jitter: valid, not LAN");
        Check(mr.result.suggested_frames == 10, "jitter: 8 frames for 200 ms + 20 ms, +2 loss");
    }

    // 10. A peer with 1-7 fresh samples is "samples", not "stale": stale means it has samples but
    //     none of them fresh. The two refuse alike, but the reported reason must be the true one.
    {
        const MultiResult few = ComputePeers(Peers({CadenceSamples(20000, 350000)}), 0, 0, false,
                                            false, 0);
        Check(few.reason == Reason::kSamples, "reason: 7 fresh samples is a sample shortfall");
    }

    if (failures != 0) {
        std::printf("%d p2p-probe test(s) failed\n", failures);
        return 1;
    }
    std::printf("p2p-probe-test: ok\n");
    return 0;
}
