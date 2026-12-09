// SPDX-License-Identifier: GPL-2.0-or-later
//
// Fault-injection exercise of a four-member room through the production relay core
// (P2PRelayTransport::Core + P2PRelayPolicy). No game and no network: a deterministic in-process
// bus carries the same wire frames the transport sends, applies per-directed-link faults (drop,
// delay, reorder, duplicate), and models the endpoint classes the 2026-12-07 playtest hit:
//
//   - the destination is published with UDP port 0 (its first STUN ping has not registered),
//   - a symmetric NAT gives the source a different source port toward the relay than the one it
//     advertised to the matching server,
//   - the endpoint is published and then changes mid-session,
//   - the host (the only relay candidate) leaves while carrying traffic.
//
// Four members: H=1 (host and relay), D=2, A=3, B=5 (self at the destination). A-B and D-B are
// blocked; every other pair is established.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

#include "p2p_relay_core.h"
#include "p2p_relay_policy.h"

namespace {

using namespace P2PRelayPolicy;
using P2PRelayTransport::Core;
using P2PRelayTransport::Result;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

constexpr std::uint16_t kH = 1; // host, relay
constexpr std::uint16_t kD = 2; // blocked member
constexpr std::uint16_t kA = 3; // blocked member
constexpr std::uint16_t kB = 5; // destination
constexpr std::uint16_t kGameVPort = 0x0030;

// Documentation-only addresses (RFC 5737), one per member so endpoint identity is unambiguous.
constexpr std::uint32_t kAddrH = 0xCB007101;
constexpr std::uint32_t kAddrD = 0xCB007102;
constexpr std::uint32_t kAddrA = 0xCB007103;
constexpr std::uint32_t kAddrB = 0xCB007105;
constexpr std::uint16_t kPortH = 41001;
constexpr std::uint16_t kPortD = 41002;
constexpr std::uint16_t kPortA = 41003;
constexpr std::uint16_t kPortB = 41005;
// A's advertised endpoint: what the matching server learned (the key the game is given).
constexpr std::uint16_t kPortAAdvertised = 48003;
// A's symmetric-NAT source port toward the room (never equal to its advertised one).
constexpr std::uint16_t kPortANat = 51003;

std::uint32_t AddrOf(std::uint16_t member) {
    switch (member) {
    case kH:
        return kAddrH;
    case kD:
        return kAddrD;
    case kA:
        return kAddrA;
    default:
        return kAddrB;
    }
}

std::uint16_t PortOf(std::uint16_t member) {
    switch (member) {
    case kH:
        return kPortH;
    case kD:
        return kPortD;
    case kA:
        return kPortA;
    default:
        return kPortB;
    }
}

struct Packet {
    std::uint16_t from_member = 0;
    std::uint32_t from_addr = 0;
    std::uint16_t from_port = 0;
    std::vector<std::uint8_t> bytes;
    std::int64_t due_ms = 0;
};

struct Fault {
    int drop_every = 0;    // drop every Nth packet on this directed link
    int dup_every = 0;     // deliver every Nth packet twice
    int reorder_every = 0; // hold every Nth packet behind the next one (one tick later)
    std::int64_t delay_ms = 0;
    int counter = 0;
    std::deque<Packet> held;
};

struct Node {
    std::uint16_t self = 0;
    Core core;
    std::vector<MemberEntry> members;
    std::vector<RuleEntry> rules;
    std::vector<GrantEntry> grants;
    bool departed = false;
};

// What a game socket on the destination sees.
struct Delivered {
    std::uint16_t src_member = 0;
    std::uint32_t src_addr = 0;
    std::uint16_t src_port = 0;
    std::uint32_t payload = 0;
};

struct ParsedFrame {
    std::uint16_t dest_vport = 0;
    Header header{};
};

bool Parse(const std::vector<std::uint8_t>& bytes, ParsedFrame* out) {
    if (bytes.size() < 2 * sizeof(std::uint16_t) + sizeof(Header)) {
        return false;
    }
    std::memcpy(&out->dest_vport, bytes.data() + sizeof(std::uint16_t), sizeof(out->dest_vport));
    std::memcpy(&out->header, bytes.data() + 2 * sizeof(std::uint16_t), sizeof(out->header));
    return true;
}

std::vector<std::uint8_t> Wrap(const Header& header, std::uint16_t dest_vport,
                               std::uint32_t payload) {
    std::vector<std::uint8_t> frame(2 * sizeof(std::uint16_t) + sizeof(header) +
                                    sizeof(payload));
    const std::uint16_t marker = kRelayVPort;
    std::memcpy(frame.data(), &marker, sizeof(marker));
    std::memcpy(frame.data() + sizeof(marker), &dest_vport, sizeof(dest_vport));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t), &header, sizeof(header));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + sizeof(header), &payload,
                sizeof(payload));
    return frame;
}

