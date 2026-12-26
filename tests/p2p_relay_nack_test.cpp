// SPDX-License-Identifier: GPL-2.0-or-later
//
// The relay-only stall of rc13, and the reverse channel that closes it.
//
// WHAT IS PRODUCT CODE (compiled, not re-implemented)
//   * P2PRelayTransport::Core - Configure/PrepareSend/PrepareControlSend/Handle, the object
//     P2PTransport holds and every routing decision the transport makes;
//   * P2PRelayPolicy - DecideRoute/PlanDelivery, the grant and endpoint checks, and the rule that
//     only an exact 4-byte NACK body may travel as control;
//   * Libraries::Net::P2PInputChannel - the real Sender/Receiver (ordinals, reorder buffer, NACK
//     cadence, stall/fatal deadlines) with the product's own Config;
//   * P2PInputWire - the real frame builders (PrepareFrames, NackFrame, Body, NackBody,
//     IsNackBody).
//
// WHAT IS A MODEL, AND WHY
//   p2p_sockets.cpp owns the sockets, the mutexes and the sendto calls, so it cannot be linked
//   into a host test. The model follows the product's order step for step and names every call
//   site it mirrors: SendFrame -> PrepareSend + InputPrepareFrames (SendRelayGame), ReceiveMain ->
//   HandleRelayFrame (Core::Handle, strict body check, ordered delivery, NACK emission),
//   InputTickAll -> Receiver::OnTick + SendInputNackFor, and the origin's HandleRelayInputNack.
//   A deterministic bus carries the frames with a fixed one-way delay and per-link faults, and
//   REFUSES every A<->B datagram: that is the relay-only pair. A direct attempt is counted, which
//   is how the old code is shown to be stuck rather than merely slow.
//
// TIME: virtual milliseconds, 62.5 Hz game sends, 10 ms reverse tick. No threads, no sockets, no
// wall clock, so every scenario is bit-reproducible.
//
// Scenarios:
//   1 baseline         no loss: every ordinal delivered once, in order, no reverse traffic
//   2 blackout         2 s of lost relay data: the channel recovers, exactly once, in order
//   3 legacy           the same blackout on the rc13 reverse path (direct NACK): expected stays
//                      at the gap and the channel goes fatal - the stall class, red
//   4 nack loss        recovery with 30 % of the reverse requests lost as well
//   5 strict bodies    malformed control bodies refused at the relay and at the destination
//   6 route refusals   unknown channel, wrong relay, reply route gone
//   7 budgets          control is capped at the pair's spare, the relay's pair/global windows
//                      and the global control reservation hold with 2 and with 8 relayed pairs
//   8 direct pair      a direct pair never uses the relay reverse channel
//   9 rc13 relay       the same recovery through an rc13 relay, whose single 250/s pair window
//                      has no control class: the pair's live input keeps its frames and the
//                      recovery still completes, and the cap that makes that true is measured
//  10 recovery        the blackout hole length against the measured recovery, 50 ms .. 2.5 s
//
// REALISM: the product always keeps the direct NACK as its fallback (p2p_sockets.cpp,
// SendInputNackFor falls through to SendInputNack after any relay refusal, and SendInputNack is
// capped at 800/s per peer), so the model sends that datagram too and counts it. A relay-only
// pair's direct attempt is refused by the bus, so the count is a measurement of the fallback, not
// a recovery path.
//
// Exit status 0 only when every scenario met its expectation.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "p2p_input_channel.h"
#include "p2p_input_wire.h"
#include "p2p_relay_core.h"
#include "p2p_relay_policy.h"

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s64 = std::int64_t;
namespace Channel = Libraries::Net::P2PInputChannel;
namespace Relay = P2PRelayTransport;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

// ---- the room: A and B can only reach each other through C --------------------------------
constexpr u16 kA = 3;
constexpr u16 kB = 5;
constexpr u16 kC = 1;
constexpr u16 kD = 2; // a member that never sends: the "no channel" refusal
constexpr u32 kAddrA = 0xCB007103; // RFC 5737 documentation addresses
constexpr u32 kAddrB = 0xCB007105;
constexpr u32 kAddrC = 0xCB007101;
constexpr u32 kAddrD = 0xCB007102;
constexpr u16 kPortA = 41003;
constexpr u16 kPortB = 41005;
constexpr u16 kPortC = 41001;
constexpr u16 kPortD = 41002;
constexpr u16 kVPortA = 0x0030;
constexpr u16 kVPortB = 0x0031;
constexpr std::size_t kMirrorSize = 0x144; // never the 8-byte message: it stays ordered
constexpr s64 kHopMs = 5;                  // one relay hop
constexpr s64 kSendEveryMs = 16;           // 62.5 Hz
constexpr s64 kTickMs = 10;
constexpr u64 kRoom = 31;

u32 AddrOf(u16 member) {
    switch (member) {
    case kA: return kAddrA;
    case kB: return kAddrB;
    case kC: return kAddrC;
    default: return kAddrD;
    }
}

u16 PortOf(u16 member) {
    switch (member) {
    case kA: return kPortA;
    case kB: return kPortB;
    case kC: return kPortC;
    default: return kPortD;
    }
}

u16 VPortOf(u16 member) {
    return member == kB ? kVPortB : kVPortA;
}

P2PRelayPolicy::Header MakeHeader(u16 src_member, u16 dst_member, u16 relay_member,
                                  u16 src_vport) {
    P2PRelayPolicy::Header header{};
    header.src_member = src_member;
    header.dst_member = dst_member;
    header.relay_member = relay_member;
    header.src_addr_nbo = AddrOf(src_member);
    header.src_port_nbo = PortOf(src_member);
    header.src_vport = src_vport;
    return header;
}

// The product's InputChannelConfig (p2p_sockets.cpp): a 5 s retransmit history so a real blackout
// can be filled, and the default 10 ms / 8-frame request cadence with the 3 s fatal deadline.
Channel::Config ChannelConfig() {
    Channel::Config cfg{};
    cfg.keep = 1024;
    cfg.history_ms = 5000;
    return cfg;
}

// One (peer endpoint, local vport) send channel: the product's InputSendSlot.
struct SendSlot {
    Channel::Sender sender{ChannelConfig()};
    std::array<std::vector<u8>, 2> previous{};
    std::array<u16, 2> previous_ordinal{};
    std::size_t previous_count = 0;
};

struct Node {
    u16 self = 0;
    u16 vport = 0;
    Relay::Core core;
    std::vector<P2PRelayPolicy::MemberEntry> members;
    std::vector<P2PRelayPolicy::RuleEntry> rules;
    std::vector<P2PRelayPolicy::GrantEntry> grants;
    std::map<u64, SendSlot> send_slots;
    Channel::Receiver receiver{ChannelConfig()};
    // What the last relay delivery said the peer is: the endpoint and vport a reverse request is
    // addressed to (the snapshot endpoint, never the relay's own).
    u32 peer_addr = 0;
    u16 peer_port = 0;
    u16 peer_vport = 0;
    u16 peer_member = 0;

    static u64 SlotKey(u32 addr, u16 port) {
        return (static_cast<u64>(addr) << 16) | port;
    }
    SendSlot& Slot(u32 addr, u16 port) {
        return send_slots[SlotKey(addr, port)];
    }
    SendSlot* FindSlot(u32 addr, u16 port) {
        auto it = send_slots.find(SlotKey(addr, port));
        return it == send_slots.end() ? nullptr : &it->second;
    }
    void Configure() {
        core.Configure(self, kRoom, core.Epoch(), members.data(), members.size(), rules.data(),
                       rules.size(), grants.data(), grants.size());
    }

