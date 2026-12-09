// SPDX-License-Identifier: GPL-2.0-or-later
// Transport-level gate for the relay state machine (p2p_relay_core.h), the same code
// P2PTransport::ConfigureRelay/ClearRelay/PrepareSend/HandleRelayFrame runs. Covers the direct
// link taking over immediately, the transport-scoped epoch (stale snapshot after Reset/clear/
// destroy/new context), validate-before-rate, per-pair and global caps, reserved vports, and
// delivery with the snapshot endpoint.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "p2p_relay_core.h"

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

constexpr std::uint16_t kA = 3;
constexpr std::uint16_t kC = 1;
constexpr std::uint16_t kB = 5;
constexpr std::uint32_t kAddrA = 0xCB007103;
constexpr std::uint16_t kPortA = 40001;
constexpr std::uint32_t kAddrC = 0xCB007101;
constexpr std::uint16_t kPortC = 40003;
constexpr std::uint32_t kAddrB = 0xCB007105;
constexpr std::uint16_t kPortB = 40005;
constexpr std::uint16_t kGameVPort = 0x0030;

MemberEntry Member(std::uint16_t id, std::uint32_t addr, std::uint16_t port, bool active) {
    return MemberEntry{id, addr, port, active};
}

Header Frame(std::uint16_t src, std::uint16_t dst, std::uint16_t relay) {
    Header header{};
    header.src_member = src;
    header.dst_member = dst;
    header.relay_member = relay;
    header.src_addr_nbo = kAddrA;
    header.src_port_nbo = kPortA;
    header.src_vport = 0x1234;
    return header;
}

std::vector<std::uint8_t> Wire(const Header& header) {
    std::vector<std::uint8_t> frame(2 * sizeof(std::uint16_t) + sizeof(header) + 4);
    const std::uint16_t marker = kRelayVPort;
    const std::uint16_t dest = kGameVPort;
    std::memcpy(frame.data(), &marker, sizeof(marker));
    std::memcpy(frame.data() + sizeof(marker), &dest, sizeof(dest));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t), &header, sizeof(header));
    return frame;
}

// A's view: A is the blocked source, C is an active relay, B's direct link is down.
const MemberEntry kBlocked[] = {
    Member(kA, kAddrA, kPortA, false),
    Member(kC, kAddrC, kPortC, true),
    Member(kB, kAddrB, kPortB, false),
};
// A's view after B's direct link completes.
const MemberEntry kDirect[] = {
    Member(kA, kAddrA, kPortA, false),
    Member(kC, kAddrC, kPortC, true),
    Member(kB, kAddrB, kPortB, true),
};
// C's (relay's) view: both A and B have a direct link to C.
const MemberEntry kRelayView[] = {
    Member(kA, kAddrA, kPortA, true),
    Member(kC, kAddrC, kPortC, true),
    Member(kB, kAddrB, kPortB, true),
};
const RuleEntry kRuleAB[] = {{kB, kC}};
const GrantEntry kGrantAB[] = {{kA, kB, kC}};

} // namespace