class Bus {
public:
    explicit Bus(std::map<std::uint16_t, Node*>* nodes) : nodes_(nodes) {}

    void SetFault(std::uint16_t from, std::uint16_t to, const Fault& fault) {
        faults_[Key(from, to)] = fault;
    }

    void Send(std::uint16_t from, std::uint16_t to, Packet packet, std::int64_t now_ms) {
        if (nodes_->at(from)->departed || nodes_->at(to)->departed) {
            return;
        }
        Fault& fault = faults_[Key(from, to)];
        ++fault.counter;
        if (fault.drop_every != 0 && fault.counter % fault.drop_every == 0) {
            return;
        }
        if (fault.reorder_every != 0 && fault.counter % fault.reorder_every == 0) {
            packet.due_ms = now_ms + 1;
            fault.held.push_back(std::move(packet));
            return;
        }
        if (fault.delay_ms != 0) {
            packet.due_ms = now_ms + fault.delay_ms;
            fault.held.push_back(std::move(packet));
        } else {
            Deliver(to, packet, now_ms);
        }
        if (fault.dup_every != 0 && fault.counter % fault.dup_every == 0) {
            // The same datagram again, as a duplicated UDP packet. The relay's per-pair rate may
            // refuse the copy; a destination that receives it twice must not see another pair.
            Deliver(to, packet, now_ms);
        }
        FlushHeld(to, now_ms);
    }

    void Advance(std::int64_t now_ms) {
        for (auto& [key, fault] : faults_) {
            FlushHeld(static_cast<std::uint16_t>(key & 0xFFFF), now_ms);
        }
    }

    std::vector<Delivered> delivered;

private:
    static std::uint32_t Key(std::uint16_t from, std::uint16_t to) {
        return (static_cast<std::uint32_t>(from) << 16) | to;
    }

    void FlushHeld(std::uint16_t to, std::int64_t now_ms) {
        for (auto& [key, fault] : faults_) {
            if (static_cast<std::uint16_t>(key & 0xFFFF) != to) {
                continue;
            }
            while (!fault.held.empty() && fault.held.front().due_ms <= now_ms) {
                Packet packet = std::move(fault.held.front());
                fault.held.pop_front();
                Deliver(to, packet, now_ms);
            }
        }
    }

    void Deliver(std::uint16_t to, const Packet& packet, std::int64_t now_ms) {
        Node& node = *nodes_->at(to);
        ParsedFrame parsed{};
        if (!Parse(packet.bytes, &parsed)) {
            return;
        }
        const Result result =
            node.core.Handle(parsed.header, parsed.dest_vport, packet.bytes.data(),
                             packet.bytes.size(), packet.from_addr, packet.from_port, now_ms);
        if (result.kind == Result::Kind::kDeliver) {
            Delivered got{};
            got.src_member = parsed.header.src_member;
            got.src_addr = result.delivery.src_addr_nbo;
            got.src_port = result.delivery.src_port_nbo;
            if (result.delivery.payload_size >= sizeof(std::uint32_t)) {
                std::memcpy(&got.payload, result.delivery.payload, sizeof(got.payload));
            }
            delivered.push_back(got);
            return;
        }
        if (result.kind != Result::Kind::kForward || result.addr_nbo == 0 ||
            result.port_nbo == 0) {
            return;
        }
        // The relay forwards the same bytes to the destination member it is linked to.
        Packet forwarded{};
        forwarded.from_member = to;
        forwarded.from_addr = AddrOf(to);
        forwarded.from_port = PortOf(to); // the relay's own endpoint, as the destination knows it
        forwarded.bytes = packet.bytes;
        forwarded.due_ms = now_ms;
        Send(to, parsed.header.dst_member, std::move(forwarded), now_ms);
    }

    std::map<std::uint16_t, Node*>* nodes_;
    std::map<std::uint32_t, Fault> faults_;
};