    // Product-order counters.
    u64 sent = 0;                // ordinals assigned to game messages
    u64 frames_seen = 0;         // game frames this node received on its channel
    u16 last_ordinal = 0;        // the highest ordinal this node ever received
    u64 delivered = 0;           // payloads committed to the "game"
    u64 expected_next = 0;       // the ordinal this receiver must see next
    u64 order_errors = 0;        // a delivery that was not the next ordinal
    u64 nacks_relay = 0;         // reverse requests sent through the relay
    u64 nacks_direct = 0;        // ... sent direct (the product's fallback, and the rc13 baseline)
    u64 nacks_direct_refused = 0; // direct datagrams the product's own 800/s out-window refused
    u64 control_unavailable = 0; // a relay rule exists but PrepareControlSend refused
    u64 answers_relay = 0;       // retransmit answers sent back through the relay
    u64 history_miss = 0;        // a request for an ordinal outside the bounded history
    u64 no_slot = 0;             // a request for a channel this origin never sent on
    u64 reply_refused = 0;       // the reverse route changed or is gone
    u64 dropped_bad_control = 0; // the core refused a malformed control frame here
    // rc13's relay budget, used only when legacy_relay_budget is set: one 250/s window per
    // directed pair for every frame (data and control alike) plus the shared 600/s.
    bool legacy_relay_budget = false;
    P2PRelayPolicy::RateTable<64> legacy_pair_window;
    P2PRelayPolicy::RateWindow legacy_global_window{};
    u64 legacy_budget_drops = 0;   // frames the rc13 window refused, by class
    u64 legacy_data_drops = 0;
    u64 legacy_control_drops = 0;
    u64 live_frames_forwarded = 0; // data frames this relay forwarded (the pair's live stream)
    // The product's direct NACK out-window (p2p_sockets.cpp: kNackOutPerSecond = 800 per peer).
    P2PRelayPolicy::RateWindow direct_nack_window{};
    bool DirectNackAllowed(s64 now_ms) {
        return P2PRelayPolicy::AllowRate(direct_nack_window, now_ms, 800);
    }
    bool stalled_seen = false;
    bool fatal_seen = false;
    bool overflow_seen = false;
};

enum class Mode {
    kProduct, // the fix: a reverse request uses the relay route when the pair has one
    kLegacy,  // rc13: the reverse request is always direct
};

struct Packet {
    u16 to_member = 0;
    u32 from_addr = 0;
    u16 from_port = 0;
    std::vector<u8> bytes;
    bool control = false;
    s64 due_ms = 0;
};

struct Fault {
    int drop_every = 0;         // drop every Nth game datagram on this directed link
    int control_drop_every = 0; // drop every Nth reverse request/answer on it
    int counter = 0;
    int control_counter = 0;
};

void NodeReceive(class Bus& bus, Node& node, const Packet& packet, Mode mode, s64 now_ms);

class Bus {
public:
    explicit Bus(Mode mode) : mode_(mode) {}
    Mode mode() const {
        return mode_;
    }
    void AddNode(Node* node) {
        nodes_[node->self] = node;
    }
    void SetFault(u16 from, u16 to, Fault fault) {
        faults_[Key(from, to)] = fault;
    }
    // The relay-only pair: any A<->B datagram is refused, like a blocked direct path.
    void SetBlocked(u16 a, u16 b) {
        blocked_[Key(a, b)] = true;
        blocked_[Key(b, a)] = true;
    }
    // A data blackout: every relayed game frame is lost in [start, end).
    void SetBlackout(s64 start_ms, s64 end_ms) {
        blackout_start_ = start_ms;
        blackout_end_ = end_ms;
    }
    void Advance(s64 now_ms) {
        while (!queue_.empty() && queue_.begin()->first <= now_ms) {
            Packet packet = std::move(queue_.begin()->second);
            queue_.erase(queue_.begin());
            auto it = nodes_.find(packet.to_member);
            if (it == nodes_.end()) {
                continue;
            }
            NodeReceive(*this, *it->second, packet, mode_, now_ms);
        }
    }

    // SendFrame: one relayed datagram to the granted relay.
    void SendRelay(Node& src, const Relay::SendPlan& plan, u16 dest_vport,
                   const std::vector<u8>& body, s64 now_ms, bool control) {
        const P2PRelayPolicy::Header header =
            MakeHeader(src.self, plan.dst_member, plan.relay_member, src.vport);
        std::vector<u8> frame = Wrap(header, dest_vport, body);
        if (control) {
            ++relay_nack_frames;
        }
        Send(src.self, plan.relay_member, std::move(frame), control, now_ms);
    }
    // The relay member's egress leg: the same bytes, from the relay's own endpoint.
    void ForwardRelay(u16 relay_member, u16 to_member, std::vector<u8> frame, bool control,
                      s64 now_ms) {
        Send(relay_member, to_member, std::move(frame), control, now_ms);
    }
    // SendInputNack: the direct baseline, refused for the relay-only pair (counted).
    void SendDirect(const Node& src, u16 to_member, std::vector<u8> frame, s64 now_ms) {
        if (blocked_.count(Key(src.self, to_member)) != 0) {
            ++direct_blocked;
            return;
        }
        ++direct_delivered;
        Send(src.self, to_member, std::move(frame), false, now_ms);
    }
    // A relay frame as `from_member` would have sent it (the refusal cases).
    void Inject(u16 from_member, u16 to_member, const std::vector<u8>& frame, bool control,
                s64 now_ms) {
        Send(from_member, to_member, frame, control, now_ms);
    }

    static std::vector<u8> Wrap(const P2PRelayPolicy::Header& header, u16 dest_vport,
                                const std::vector<u8>& body) {
        const u16 marker = P2PRelayPolicy::kRelayVPort;
        std::vector<u8> frame(2 * sizeof(u16) + sizeof(header) + body.size());
        std::memcpy(frame.data(), &marker, sizeof(marker));
        std::memcpy(frame.data() + sizeof(marker), &dest_vport, sizeof(dest_vport));
        std::memcpy(frame.data() + 2 * sizeof(u16), &header, sizeof(header));
        if (!body.empty()) {
            std::memcpy(frame.data() + 2 * sizeof(u16) + sizeof(header), body.data(),
                        body.size());
        }
        return frame;
    }

    std::size_t Pending() const {
        return queue_.size();
    }

    u64 direct_blocked = 0;      // a datagram that would have gone to the unreachable peer
    u64 direct_delivered = 0;    // a datagram on a direct link (none in a relay-only room)
    u64 relay_drops = 0;         // the model's core refused a relay frame
    u64 relay_nack_frames = 0;   // reverse requests put on a relay leg
    u64 relay_answer_frames = 0; // answers the origin sent back through the relay

private:
    static u32 Key(u16 from, u16 to) {
        return (static_cast<u32>(from) << 16) | to;
    }

    void Send(u16 from, u16 to, std::vector<u8> bytes, bool control, s64 now_ms) {
        Fault& fault = faults_[Key(from, to)];
        if (control) {
            ++fault.control_counter;
            if (fault.control_drop_every != 0 &&
                fault.control_counter % fault.control_drop_every == 0) {
                return;
            }
        } else {
            ++fault.counter;
            if (fault.drop_every != 0 && fault.counter % fault.drop_every == 0) {
                return;
            }
            if (blackout_start_ >= 0 && now_ms >= blackout_start_ && now_ms < blackout_end_) {
                return; // the outage: every game frame on the relayed path is lost
            }
        }
        if (blocked_.count(Key(from, to)) != 0) {
            return; // a blocked pair has no path at all
        }
        Packet packet{};
        packet.to_member = to;
        packet.from_addr = AddrOf(from);
        packet.from_port = PortOf(from);
        packet.bytes = std::move(bytes);
        packet.control = control;
        packet.due_ms = now_ms + kHopMs;
        queue_.emplace(packet.due_ms, std::move(packet));
    }

    Mode mode_;
    std::map<u16, Node*> nodes_;
    std::map<u32, Fault> faults_;
    std::map<u32, bool> blocked_;
    std::multimap<s64, Packet> queue_;
    s64 blackout_start_ = -1;
    s64 blackout_end_ = -1;
};

// ---- the product order, one call site at a time ------------------------------------------

// SendFrame -> SendRelayGame: one ordinal per send call plus the two previous copies.
bool SendGame(Bus& bus, Node& src, const Node& dst, u32 serial, s64 now_ms) {
    Relay::SendPlan plan{};
    if (!src.core.PrepareSend(AddrOf(dst.self), PortOf(dst.self), now_ms, &plan) ||
        plan.dst_member != dst.self) {
        return false;
    }
    SendSlot& slot = src.Slot(AddrOf(dst.self), PortOf(dst.self));
    std::array<u8, 8> key{};
    for (std::size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<u8>(serial >> (8 * (i % 4)));
    }
    u16 ordinal = 0;
    if (!slot.sender.Assign(key.data(), key.size(), static_cast<u64>(now_ms), ordinal)) {
        return false;
    }
    std::vector<std::vector<u8>> frames;
    P2PInputWire::PrepareFrames(ordinal, 0, key.data(), key.size(), kMirrorSize, slot.previous,
                                slot.previous_ordinal, slot.previous_count, frames);
    slot.previous[1] = std::move(slot.previous[0]);
    slot.previous_ordinal[1] = slot.previous_ordinal[0];
    slot.previous[0].assign(key.begin(), key.end());
    slot.previous_ordinal[0] = ordinal;
    slot.previous_count = std::min<std::size_t>(2, slot.previous_count + 1);
    for (const auto& body : frames) {
        bus.SendRelay(src, plan, dst.vport, body, now_ms, /*control=*/false);
    }
    ++src.sent;
    return true;
}