int main() {
    // ---- the direct link takes over at once -------------------------------------------
    {
        Core core;
        Check(core.Epoch() != 0, "epoch starts non-zero");
        Check(core.Configure(kA, 9, core.Epoch(), kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "blocked snapshot configures");
        P2PRelayTransport::SendPlan plan{};
        Check(core.PrepareSend(kAddrB, kPortB, 5000, &plan) && plan.relay_member == kC &&
                  plan.dst_member == kB,
              "blocked destination uses the relay rule");

        // The direct handshake completes at t=6 s. The next snapshot (<= 1 s later, the pass
        // cadence) marks B active. PrepareSend must prefer the link immediately: there is no
        // window in which the stale 30 s rule black-holes the pair.
        Check(core.Configure(kA, 9, core.Epoch(), kDirect, 3, kRuleAB, 1, kGrantAB, 1),
              "direct snapshot configures");
        P2PRelayTransport::SendPlan after{};
        Check(!core.PrepareSend(kAddrB, kPortB, 6000, &after),
              "an active direct link wins over the installed rule");
        // The relay would not be used even at the very next millisecond.
        Check(!core.PrepareSend(kAddrB, kPortB, 6001, &after),
              "direct path stays selected after the switch-over");
    }

    // ---- a destination published with port 0 is relayed ------------------------------
    {
        // A's view: B is a room member whose advertised endpoint is (addr, 0). The rule and the
        // grant exist because the destination selected C; the game still addresses B at port 0.
        const MemberEntry zero_dst[] = {
            Member(kA, kAddrA, kPortA, false),
            Member(kC, kAddrC, kPortC, true),
            Member(kB, kAddrB, 0, false),
        };
        Core core;
        Check(core.Configure(kA, 9, core.Epoch(), zero_dst, 3, kRuleAB, 1, nullptr, 0),
              "port-0 destination snapshot configures");
        P2PRelayTransport::SendPlan plan{};
        Check(core.PrepareSend(kAddrB, 0, 5000, &plan) && plan.ok && plan.dst_member == kB &&
                  plan.relay_member == kC && plan.addr_nbo == kAddrC &&
                  plan.port_nbo == kPortC,
              "a port-0 destination is sent through the relay");

        // The same member once the server publishes its port: the rule still matches by endpoint.
        const MemberEntry known_dst[] = {
            Member(kA, kAddrA, kPortA, false),
            Member(kC, kAddrC, kPortC, true),
            Member(kB, kAddrB, kPortB, false),
        };
        Check(core.Configure(kA, 9, core.Epoch(), known_dst, 3, kRuleAB, 1, nullptr, 0),
              "known-endpoint snapshot configures");
        P2PRelayTransport::SendPlan known{};
        Check(core.PrepareSend(kAddrB, kPortB, 5001, &known) && known.dst_member == kB &&
                  known.relay_member == kC,
              "the rule also matches the member once its endpoint is known");

        // Two members behind one address and no port: not attributable, so never relayed.
        const MemberEntry ambiguous[] = {
            Member(kA, kAddrA, kPortA, false),
            Member(kC, kAddrC, kPortC, true),
            Member(kB, kAddrB, 0, false),
            Member(7, kAddrB, 0, false),
        };
        Core ambiguous_core;
        Check(ambiguous_core.Configure(kA, 9, ambiguous_core.Epoch(), ambiguous, 4, kRuleAB, 1,
                                       nullptr, 0),
              "ambiguous-address snapshot configures");
        P2PRelayTransport::SendPlan no_plan{};
        Check(!ambiguous_core.PrepareSend(kAddrB, 0, 5002, &no_plan),
              "an address shared by two members is refused, not guessed");

        // Relay leg: the destination is active but its endpoint is unknown in this snapshot.
        // There is nothing to send to; the frame is dropped rather than broadcast.
        const MemberEntry relay_zero_dst[] = {
            Member(kA, kAddrA, kPortA, true),
            Member(kC, kAddrC, kPortC, true),
            Member(kB, kAddrB, 0, true),
        };
        Core relay_core;
        Check(relay_core.Configure(kC, 9, relay_core.Epoch(), relay_zero_dst, 3, nullptr, 0,
                                   kGrantAB, 1),
              "relay port-0 destination snapshot configures");
        const auto wire = Wire(Frame(kA, kB, kC));
        const auto unroutable = relay_core.Handle(Frame(kA, kB, kC), kGameVPort, wire.data(),
                                                  wire.size(), kAddrA, kPortA, 7000);
        Check(unroutable.kind == Result::Kind::kDrop,
              "an active destination without any endpoint is not a forward target");
    }

    // ---- epoch: stale snapshots are refused -------------------------------------------
    {
        Core epoch_core;
        const auto first = epoch_core.Epoch();
        Check(epoch_core.Configure(kA, 1, first, kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "first snapshot accepted");
        epoch_core.Clear(); // Reset / Start / Stop do the same
        const auto cleared = epoch_core.Epoch();
        Check(cleared > first, "clear bumps the epoch monotonically");
        Check(!epoch_core.Configure(kA, 1, first, kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "a snapshot from before Clear/Reset is refused");
        Check(epoch_core.Configure(kA, 1, cleared, kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "the post-clear snapshot is accepted");

        // Context destroy: another Clear, and the pre-destroy snapshot is refused.
        epoch_core.Clear();
        Check(!epoch_core.Configure(kA, 1, cleared, kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "a snapshot built before context destroy is refused");

        // A new context installs with the epoch it reads after the destroy.
        Core new_context;
        Check(new_context.Epoch() != 0, "a new context starts at a non-zero epoch");
        Check(!new_context.Configure(kA, 1, cleared, kBlocked, 3, kRuleAB, 1, kGrantAB, 1),
              "an old-context snapshot does not install in a new context");
        Check(!epoch_core.Configure(kA, 1, epoch_core.Epoch() - 1, kBlocked, 3, kRuleAB, 1,
                                    kGrantAB, 1),
              "any epoch other than the current one is refused");
    }

    // ---- validate before rate; junk destinations do not consume slots ------------------
    {
        Core rate_core;
        Check(rate_core.Configure(kC, 9, rate_core.Epoch(), kRelayView, 3, nullptr, 0, kGrantAB,
                                  1),
              "relay snapshot configures");
        const auto good_frame = Wire(Frame(kA, kB, kC));
        // 64 junk destinations: each is rejected by DecideRoute before taking a rate slot.
        for (std::uint16_t i = 0; i < 64; ++i) {
            Header junk = Frame(kA, static_cast<std::uint16_t>(100 + i), kC);
            const auto wire = Wire(junk);
            const auto r = rate_core.Handle(junk, kGameVPort, wire.data(), wire.size(), kAddrA,
                                            kPortA, 7000);
            Check(r.kind == Result::Kind::kDrop, "junk destination is dropped");
        }
        // A legitimate forward still works after the junk burst.
        const auto good = rate_core.Handle(Frame(kA, kB, kC), kGameVPort, good_frame.data(),
                                           good_frame.size(), kAddrA, kPortA, 7000);
        Check(good.kind == Result::Kind::kForward, "valid forward survives the junk burst");

        // Per-pair cap: the first forward + 249 more fit in the same second.
        int forwarded = 1;
        for (int i = 0; i < 300; ++i) {
            const auto r = rate_core.Handle(Frame(kA, kB, kC), kGameVPort, good_frame.data(),
                                            good_frame.size(), kAddrA, kPortA, 7000);
            if (r.kind == Result::Kind::kForward) {
                ++forwarded;
            }
        }
        Check(forwarded == static_cast<int>(kPairRatePerSecond),
              "exactly one second's per-pair cap is forwarded");
        const auto next = rate_core.Handle(Frame(kA, kB, kC), kGameVPort, good_frame.data(),
                                           good_frame.size(), kAddrA, kPortA, 8001);
        Check(next.kind == Result::Kind::kForward, "the next second allows forwarding again");
    }

    // ---- delivery uses the snapshot endpoint; cleared grants authorise nothing --------
    {
        Core deliver_core;
        Check(deliver_core.Configure(kB, 9, deliver_core.Epoch(), kRelayView, 3, nullptr, 0,
                                     kGrantAB, 1),
              "destination snapshot configures");
        Header header = Frame(kA, kB, kC);
        header.src_addr_nbo = 0xDEADBEEF; // the header endpoint deliberately differs
        const auto frame = Wire(header);
        const auto r = deliver_core.Handle(header, kGameVPort, frame.data(), frame.size(),
                                           kAddrC, kPortC, 9000);
        Check(r.kind == Result::Kind::kDeliver, "destination delivers a granted frame");
        Check(r.delivery.src_addr_nbo == kAddrA && r.delivery.src_port_nbo == kPortA,
              "delivery presents the snapshot endpoint, not the header value");
        Check(r.delivery.src_vport == header.src_vport && r.delivery.dest_vport == kGameVPort,
              "delivery keeps the game vports");
        std::uint16_t ev_member = 0;
        std::uint16_t ev_relay = 0;
        Check(deliver_core.TakeDeliveryEvent(&ev_member, &ev_relay) && ev_member == kA &&
                  ev_relay == kC,
              "a delivery event names the source and relay");

        // Reserved vports never reach delivery.
        const auto reserved = deliver_core.Handle(header, 0xFFFF, frame.data(), frame.size(),
                                                   kAddrC, kPortC, 9000);
        Check(reserved.kind == Result::Kind::kDrop, "signaling vport is rejected");

        deliver_core.Clear();
        const auto stale = deliver_core.Handle(header, kGameVPort, frame.data(), frame.size(),
                                               kAddrC, kPortC, 9100);
        Check(stale.kind == Result::Kind::kDrop, "after teardown the old grant authorises nothing");
    }

    if (failures == 0) {
        std::printf("p2p-relay-transport: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