MemberEntry Entry(std::uint16_t member, std::uint16_t port, bool active) {
    return MemberEntry{member, AddrOf(member), port, active};
}

// Builds every node from one room description. `blocked` lists the pairs whose direct link is
// down; `b_zero` publishes B with port 0; `a_advertised` is the endpoint A's game addresses B at.
void ConfigureRoom(std::map<std::uint16_t, Node*>& nodes, bool b_zero,
                   std::uint16_t b_port_for_game, bool block_d = true) {
    for (auto& [id, node] : nodes) {
        node->members.clear();
        node->rules.clear();
        node->grants.clear();
        for (const auto other : {kH, kD, kA, kB}) {
            bool active = other == id;
            if (id == kA && other == kB) {
                active = false; // blocked
            } else if (id == kB && other == kA) {
                active = false;
            } else if (block_d && id == kD && other == kB) {
                active = false;
            } else if (block_d && id == kB && other == kD) {
                active = false;
            } else if (id != other) {
                active = true;
            }
            std::uint16_t port = PortOf(other);
            if (other == kA && id != kA) {
                // A symmetric NAT: the endpoint the matching server advertised is not the
                // endpoint A's own handshake proved. B is not linked to A, so it only has the
                // advertised one; H and D learned the real one.
                port = id == kB ? kPortAAdvertised : kPortANat;
            }
            if (other == kB && id != kB) {
                // A member with an established link to B knows B's real endpoint; a member that
                // is not linked has only the server's copy: either port 0 (not learned yet) or
                // the published port.
                port = active ? kPortB : (b_zero ? 0 : kPortB);
            }
            if (other == kB && id == kA) {
                port = b_port_for_game; // what A's game addresses: 0 until the update, then real
            }
            node->members.push_back(Entry(other, port, active));
        }
    }
    // A and D carry their game traffic for B through the host; B and the host carry the grants.
    nodes[kA]->rules.push_back(RuleEntry{kB, kH});
    nodes[kD]->rules.push_back(RuleEntry{kB, kH});
    nodes[kA]->self = kA;
    nodes[kD]->self = kD;
    nodes[kB]->self = kB;
    nodes[kH]->self = kH;
    nodes[kA]->grants.clear();
    nodes[kD]->grants.clear();
    nodes[kB]->grants.push_back(GrantEntry{kA, kB, kH});
    nodes[kB]->grants.push_back(GrantEntry{kD, kB, kH});
    nodes[kH]->grants.push_back(GrantEntry{kA, kB, kH});
    nodes[kH]->grants.push_back(GrantEntry{kD, kB, kH});
    for (auto& [id, node] : nodes) {
        node->core.Configure(node->self, 21, node->core.Epoch(), node->members.data(),
                             static_cast<std::uint32_t>(node->members.size()),
                             node->rules.data(), static_cast<std::uint32_t>(node->rules.size()),
                             node->grants.data(),
                             static_cast<std::uint32_t>(node->grants.size()));
    }
}

// One 60 pps frame from `src` to B through the relay, the way P2PTransport::SendFrame does it.
void SendGameFrame(Bus& bus, Node& src, std::uint16_t dst_port, std::uint32_t payload,
                   std::int64_t now_ms) {
    P2PRelayTransport::SendPlan plan{};
    if (!src.core.PrepareSend(AddrOf(kB), dst_port, now_ms, &plan)) {
        return;
    }
    Header header{};
    header.src_member = src.self;
    header.dst_member = plan.dst_member;
    header.relay_member = plan.relay_member;
    // A symmetric NAT gives A a different source port toward the room than the one advertised.
    header.src_addr_nbo = src.self == kA ? kAddrA : AddrOf(src.self);
    header.src_port_nbo = src.self == kA ? kPortANat : PortOf(src.self);
    header.src_vport = 0x1234;
    Packet packet{};
    packet.from_member = src.self;
    packet.from_addr = header.src_addr_nbo;
    packet.from_port = header.src_port_nbo;
    packet.bytes = Wrap(header, kGameVPort, payload);
    bus.Send(src.self, plan.relay_member, std::move(packet), now_ms);
}

} // namespace