// InputTickAll / the inline request after a delivery -> SendInputNackFor: one decision point.
// The product's order (p2p_sockets.cpp 1089-1114): try the relay route; whatever the refusal,
// count the named ones and then send the direct datagram as the fallback. A relay-only pair's
// datagram is refused by the bus, which is what "the reverse path is gone" means.
void SendNack(Bus& bus, Node& node, Mode mode, u16 ordinal, s64 now_ms) {
    if (mode == Mode::kLegacy) {
        // rc13: the 8-byte direct request at the peer's advertised endpoint.
        ++node.nacks_direct;
        if (!node.DirectNackAllowed(now_ms)) {
            ++node.nacks_direct_refused;
            return;
        }
        bus.SendDirect(node, node.peer_member,
                       P2PInputWire::NackFrame(node.vport, node.peer_vport, ordinal), now_ms);
        return;
    }
    Relay::SendPlan plan{};
    if (node.core.PrepareControlSend(node.peer_addr, node.peer_port, now_ms, &plan)) {
        ++node.nacks_relay;
        bus.SendRelay(node, plan, node.peer_vport, P2PInputWire::NackBody(ordinal), now_ms,
                      /*control=*/true);
        return;
    }
    switch (plan.refusal) {
    case P2PRelayPolicy::DropReason::kRelayInactive:
    case P2PRelayPolicy::DropReason::kDstNoEndpoint:
    case P2PRelayPolicy::DropReason::kDstInactive:
    case P2PRelayPolicy::DropReason::kBudget:
    case P2PRelayPolicy::DropReason::kRouteChanged:
    case P2PRelayPolicy::DropReason::kForwardSend:
        // A relay rule exists and the reverse route could not be used right now: counted.
        ++node.control_unavailable;
        break;
    default:
        break; // no rule / direct-active / endpoint not a member: the direct baseline
    }
    // The fallback is always the direct datagram, exactly as the product sends it.
    ++node.nacks_direct;
    if (!node.DirectNackAllowed(now_ms)) {
        ++node.nacks_direct_refused;
        return;
    }
    bus.SendDirect(node, node.peer_member,
                   P2PInputWire::NackFrame(node.vport, node.peer_vport, ordinal), now_ms);
}

// HandleRelayInputNack: answer from the bounded history, back through the same relay member.
void AnswerNack(Bus& bus, Node& origin, const P2PRelayPolicy::Header& header,
                const P2PRelayPolicy::Delivery& delivery, u16 ordinal, s64 now_ms) {
    SendSlot* slot = origin.FindSlot(delivery.src_addr_nbo, delivery.src_port_nbo);
    if (slot == nullptr) {
        ++origin.no_slot;
        return;
    }
    std::vector<u8> body;
    if (!slot->sender.Retransmit(ordinal, body)) {
        ++origin.history_miss;
        return;
    }
    Relay::SendPlan plan{};
    if (!origin.core.PrepareSend(delivery.src_addr_nbo, delivery.src_port_nbo, now_ms, &plan) ||
        plan.dst_member != header.src_member || plan.relay_member != header.relay_member) {
        ++origin.reply_refused;
        return;
    }
    ++origin.answers_relay;
    ++bus.relay_answer_frames;
    bus.SendRelay(origin, plan, delivery.src_vport,
                  P2PInputWire::Body(ordinal, 0, body.data(), body.size()), now_ms,
                  /*control=*/false);
}

// HandleRelayFrame: relay-forward, deliver, or answer, under the strict body rule.
//
// With legacy_relay_budget the *relay* node applies rc13's budget instead of the rc14 core's:
// rc13's Handle (source 47de6499) had one forward_rates_ window per directed pair, shared by
// every frame the relay forwarded - a reverse request was charged there exactly like game data -
// plus the shared global window. The route decision is still the production policy function, and
// the destination side is the real Core either way.
Relay::Result LegacyRelayHandle(Node& relay, const P2PRelayPolicy::Header& header, u16 dest_vport,
                                const std::vector<u8>& bytes, u32 from_addr, u16 from_port,
                                s64 now_ms) {
    Relay::Result result{};
    const P2PRelayPolicy::Snapshot snapshot = relay.core.Snapshot();
    P2PRelayPolicy::DropReason reason = P2PRelayPolicy::DropReason::kNone;
    const auto route = P2PRelayPolicy::DecideRoute(snapshot, header, dest_vport, header.src_vport,
                                                   from_addr, from_port, /*rate_ok=*/true,
                                                   &reason);
    if (route == P2PRelayPolicy::Route::kDeliver) {
        if (P2PRelayPolicy::PlanDelivery(snapshot, header, dest_vport, bytes.data(), bytes.size(),
                                         &result.delivery)) {
            result.kind = Relay::Result::Kind::kDeliver;
        } else {
            result.reason = P2PRelayPolicy::DropReason::kDeliveryPlan;
        }
        return result;
    }
    if (route != P2PRelayPolicy::Route::kForward) {
        result.reason = reason;
        return result;
    }
    const auto* dst = P2PRelayPolicy::FindMemberById(snapshot, header.dst_member);
    if (dst == nullptr || dst->addr_nbo == 0 || dst->port_nbo == 0) {
        result.reason = P2PRelayPolicy::DropReason::kDstNoEndpoint;
        return result;
    }
    const bool control = P2PRelayPolicy::IsControlFrameShape(bytes.data(), bytes.size());
    const u32 key = (static_cast<u32>(header.src_member) << 16) | header.dst_member;
    // rc13: one window for the pair, whatever the class. This is the budget F1 is about.
    if (!relay.legacy_pair_window.Take(key, now_ms, P2PRelayPolicy::kPairRatePerSecond) ||
        !P2PRelayPolicy::AllowRate(relay.legacy_global_window, now_ms,
                                   P2PRelayPolicy::kGlobalRatePerSecond)) {
        result.reason = P2PRelayPolicy::DropReason::kBudget;
        ++relay.legacy_budget_drops;
        if (control) {
            ++relay.legacy_control_drops;
        } else {
            ++relay.legacy_data_drops;
        }
        return result;
    }
    if (!control) {
        ++relay.live_frames_forwarded;
    }
    result.kind = Relay::Result::Kind::kForward;
    result.addr_nbo = dst->addr_nbo;
    result.port_nbo = dst->port_nbo;
    return result;
}

void NodeReceive(Bus& bus, Node& node, const Packet& packet, Mode mode, s64 now_ms) {
    if (packet.bytes.size() < 2 * sizeof(u16) + sizeof(P2PRelayPolicy::Header)) {
        return;
    }
    u16 dest_vport = 0;
    std::memcpy(&dest_vport, packet.bytes.data() + sizeof(u16), sizeof(dest_vport));
    P2PRelayPolicy::Header header{};
    std::memcpy(&header, packet.bytes.data() + 2 * sizeof(u16), sizeof(header));
    const Relay::Result result =
        node.legacy_relay_budget
            ? LegacyRelayHandle(node, header, dest_vport, packet.bytes, packet.from_addr,
                                packet.from_port, now_ms)
            : node.core.Handle(header, dest_vport, packet.bytes.data(), packet.bytes.size(),
                               packet.from_addr, packet.from_port, now_ms);
    if (result.kind == Relay::Result::Kind::kDrop) {
        if (result.reason == P2PRelayPolicy::DropReason::kBadControl ||
            result.reason == P2PRelayPolicy::DropReason::kShortBody) {
            ++node.dropped_bad_control;
        }
        ++bus.relay_drops;
        return;
    }
    if (result.kind == Relay::Result::Kind::kForward) {
        // The relay forwards the same bytes to the member it is linked to.
        bus.ForwardRelay(node.self, header.dst_member, packet.bytes, packet.control, now_ms);
        return;
    }
    // kDeliver
    if (P2PRelayPolicy::IsControlFrame(packet.bytes.data(), packet.bytes.size())) {
        if (!P2PInputWire::IsNackBody(result.delivery.payload, result.delivery.payload_size)) {
            return; // the strict second check; unreachable while the core check holds
        }
        AnswerNack(bus, node, header, result.delivery,
                   P2PInputWire::NackOrdinal(result.delivery.payload), now_ms);
        return;
    }
    if (result.delivery.payload_size < P2PInputWire::kHeader) {
        return;
    }
    u16 ordinal = 0;
    u16 flags = 0;
    std::memcpy(&ordinal, result.delivery.payload, sizeof(ordinal));
    std::memcpy(&flags, result.delivery.payload + sizeof(ordinal), sizeof(flags));
    ++node.frames_seen;
    node.last_ordinal = ordinal;
    node.peer_member = header.src_member;
    node.peer_addr = result.delivery.src_addr_nbo;
    node.peer_port = result.delivery.src_port_nbo;
    node.peer_vport = result.delivery.src_vport;
    const Channel::Delivery delivery = node.receiver.OnData(
        ordinal, flags, result.delivery.payload + P2PInputWire::kHeader,
        result.delivery.payload_size - P2PInputWire::kHeader, static_cast<u64>(now_ms));
    for (const auto& got : delivery.deliver) {
        if (got.ordinal != node.expected_next) {
            ++node.order_errors;
        } else {
            ++node.expected_next;
        }
        ++node.delivered;
    }
    if (delivery.overflow) {
        node.overflow_seen = true;
    }
    if (delivery.stalled) {
        node.stalled_seen = true;
    }
    for (u16 missing : delivery.nack) {
        SendNack(bus, node, mode, missing, now_ms);
    }
    if (node.receiver.Fatal()) {
        node.fatal_seen = true;
    }
}

// ---- room setup and the run loop ---------------------------------------------------------

// Both directions of the relay-only pair: each side has its own outbound rule and its own grant,
// because each side is the destination of the other's stream (BuildRelaySnapshot does exactly
// this for every blocked peer). `withdraw_a_rule` models a reverse route that disappeared.
void ConfigureRelayRoom(Node& a, Node& b, Node& c, bool withdraw_a_rule = false,
                        bool with_d = false) {
    a.self = kA;
    a.vport = kVPortA;
    b.self = kB;
    b.vport = kVPortB;
    c.self = kC;
    c.vport = kVPortA;
    a.members = {{kA, kAddrA, kPortA, true},
                 {kB, kAddrB, kPortB, false}, // A cannot reach B directly
                 {kC, kAddrC, kPortC, true}};
    b.members = {{kA, kAddrA, kPortA, false}, // B cannot reach A directly
                 {kB, kAddrB, kPortB, true},
                 {kC, kAddrC, kPortC, true}};
    c.members = {{kA, kAddrA, kPortA, true}, {kB, kAddrB, kPortB, true},
                 {kC, kAddrC, kPortC, true}};
    a.rules.clear();
    if (!withdraw_a_rule) {
        a.rules.push_back({kB, kC}); // A's stream to B goes through C
    }
    b.rules = {{kA, kC}};                    // B's stream to A goes through C
    a.grants = {{kB, kA, kC}};               // installed by A for the direction B -> A
    b.grants = {{kA, kB, kC}};               // installed by B for the direction A -> B
    c.grants = {{kA, kB, kC}, {kB, kA, kC}}; // the relay holds both forward grants
    if (with_d) {
        a.members.push_back({kD, kAddrD, kPortD, true});
        a.grants.push_back({kD, kA, kC});
        c.members.push_back({kD, kAddrD, kPortD, true});
        c.grants.push_back({kD, kA, kC});
    }
    a.Configure();
    b.Configure();
    c.Configure();
}

struct RunOut {
    s64 recover_ms = -1; // first delivery past the gap after the blackout (progress resumed)
    s64 hole_ms = -1;    // the whole blackout hole drained (every lost ordinal delivered)
    u64 hole_a = 0;      // ordinals lost into the blackout, direction B -> A
    u64 hole_b = 0;      // ordinals lost into the blackout, direction A -> B
    // Filled when the run meters a relay: data frames that relay forwarded, per second of the run
    // (index = second). The F1 question is what the pair's own live stream got while a recovery
    // was running, so every scenario can quote the same number the relay saw.
    std::vector<u64> live_frames_per_second;
};

struct RunSpec {
    s64 end_ms = 4000;
    bool send_a = true;
    bool send_b = true;
    s64 blackout_start = -1;
    s64 blackout_end = -1;
    int data_drop_every = 0;
    int control_drop_every = 0;
    Node* meter = nullptr; // a relay node whose forwarded data frames are counted per second
};

void Tick(Bus& bus, Node& node, s64 now_ms) {
    const Channel::Delivery delivery = node.receiver.OnTick(static_cast<u64>(now_ms));
    if (delivery.stalled) {
        node.stalled_seen = true;
    }
    if (delivery.fatal) {
        node.fatal_seen = true;
    }
    for (u16 missing : delivery.nack) {
        SendNack(bus, node, bus.mode(), missing, now_ms);
    }
}

RunOut Run(Bus& bus, Node& a, Node& b, const RunSpec& spec) {
    if (spec.blackout_start >= 0) {
        bus.SetBlackout(spec.blackout_start, spec.blackout_end);
    }
    if (spec.data_drop_every != 0 || spec.control_drop_every != 0) {
        Fault fault{};
        fault.drop_every = spec.data_drop_every;
        fault.control_drop_every = spec.control_drop_every;
        bus.SetFault(kA, kC, fault);
        bus.SetFault(kB, kC, fault);
    }
    RunOut out{};
    u64 hole_high_a = 0; // the last ordinal B sent into the outage (A's hole)
    u64 hole_high_b = 0; // the last ordinal A sent into the outage (B's hole)
    u64 expected_a = 0;  // A's cursor when the outage ended
    u64 expected_b = 0;  // B's cursor when the outage ended
    u64 metered_before = 0;
    u32 serial = 0;
    for (s64 now = 0; now <= spec.end_ms; ++now) {
        bus.Advance(now);
        if (spec.blackout_end >= 0 && now == spec.blackout_end) {
            hole_high_a = b.sent;
            hole_high_b = a.sent;
            expected_a = a.receiver.Expected();
            expected_b = b.receiver.Expected();
            out.hole_a = hole_high_a > expected_a ? hole_high_a - expected_a : 0;
            out.hole_b = hole_high_b > expected_b ? hole_high_b - expected_b : 0;
        }
        if (hole_high_a != 0 && out.recover_ms < 0 &&
            (a.receiver.Expected() > expected_a || b.receiver.Expected() > expected_b)) {
            out.recover_ms = now - spec.blackout_end;
        }
        if (hole_high_a != 0 && out.hole_ms < 0 && a.receiver.Expected() > hole_high_a &&
            b.receiver.Expected() > hole_high_b) {
            out.hole_ms = now - spec.blackout_end;
        }
        if (spec.meter != nullptr && now % 1000 == 0) {
            // Index i holds the data frames the relay forwarded during [i*1000, (i+1)*1000).
            const auto second = static_cast<std::size_t>(now / 1000);
            if (second > 0) {
                if (out.live_frames_per_second.size() < second) {
                    out.live_frames_per_second.resize(second, 0);
                }
                out.live_frames_per_second[second - 1] =
                    spec.meter->live_frames_forwarded - metered_before;
            }
            metered_before = spec.meter->live_frames_forwarded;
        }
        if (now % kSendEveryMs == 0) {
            if (spec.send_a) {
                SendGame(bus, a, b, serial, now);
            }
            if (spec.send_b) {
                SendGame(bus, b, a, serial, now);
            }
            ++serial;
        }
        if (now % kTickMs == 0) {
            Tick(bus, a, now);
            Tick(bus, b, now);
        }
        if (a.receiver.Fatal()) {
            a.fatal_seen = true;
        }
        if (b.receiver.Fatal()) {
            b.fatal_seen = true;
        }
    }
    // Drain the last hop and let the reverse timer run once more: the frames sent in the final
    // milliseconds are still on the wire when the last send happens.
    for (s64 now = spec.end_ms + 1; now <= spec.end_ms + 250; ++now) {
        bus.Advance(now);
        if (now % kTickMs == 0) {
            Tick(bus, a, now);
            Tick(bus, b, now);
        }
    }
    return out;
}