int main() {
    // ---- 1. port-0 destination, symmetric NAT, faults in both directions ----------------
    {
        std::map<std::uint16_t, Node*> nodes;
        Node h, d, a, b;
        nodes[kH] = &h;
        nodes[kD] = &d;
        nodes[kA] = &a;
        nodes[kB] = &b;
        ConfigureRoom(nodes, /*b_zero=*/true, /*b_port_for_game=*/0);

        Bus bus(&nodes);
        // Heavy but survivable faults on both relay legs: 5% loss, 10% duplication and packet
        // reordering, plus a 2-tick delay toward the destination. A 60 pps game must still
        // deliver frames end to end, and no frame may surface as another member.
        Fault lossy{};
        lossy.drop_every = 20;
        lossy.dup_every = 10;
        lossy.reorder_every = 10;
        bus.SetFault(kA, kH, lossy);
        bus.SetFault(kD, kH, lossy);
        Fault jitter{};
        jitter.delay_ms = 2; // two ticks
        bus.SetFault(kH, kB, jitter);

        constexpr std::int64_t kTick = 16; // one 60 fps frame
        std::uint32_t payload = 0;
        for (int tick = 0; tick < 240; ++tick) { // 4 s
            const std::int64_t now = tick * kTick;
            payload = 0x1000 + static_cast<std::uint32_t>(tick);
            SendGameFrame(bus, a, 0, payload, now);
            SendGameFrame(bus, d, 0, payload, now);
            bus.Advance(now + kTick);
        }
        int from_a = 0;
        int from_d = 0;
        bool wrong_pair = false;
        bool endpoint_wrong = false;
        for (const auto& got : bus.delivered) {
            if (got.src_member == kA) {
                ++from_a;
            } else if (got.src_member == kD) {
                ++from_d;
            } else {
                wrong_pair = true;
            }
            // B's game must see A's advertised endpoint (the key it would address), never the
            // symmetric-NAT source port and never port 0.
            if (got.src_member == kA && (got.src_addr != kAddrA ||
                                         got.src_port != kPortAAdvertised)) {
                endpoint_wrong = true;
            }
        }
        Check(from_a > 150, "a port-0 destination is carried through the relay under 5% loss");
        Check(from_d > 150, "the second blocked pair is carried under the same faults");
        Check(!wrong_pair, "no frame for the blocked pairs is delivered as another member");
        Check(!endpoint_wrong,
              "the destination game sees the advertised source endpoint, not the NAT port");
    }

    // ---- 2. the endpoint becomes known mid-session --------------------------------------
    {
        std::map<std::uint16_t, Node*> nodes;
        Node h, d, a, b;
        nodes[kH] = &h;
        nodes[kD] = &d;
        nodes[kA] = &a;
        nodes[kB] = &b;
        ConfigureRoom(nodes, /*b_zero=*/true, /*b_port_for_game=*/0);
        Bus bus(&nodes);
        constexpr std::int64_t kTick = 16;
        for (int tick = 0; tick < 60; ++tick) {
            SendGameFrame(bus, a, 0, static_cast<std::uint32_t>(tick), tick * kTick);
            bus.Advance(tick * kTick + kTick);
        }
        const std::size_t before = bus.delivered.size();
        Check(before > 40, "frames flow while the destination is published with port 0");

        // The server pushed B's live binding: A's snapshot gets the endpoint, and A's game is
        // told the same one. The relay rule must keep working.
        ConfigureRoom(nodes, /*b_zero=*/false, /*b_port_for_game=*/kPortB);
        for (int tick = 60; tick < 120; ++tick) {
            SendGameFrame(bus, a, kPortB, static_cast<std::uint32_t>(tick), tick * kTick);
            bus.Advance(tick * kTick + kTick);
        }
        const std::size_t after = bus.delivered.size();
        Check(after > before + 40, "frames flow after the endpoint is published");

        // A game that still holds the old (addr, 0) key keeps working: the key still identifies
        // the member by its unique address, so the relay rule matches and the frame is carried.
        // The transport additionally redirects the old key with P2PLearnPeerEndpoint.
        P2PRelayTransport::SendPlan stale{};
        Check(a.core.PrepareSend(AddrOf(kB), 0, 2000, &stale) && stale.dst_member == kB &&
                  stale.relay_member == kH,
              "the old port-0 key still identifies the member after the endpoint is published");
    }

    // ---- 3. the host leaves while relaying ---------------------------------------------
    {
        std::map<std::uint16_t, Node*> nodes;
        Node h, d, a, b;
        nodes[kH] = &h;
        nodes[kD] = &d;
        nodes[kA] = &a;
        nodes[kB] = &b;
        ConfigureRoom(nodes, /*b_zero=*/false, /*b_port_for_game=*/kPortB);
        Bus bus(&nodes);
        constexpr std::int64_t kTick = 16;
        for (int tick = 0; tick < 60; ++tick) {
            SendGameFrame(bus, a, kPortB, static_cast<std::uint32_t>(tick), tick * kTick);
            bus.Advance(tick * kTick + kTick);
        }
        const std::size_t before = bus.delivered.size();
        Check(before > 40, "the relay carries the pair before the host leaves");

        // Host departure: its transport state is cleared and the other nodes drop it from the
        // roster on their next pass. No other member has a link to both legs, so no relay is
        // selected and the pair is not silently delivered.
        h.departed = true;
        h.core.Clear();
        for (auto& [id, node] : nodes) {
            if (id == kH) {
                continue;
            }
            node->members.erase(
                std::remove_if(node->members.begin(), node->members.end(),
                               [](const MemberEntry& m) { return m.id == kH; }),
                node->members.end());
            node->grants.erase(
                std::remove_if(node->grants.begin(), node->grants.end(),
                               [](const GrantEntry& g) { return g.relay_member == kH; }),
                node->grants.end());
            node->rules.erase(
                std::remove_if(node->rules.begin(), node->rules.end(),
                               [](const RuleEntry& r) { return r.relay_member == kH; }),
                node->rules.end());
            node->core.Configure(node->self, 21, node->core.Epoch(), node->members.data(),
                                 static_cast<std::uint32_t>(node->members.size()),
                                 node->rules.data(),
                                 static_cast<std::uint32_t>(node->rules.size()),
                                 node->grants.data(),
                                 static_cast<std::uint32_t>(node->grants.size()));
        }
        for (int tick = 60; tick < 120; ++tick) {
            SendGameFrame(bus, a, kPortB, static_cast<std::uint32_t>(tick), tick * kTick);
            bus.Advance(tick * kTick + kTick);
        }
        Check(bus.delivered.size() == before,
              "after the host leaves, nothing reaches B (no grant, no rule, no open relay)");
    }

    // ---- 4. a different relay is chosen when the first one is worse ----------------------
    // D is also reachable from both blocked members; when the host's link is the bad one, the
    // pass must pick D for the pair it can carry, and the relay core must forward through D.
    {
        std::map<std::uint16_t, Node*> nodes;
        Node h, d, a, b;
        nodes[kH] = &h;
        nodes[kD] = &d;
        nodes[kA] = &a;
        nodes[kB] = &b;
        ConfigureRoom(nodes, /*b_zero=*/false, /*b_port_for_game=*/kPortB, /*block_d=*/false);
        // Only A-B is blocked; D is a full relay candidate. B's grant names D for A's direction
        // (what the destination pass chooses when D is the better hop), and A's rule follows.
        b.grants.clear();
        b.grants.push_back(GrantEntry{kA, kB, kD});
        a.rules.clear();
        a.rules.push_back(RuleEntry{kB, kD});
        d.grants.clear();
        d.grants.push_back(GrantEntry{kA, kB, kD});
        // D's view of A is the endpoint A's own handshake proved (the symmetric-NAT source port),
        // not the endpoint the matching server advertised.
        for (auto& member : d.members) {
            if (member.id == kA) {
                member.port_nbo = kPortANat;
                member.active = true;
            }
        }
        for (auto& [id, node] : nodes) {
            node->core.Configure(node->self, 22, node->core.Epoch(), node->members.data(),
                                 static_cast<std::uint32_t>(node->members.size()),
                                 node->rules.data(),
                                 static_cast<std::uint32_t>(node->rules.size()),
                                 node->grants.data(),
                                 static_cast<std::uint32_t>(node->grants.size()));
        }
        Bus bus(&nodes);
        constexpr std::int64_t kTick = 16;
        for (int tick = 0; tick < 60; ++tick) {
            SendGameFrame(bus, a, kPortB, static_cast<std::uint32_t>(tick), tick * kTick);
            bus.Advance(tick * kTick + kTick);
        }
        bool via_d = false;
        for (const auto& got : bus.delivered) {
            via_d = via_d || got.src_member == kA;
        }
        Check(via_d, "a joiner-selected relay (not the host) carries the pair");
    }

    if (failures == 0) {
        std::printf("p2p-relay-faults: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