// A relay frame as `from_member` would have sent it to `to_member` through `relay_member`.
std::vector<u8> RelayFrame(u16 src_member, u16 dst_member, u16 relay_member, u16 src_vport,
                           const std::vector<u8>& body) {
    return Bus::Wrap(MakeHeader(src_member, dst_member, relay_member, src_vport),
                     VPortOf(dst_member), body);
}

} // namespace

int main() {
    std::printf("p2p-relay-nack: relay-only reverse channel\n");

    // ---- 1. baseline: no loss on the relayed path --------------------------------------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 4000;
        (void)Run(bus, a, b, spec);
        Check(a.sent > 200 && b.sent > 200, "baseline: both directions sent a battle stream");
        Check(a.receiver.Expected() == b.sent && b.receiver.Expected() == a.sent,
              "baseline: each receiver got every ordinal of the peer's stream (A " +
                  std::to_string(a.receiver.Expected()) + "/" + std::to_string(b.sent) +
                  ", B " + std::to_string(b.receiver.Expected()) + "/" + std::to_string(a.sent) +
                  ")");
        Check(a.order_errors == 0 && b.order_errors == 0, "baseline: in order, exactly once");
        Check(a.nacks_relay == 0 && b.nacks_relay == 0 && a.nacks_direct == 0 &&
                  b.nacks_direct == 0,
              "baseline: no reverse traffic without a gap");
        Check(!a.stalled_seen && !b.stalled_seen && !a.fatal_seen && !b.fatal_seen,
              "baseline: no stall, no fatal");
        Check(bus.direct_blocked == 0 && bus.direct_delivered == 0,
              "baseline: nothing tried the unreachable direct path");
        Check(a.delivered == b.sent && b.delivered == a.sent, "baseline: delivery counts match");
    }

    // ---- 2. a 2 s blackout: the stall class, recovered ---------------------------------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 12000; // the fatal deadline would fall at ~4.3 s if it never recovered
        spec.blackout_start = 1000;
        spec.blackout_end = 3000;
        spec.meter = &c;
        const RunOut out = Run(bus, a, b, spec);
        Check(a.stalled_seen && b.stalled_seen, "blackout: the channel was stalled (a real gap)");
        Check(!a.fatal_seen && !b.fatal_seen, "blackout: no seat reached the 3 s fatal deadline");
        Check(a.receiver.Expected() == b.sent && b.receiver.Expected() == a.sent,
              "blackout: both channels advanced to the last ordinal (A " +
                  std::to_string(a.receiver.Expected()) + "/" + std::to_string(b.sent) + ", B " +
                  std::to_string(b.receiver.Expected()) + "/" + std::to_string(a.sent) + ")");
        Check(a.order_errors == 0 && b.order_errors == 0,
              "blackout: every ordinal delivered exactly once, in order (no skip, no reset)");
        Check(a.delivered == b.sent && b.delivered == a.sent,
              "blackout: delivery counts match after recovery");
        Check(a.nacks_relay > 0 && b.nacks_relay > 0,
              "blackout: the reverse requests went through the relay (A " +
                  std::to_string(a.nacks_relay) + ", B " + std::to_string(b.nacks_relay) + ")");
        Check(a.answers_relay > 0 && b.answers_relay > 0,
              "blackout: the answers came back through the relay (A " +
                  std::to_string(a.answers_relay) + ", B " + std::to_string(b.answers_relay) +
                  ")");
        Check(bus.relay_nack_frames == a.nacks_relay + b.nacks_relay,
              "blackout: every request that went out was a relay frame");
        // F3: the product keeps the direct NACK as its fallback, so the real recovery is the
        // relay stream *plus* a direct stream that a relay-only pair cannot deliver. Both are
        // counted, and the direct one is bounded by the product's own 800/s out-window.
        Check(bus.direct_delivered == 0,
              "blackout: no request or answer reached the unreachable peer directly");
        Check(a.nacks_direct + b.nacks_direct > 0,
              "blackout: the direct fallback ran as well (A " + std::to_string(a.nacks_direct) +
                  ", B " + std::to_string(b.nacks_direct) + " attempts, all refused)");
        Check(a.nacks_direct + a.nacks_direct_refused <= 800 * 13 &&
                  b.nacks_direct + b.nacks_direct_refused <= 800 * 13,
              "blackout: the direct fallback stayed inside its own 800/s out-window");
        Check(bus.direct_blocked == a.nacks_direct + b.nacks_direct,
              "blackout: every direct attempt was the blocked pair's (no other path was tried)");
        Check(a.dropped_bad_control == 0 && b.dropped_bad_control == 0 &&
                  c.dropped_bad_control == 0,
              "blackout: no control body was refused");
        Check(out.recover_ms > 0 && out.recover_ms < 100,
              "blackout: input resumed " + std::to_string(out.recover_ms) +
                  " ms after the outage ended");
        Check(out.hole_ms > 0 && out.hole_ms < 5000,
              "blackout: the whole hole drained " + std::to_string(out.hole_ms) +
                  " ms after the outage ended, inside the 5 s history");
        std::printf("blackout: 2 s outage: progress after %lld ms, hole drained after %lld ms; "
                    "requests %llu+%llu relay / %llu+%llu direct (refused), answers %llu+%llu, "
                    "relay budget drops %llu\n",
                    static_cast<long long>(out.recover_ms), static_cast<long long>(out.hole_ms),
                    static_cast<unsigned long long>(a.nacks_relay),
                    static_cast<unsigned long long>(b.nacks_relay),
                    static_cast<unsigned long long>(a.nacks_direct),
                    static_cast<unsigned long long>(b.nacks_direct),
                    static_cast<unsigned long long>(a.answers_relay),
                    static_cast<unsigned long long>(b.answers_relay),
                    static_cast<unsigned long long>(bus.relay_drops));
    }

    // ---- 3. the same blackout on the rc13 reverse path: permanent stall (red) ----------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        Bus bus(Mode::kLegacy); // rc13: the request is a direct datagram
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 5000;
        spec.blackout_start = 1000;
        spec.blackout_end = 3000;
        (void)Run(bus, a, b, spec);
        Check(bus.direct_blocked > 0, "legacy: the requests were sent at the unreachable peer");
        Check(a.nacks_direct > 0 && b.nacks_direct > 0 && a.nacks_relay == 0 &&
                  b.nacks_relay == 0,
              "legacy: only direct requests, none through the relay");
        Check(a.answers_relay == 0 && b.answers_relay == 0,
              "legacy: no answer could come back through the relay");
        Check(a.receiver.Waiting() && b.receiver.Waiting(),
              "legacy: both channels wait at the missing ordinal");
        Check(a.receiver.Expected() < a.sent && b.receiver.Expected() < b.sent,
              "legacy: the cursors did not advance past the hole");
        Check(a.fatal_seen && b.fatal_seen,
              "legacy: the channels reached the fatal deadline - the rc13 stall");
        Check(a.order_errors == 0 && b.order_errors == 0,
              "legacy: they stalled instead of skipping or shifting");
    }

    // ---- 4. recovery with 30 % of the reverse requests lost ----------------------------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 5000;
        spec.blackout_start = 1000;
        spec.blackout_end = 2200; // 1.2 s of data loss
        spec.control_drop_every = 3;
        (void)Run(bus, a, b, spec);
        Check(!a.fatal_seen && !b.fatal_seen, "request loss: no fatal deadline");
        Check(a.receiver.Expected() == b.sent && b.receiver.Expected() == a.sent,
              "request loss: both channels still reached the last ordinal");
        Check(a.order_errors == 0 && b.order_errors == 0,
              "request loss: exactly once and in order");
        Check(a.answers_relay > 0 && b.answers_relay > 0,
              "request loss: the retries still got answers");
    }

    // ---- 5. strict control bodies: relay and destination both refuse ------------------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 400;
        (void)Run(bus, a, b, spec); // fill A's history so a well-formed request can be answered
        const u64 answers_before = a.answers_relay;
        const u16 expected_before = a.receiver.Expected();

        // Malformed bodies: truncated, over-long, extra flag, and a payload behind the flags.
        const std::vector<std::vector<u8>> malformed{
            {0x02, 0x00, 0x01},
            {0x02, 0x00, 0x01, 0x00, 0x00},
            {0x02, 0x00, 0x05, 0x00},
            {0x02, 0x00, 0x01, 0x00, 0x41, 0x42, 0x43, 0x44}};
        s64 now = 500;
        for (const auto& body : malformed) {
            bus.Inject(kC, kA, RelayFrame(kB, kA, kC, kVPortB, body), true, now);
            bus.Advance(now + kHopMs + 1);
            now += 20;
        }
        Check(a.dropped_bad_control == malformed.size(),
              "strict: every malformed control body was refused at the destination (" +
                  std::to_string(a.dropped_bad_control) + " of " +
                  std::to_string(malformed.size()) + ")");
        Check(a.answers_relay == answers_before, "strict: none of them was answered");
        Check(a.receiver.Expected() == expected_before,
              "strict: the channel cursor did not move");

        // The same malformed body at the relay member: refused there, never forwarded.
        const u64 drops_before = bus.relay_drops;
        bus.Inject(kB, kC, RelayFrame(kB, kA, kC, kVPortB, {0x02, 0x00, 0x01, 0x00, 0x41}), true,
                   now);
        bus.Advance(now + kHopMs + 1);
        now += 20;
        Check(c.dropped_bad_control == 1, "strict: the relay refused it before forwarding");
        Check(bus.relay_drops == drops_before + 1, "strict: the relay leg dropped it");
        Check(a.dropped_bad_control == malformed.size(),
              "strict: the destination never saw the relay-refused frame");

        // A well-formed request for an ordinal outside the bounded history: named miss.
        bus.Inject(kC, kA, RelayFrame(kB, kA, kC, kVPortB, P2PInputWire::NackBody(60000)), true,
                   now);
        bus.Advance(now + kHopMs + 1);
        now += 20;
        Check(a.history_miss == 1, "strict: an out-of-history ordinal is a named miss");
        Check(a.answers_relay == answers_before, "strict: a miss produces no answer");

        // A well-formed request for an ordinal in the history: answered once, and the answer is
        // a duplicate (exactly-once), never a new ordinal.
        bus.Inject(kC, kA, RelayFrame(kB, kA, kC, kVPortB, P2PInputWire::NackBody(3)), true, now);
        bus.Advance(now + kHopMs * 3 + 1);
        Check(a.answers_relay == answers_before + 1, "strict: the in-history request is answered");
        Check(a.order_errors == 0 && b.order_errors == 0 && b.receiver.Expected() == a.sent,
              "strict: the answer is a duplicate, not a new ordinal");
    }

    // ---- 6. route refusals: unknown channel, wrong relay, reply route gone ------------
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c, /*withdraw_a_rule=*/false, /*with_d=*/true);
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 400;
        (void)Run(bus, a, b, spec);
        s64 now = 500;

        // An authenticated member with no channel to us: nothing to re-send.
        bus.Inject(kC, kA, RelayFrame(kD, kA, kC, kVPortA, P2PInputWire::NackBody(0)), true, now);
        bus.Advance(now + kHopMs + 1);
        now += 20;
        Check(a.no_slot == 1, "refusal: a request for a channel we never sent on is named");
        Check(a.answers_relay == 0 && a.receiver.Expected() == b.sent,
              "refusal: nothing else was answered and the real channel is intact");

        // A request that claims a different relay member than the one it came from.
        const u64 answers_before = a.answers_relay;
        bus.Inject(kC, kA, RelayFrame(kB, kA, kD, kVPortB, P2PInputWire::NackBody(1)), true, now);
        bus.Advance(now + kHopMs + 1);
        now += 20;
        Check(a.answers_relay == answers_before, "refusal: a wrong relay member is not answered");

        // The reverse route disappears: the request is delivered but not answered.
        a.rules.clear();
        a.Configure();
        bus.Inject(kC, kA, RelayFrame(kB, kA, kC, kVPortB, P2PInputWire::NackBody(2)), true, now);
        bus.Advance(now + kHopMs + 1);
        Check(a.reply_refused == 1, "refusal: a reply with no route is named, not re-routed");
        Check(a.answers_relay == answers_before, "refusal: no answer was sent");
    }

    // ---- 7. budgets: control is capped at the pair's spare; the relay's windows hold --------
    {
        Node solo;
        solo.self = kA;
        solo.members = {{kA, kAddrA, kPortA, true},
                        {kB, kAddrB, kPortB, false},
                        {kC, kAddrC, kPortC, true}};
        solo.rules = {{kB, kC}};
        solo.Configure();
        Relay::SendPlan plan{};
        u32 control_ok = 0;
        u32 control_budget = 0;
        for (int i = 0; i < 1000; ++i) {
            if (solo.core.PrepareControlSend(kAddrB, kPortB, 1000, &plan)) {
                ++control_ok;
            } else if (plan.refusal == P2PRelayPolicy::DropReason::kBudget) {
                ++control_budget;
            }
        }
        Check(control_ok == P2PRelayPolicy::kControlRatePerSecond,
              "budget: the control window is exactly kControlRatePerSecond (" +
                  std::to_string(control_ok) + ")");
        Check(control_budget == 1000 - P2PRelayPolicy::kControlRatePerSecond,
              "budget: every further request is refused as budget");
        // F1: the cap is the pair window's spare, so the 3-copy live stream keeps its frames.
        Check(P2PRelayPolicy::kControlRatePerSecond + 3 * 62 <=
                  P2PRelayPolicy::kPairRatePerSecond,
              "budget: control + a 62 pps 3-copy live stream fits the pair window (" +
                  std::to_string(P2PRelayPolicy::kControlRatePerSecond) + " + 186 <= " +
                  std::to_string(P2PRelayPolicy::kPairRatePerSecond) + ")");
        u32 data_ok = 0;
        for (int i = 0; i < 300; ++i) {
            if (solo.core.PrepareSend(kAddrB, kPortB, 1000, &plan)) {
                ++data_ok;
            }
        }
        Check(data_ok == P2PRelayPolicy::kPairRatePerSecond,
              "budget: a control burst did not spend the game pair budget (" +
                  std::to_string(data_ok) + ")");

        // The relay's own windows. One pair: its control is capped at the per-pair value.
        Node relay;
        relay.self = kC;
        relay.members = {{kA, kAddrA, kPortA, true},
                         {kB, kAddrB, kPortB, true},
                         {kC, kAddrC, kPortC, true}};
        relay.grants = {{kB, kA, kC}};
        relay.Configure();
        const P2PRelayPolicy::Header header = MakeHeader(kB, kA, kC, kVPortB);
        const std::vector<u8> frame =
            RelayFrame(kB, kA, kC, kVPortB, P2PInputWire::NackBody(7));
        u32 forwarded = 0;
        u32 capped = 0;
        for (int i = 0; i < 700; ++i) {
            const Relay::Result result = relay.core.Handle(
                header, kVPortA, frame.data(), frame.size(), kAddrB, kPortB, 3000);
            if (result.kind == Relay::Result::Kind::kForward) {
                ++forwarded;
            } else if (result.reason == P2PRelayPolicy::DropReason::kBudget) {
                ++capped;
            }
        }
        Check(forwarded == P2PRelayPolicy::kControlRatePerSecond,
              "budget: the relay's per-pair cap bounds forwarded control (" +
                  std::to_string(forwarded) + ")");
        Check(capped == 700 - P2PRelayPolicy::kControlRatePerSecond,
              "budget: the excess is refused with the budget reason");
        Check(forwarded <= P2PRelayPolicy::kGlobalRatePerSecond,
              "budget: no more than the global cap is ever forwarded");
    }

    // ---- 7b. two relayed pairs behind one relay (F2): neither starves the other -----------
    {
        Node relay;
        relay.self = kC;
        relay.members = {{kA, kAddrA, kPortA, true}, {kB, kAddrB, kPortB, true},
                         {kC, kAddrC, kPortC, true}, {kD, kAddrD, kPortD, true}};
        // (A,B) and (A,D) both relayed through C: two relayed pairs in one room.
        relay.grants = {{kA, kB, kC}, {kA, kD, kC}};
        relay.Configure();
        const std::vector<u8> control =
            RelayFrame(kA, kB, kC, kVPortA, P2PInputWire::NackBody(3));
        const u64 data_serial = 0x4141414141414141ull;
        std::array<u8, 8> key{};
        std::memcpy(key.data(), &data_serial, sizeof(data_serial));
        const std::vector<u8> data_a_to_b =
            RelayFrame(kA, kB, kC, kVPortA, P2PInputWire::Body(4, 0, key.data(), key.size()));
        const std::vector<u8> data_a_to_d =
            RelayFrame(kA, kD, kC, kVPortA, P2PInputWire::Body(4, 0, key.data(), key.size()));
        const P2PRelayPolicy::Header h_ab = MakeHeader(kA, kB, kC, kVPortA);
        const P2PRelayPolicy::Header h_ad = MakeHeader(kA, kD, kC, kVPortA);
        u32 control_ab = 0;
        u32 control_ad = 0;
        u32 data_ab = 0;
        u32 data_ad = 0;
        // Both pairs recover at once, and both keep their live stream going, in one second.
        for (int i = 0; i < 250; ++i) {
            if (relay.core.Handle(h_ab, kVPortB, control.data(), control.size(), kAddrA, kPortA,
                                  4000).kind == Relay::Result::Kind::kForward) {
                ++control_ab;
            }
            if (relay.core.Handle(h_ad, kVPortA, control.data(), control.size(), kAddrA, kPortA,
                                  4000).kind == Relay::Result::Kind::kForward) {
                ++control_ad;
            }
        }
        for (int i = 0; i < 250; ++i) {
            if (relay.core.Handle(h_ab, kVPortB, data_a_to_b.data(), data_a_to_b.size(), kAddrA,
                                  kPortA, 4000).kind == Relay::Result::Kind::kForward) {
                ++data_ab;
            }
            if (relay.core.Handle(h_ad, kVPortA, data_a_to_d.data(), data_a_to_d.size(), kAddrA,
                                  kPortA, 4000).kind == Relay::Result::Kind::kForward) {
                ++data_ad;
            }
        }
        Check(control_ab == P2PRelayPolicy::kControlRatePerSecond &&
                  control_ad == P2PRelayPolicy::kControlRatePerSecond,
              "two pairs: each pair got its own control window (" + std::to_string(control_ab) +
                  " + " + std::to_string(control_ad) + ")");
        // Both pairs ask for a full data window each (500) plus their control (120): more than
        // the global 600, so the shared window is what binds - and it splits evenly, and the
        // requests only ever took their own pair's window, never the other pair's data.
        Check(data_ab >= 200 && data_ad >= 200 && data_ab + data_ad >= 400,
              "two pairs: the data share is split evenly under the global cap (" +
                  std::to_string(data_ab) + " + " + std::to_string(data_ad) + ")");
        Check(data_ab > data_ad ? data_ab - data_ad <= 2 : data_ad - data_ab <= 2,
              "two pairs: neither pair's data was starved by the other's requests");
        Check(control_ab + control_ad + data_ab + data_ad <=
                  P2PRelayPolicy::kGlobalRatePerSecond,
              "two pairs: the shared global window still bounds the sum (" +
                  std::to_string(control_ab + control_ad + data_ab + data_ad) + " of " +
                  std::to_string(P2PRelayPolicy::kGlobalRatePerSecond) + ")");
    }

    // ---- 7c. the global control reservation (F2): data keeps 400/s of the 600/s ------------
    {
        Node relay;
        relay.self = 1; // the relay member
        // Eight relayed pairs behind the one relay: their control demand (8 x the per-pair cap)
        // is above the global control reservation, so the reservation is what binds.
        constexpr u16 kPairCount = 8;
        std::vector<P2PRelayPolicy::MemberEntry> members{{1, 0xCB007101, 41001, true}};
        std::vector<P2PRelayPolicy::GrantEntry> grants;
        std::vector<std::pair<u16, u16>> pairs;
        for (u16 i = 0; i < kPairCount; ++i) {
            const u16 src = static_cast<u16>(10 + 2 * i);
            const u16 dst = static_cast<u16>(11 + 2 * i);
            members.push_back({src, 0xCB000000u | src, static_cast<u16>(42000 + src), true});
            members.push_back({dst, 0xCB000000u | dst, static_cast<u16>(43000 + dst), true});
            grants.push_back({src, dst, 1});
            pairs.emplace_back(src, dst);
        }
        relay.members = members;
        relay.grants = grants;
        relay.Configure();
        const auto endpoint = [&members](u16 id) {
            for (const auto& member : members) {
                if (member.id == id) {
                    return member;
                }
            }
            return P2PRelayPolicy::MemberEntry{};
        };
        u32 control_forwarded = 0;
        for (const auto& pair : pairs) {
            const P2PRelayPolicy::Header h = MakeHeader(pair.first, pair.second, 1, kVPortA);
            const std::vector<u8> body =
                RelayFrame(pair.first, pair.second, 1, kVPortA, P2PInputWire::NackBody(9));
            const P2PRelayPolicy::MemberEntry from = endpoint(pair.first);
            for (int i = 0; i < 250; ++i) {
                const Relay::Result result =
                    relay.core.Handle(h, kVPortB, body.data(), body.size(), from.addr_nbo,
                                      from.port_nbo, 5000);
                if (result.kind == Relay::Result::Kind::kForward) {
                    ++control_forwarded;
                }
            }
        }
        Check(control_forwarded == P2PRelayPolicy::kGlobalControlRatePerSecond,
              "global reservation: control is capped at kGlobalControlRatePerSecond (" +
                  std::to_string(control_forwarded) + " of " +
                  std::to_string(kPairCount * P2PRelayPolicy::kControlRatePerSecond) +
                  " demanded)");
        // Data still has its share of the global window after that control flood.
        std::array<u8, 8> key{};
        const std::vector<u8> data =
            RelayFrame(10, 11, 1, kVPortA, P2PInputWire::Body(5, 0, key.data(), key.size()));
        const P2PRelayPolicy::Header h_data = MakeHeader(10, 11, 1, kVPortA);
        const P2PRelayPolicy::MemberEntry from_data = endpoint(10);
        u32 data_forwarded = 0;
        for (int i = 0; i < 300; ++i) {
            if (relay.core.Handle(h_data, kVPortB, data.data(), data.size(), from_data.addr_nbo,
                                  from_data.port_nbo, 5000)
                    .kind == Relay::Result::Kind::kForward) {
                ++data_forwarded;
            }
        }
        // One pair can only take its own window, and it still gets all of it: the control
        // reservation is what the answers keep, and this is that window untouched by requests.
        Check(data_forwarded == P2PRelayPolicy::kPairRatePerSecond,
              "global reservation: a pair's data still gets its whole window after the control "
              "flood (" + std::to_string(data_forwarded) + ")");
        Check(control_forwarded + data_forwarded <= P2PRelayPolicy::kGlobalRatePerSecond,
              "global reservation: the shared window is still the bound (" +
                  std::to_string(control_forwarded + data_forwarded) + ")");
    }

    // ---- 8. a direct pair never uses the relay reverse channel ------------------------
    {
        Node direct;
        direct.self = kA;
        direct.members = {{kA, kAddrA, kPortA, true},
                          {kB, kAddrB, kPortB, true},
                          {kC, kAddrC, kPortC, true}};
        direct.rules = {{kB, kC}}; // still installed, as it is for a moment after promotion
        direct.Configure();
        Relay::SendPlan plan{};
        Check(!direct.core.PrepareControlSend(kAddrB, kPortB, 2000, &plan) &&
                  plan.refusal == P2PRelayPolicy::DropReason::kDirectActive,
              "direct pair: a reverse request refuses the relay route");
        Check(!direct.core.PrepareSend(kAddrB, kPortB, 2000, &plan) &&
                  plan.refusal == P2PRelayPolicy::DropReason::kDirectActive,
              "direct pair: game traffic keeps the direct baseline too");
    }

    // ---- 9. the same recovery through an rc13 relay (F1): the live stream keeps its frames --
    {
        Node a, b, c;
        ConfigureRelayRoom(a, b, c);
        c.legacy_relay_budget = true; // rc13's relay: one 250/s pair window, no control class
        Bus bus(Mode::kProduct);
        bus.AddNode(&a);
        bus.AddNode(&b);
        bus.AddNode(&c);
        bus.SetBlocked(kA, kB);
        RunSpec spec{};
        spec.end_ms = 12000;
        spec.blackout_start = 1000;
        spec.blackout_end = 3000;
        spec.meter = &c;
        const RunOut out = Run(bus, a, b, spec);
        Check(a.receiver.Expected() == b.sent && b.receiver.Expected() == a.sent,
              "rc13 relay: both channels reached the last ordinal anyway (A " +
                  std::to_string(a.receiver.Expected()) + "/" + std::to_string(b.sent) + ", B " +
                  std::to_string(b.receiver.Expected()) + "/" + std::to_string(a.sent) + ")");
        Check(!a.fatal_seen && !b.fatal_seen, "rc13 relay: no seat reached the fatal deadline");
        Check(a.order_errors == 0 && b.order_errors == 0, "rc13 relay: in order, exactly once");
        Check(a.nacks_relay > 0 && b.nacks_relay > 0,
              "rc13 relay: the requests still went through the relay (A " +
                  std::to_string(a.nacks_relay) + ", B " + std::to_string(b.nacks_relay) + ")");
        Check(a.answers_relay > 0 && b.answers_relay > 0, "rc13 relay: and were answered");
        // F1's arithmetic, measured. At an rc13 relay the requests ride the pair's one 250/s
        // window, so a symmetric recovery (one request and one answer per ordinal, both in the
        // same direction) asks for 188 live + 60 + 60 = 308 frames/s in each direction: a
        // quarter over the window while it runs. The cap is what keeps that to a quarter (a
        // 250/s request rate takes the whole window - 9b), the 3-copy redundancy absorbs the
        // refused frames (a message only dies if all three copies go), and the recovery still
        // completes inside the fatal deadline with every ordinal once and in order (above).
        Check(c.legacy_budget_drops == c.legacy_data_drops + c.legacy_control_drops,
              "rc13 relay: every refused frame is counted by class");
        Check(c.legacy_data_drops <= 400 && c.legacy_control_drops <= 400,
              "rc13 relay: the rc13 window refused only a small fraction of the frames (data " +
                  std::to_string(c.legacy_data_drops) + ", control " +
                  std::to_string(c.legacy_control_drops) + " of ~4800)");
        Check(out.hole_ms > 0 && out.hole_ms < 6000,
              "rc13 relay: the hole drained " + std::to_string(out.hole_ms) +
                  " ms after the outage (window-bound, not the rc13 stall)");
        // Both directions x 3 copies x 62.5 Hz = 375 data frames/s must reach the relay in the
        // second the recovery runs in, as they do in any other second.
        const u64 recovery_second = out.live_frames_per_second.size() > 3
                                        ? out.live_frames_per_second[3]
                                        : 0;
        const u64 quiet_second =
            out.live_frames_per_second.size() > 8 ? out.live_frames_per_second[8] : 0;
        Check(recovery_second >= quiet_second * 90 / 100,
              "rc13 relay: the relay forwarded the live stream's frame rate while recovering (" +
                  std::to_string(recovery_second) + " of " + std::to_string(quiet_second) +
                  " per second)");
        Check(quiet_second >= 370, "rc13 relay: the live stream is the 3-copy rate (" +
                                      std::to_string(quiet_second) + "/s)");
        std::printf("rc13 relay: 2 s outage, hole drained after %lld ms; live data %llu/s in "
                    "the recovery second vs %llu/s quiet; window drops control %llu data %llu\n",
                    static_cast<long long>(out.hole_ms),
                    static_cast<unsigned long long>(recovery_second),
                    static_cast<unsigned long long>(quiet_second),
                    static_cast<unsigned long long>(c.legacy_control_drops),
                    static_cast<unsigned long long>(c.legacy_data_drops));
    }

    // ---- 9b. the window arithmetic F1 is about, exactly ------------------------------------
    {
        // rc13's relay charges every forwarded frame to one 250/s window per direction. With the
        // pre-fix control cap of 250/s the requests alone take that window and the pair's live
        // stream (3 copies x 62.5 = 188/s) gets nothing - the self-sustaining loop of F1. With
        // the cap at the spare, the same window carries the whole live stream and the requests.
        P2PRelayPolicy::RateWindow old_window{};
        u32 old_control = 0;
        for (int i = 0; i < 250; ++i) {
            if (P2PRelayPolicy::AllowRate(old_window, 1000, P2PRelayPolicy::kPairRatePerSecond)) {
                ++old_control;
            }
        }
        u32 old_live = 0;
        for (int i = 0; i < 188; ++i) {
            if (P2PRelayPolicy::AllowRate(old_window, 1000, P2PRelayPolicy::kPairRatePerSecond)) {
                ++old_live;
            }
        }
        Check(old_control == 250 && old_live == 0,
              "F1 arithmetic: a 250/s request burst leaves the live stream nothing (" +
                  std::to_string(old_control) + " requests, " + std::to_string(old_live) +
                  " of 188 live frames)");
        P2PRelayPolicy::RateWindow window{};
        u32 control = 0;
        for (u32 i = 0; i < P2PRelayPolicy::kControlRatePerSecond; ++i) {
            if (P2PRelayPolicy::AllowRate(window, 1000, P2PRelayPolicy::kPairRatePerSecond)) {
                ++control;
            }
        }
        u32 live = 0;
        for (int i = 0; i < 188; ++i) {
            if (P2PRelayPolicy::AllowRate(window, 1000, P2PRelayPolicy::kPairRatePerSecond)) {
                ++live;
            }
        }
        Check(control == P2PRelayPolicy::kControlRatePerSecond && live == 188,
              "F1 arithmetic: the capped requests fit beside the whole live stream (" +
                  std::to_string(control) + " + " + std::to_string(live) + " of 250)");
        std::printf("F1 arithmetic: control cap %u/s of the 250/s pair window, live stream "
                    "188/s -> %u frames served\n",
                    P2PRelayPolicy::kControlRatePerSecond, live);
    }

    // ---- 10. recovery is window-bound: the hole length against the measured recovery -------
    {
        // The answer is data through the pair window, and a request costs the same window, so a
        // hole of N ordinals can only drain at the control cap: recovery tracks the outage.
        const s64 lengths[] = {50, 200, 500, 1000, 2000, 2500};
        std::printf("recovery: outage_ms hole drain_ms resumed_ms\n");
        for (const s64 length : lengths) {
            Node a, b, c;
            ConfigureRelayRoom(a, b, c);
            Bus bus(Mode::kProduct);
            bus.AddNode(&a);
            bus.AddNode(&b);
            bus.AddNode(&c);
            bus.SetBlocked(kA, kB);
            RunSpec spec{};
            spec.end_ms = 1000 + length + 9000;
            spec.blackout_start = 1000;
            spec.blackout_end = 1000 + length;
            const RunOut out = Run(bus, a, b, spec);
            const u64 hole = out.hole_a > out.hole_b ? out.hole_a : out.hole_b;
            Check(!a.fatal_seen && !b.fatal_seen,
                  "recovery: no fatal at a " + std::to_string(length) + " ms outage");
            Check(a.receiver.Expected() == b.sent && b.receiver.Expected() == a.sent,
                  "recovery: the " + std::to_string(length) + " ms outage healed completely");
            Check(a.order_errors == 0 && b.order_errors == 0,
                  "recovery: in order at a " + std::to_string(length) + " ms outage");
            Check(out.recover_ms >= 0 && out.recover_ms < 100,
                  "recovery: progress resumed " + std::to_string(out.recover_ms) +
                      " ms after the " + std::to_string(length) + " ms outage");
            // Window-bound: N ordinals at kControlRatePerSecond, with the batch cadence and the
            // one-hop delay either side. The band is wide on purpose; it is there to catch a
            // model that claims a hole drains faster than the window can carry it.
            const s64 expected_ms = static_cast<s64>(hole) * 1000 /
                                    static_cast<s64>(P2PRelayPolicy::kControlRatePerSecond);
            if (hole > P2PRelayPolicy::kControlRatePerSecond) {
                // Above one window's worth of ordinals the cap is the limit.
                Check(out.hole_ms >= expected_ms * 6 / 10 && out.hole_ms <= expected_ms * 2,
                      "recovery: " + std::to_string(length) + " ms outage (" +
                          std::to_string(hole) + " ordinals) drained in " +
                          std::to_string(out.hole_ms) + " ms, window-bound at " +
                          std::to_string(expected_ms) + " ms");
            } else {
                // A hole that fits in the window drains at the batch cadence: a few round trips.
                Check(out.hole_ms >= 0 && out.hole_ms <= 500,
                      "recovery: a " + std::to_string(hole) +
                          " ordinal hole drained in " + std::to_string(out.hole_ms) +
                          " ms (round-trip bound, the cap is not reached)");
            }
            std::printf("recovery: %6lld %6llu %8lld %10lld\n", static_cast<long long>(length),
                        static_cast<unsigned long long>(hole),
                        static_cast<long long>(out.hole_ms),
                        static_cast<long long>(out.recover_ms));
        }
    }

    std::printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
