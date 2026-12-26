// SPDX-License-Identifier: GPL-2.0-or-later
//
// The relay state machine: snapshot, epoch, rate tables and the receive decision. Kept free of
// sockets and emulator code so the production logic used by P2PTransport can be exercised by a
// transport-level test harness. The caller (P2PTransport) owns the mutex, performs the sendto and
// hands the Delivery to DeliverLocal.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "p2p_relay_policy.h"

namespace P2PRelayTransport {

struct SendPlan {
    bool ok = false;
    std::uint16_t dst_member = 0;
    std::uint16_t relay_member = 0;
    std::uint32_t addr_nbo = 0;
    std::uint16_t port_nbo = 0;
    // Why no relay plan was produced. kNoRule/kDirectActive mean "correctly sent direct", the
    // others mean a pair that needs the relay could not use it and the datagram is lost.
    P2PRelayPolicy::DropReason refusal = P2PRelayPolicy::DropReason::kNone;
};

struct Result {
    enum class Kind : std::uint8_t { kDrop = 0, kDeliver = 1, kForward = 2 };
    Kind kind = Kind::kDrop;
    P2PRelayPolicy::Delivery delivery{};
    std::uint32_t addr_nbo = 0; // forward target
    std::uint16_t port_nbo = 0;
    // Why a frame was dropped (kNone on deliver/forward), so the transport can count it per peer.
    P2PRelayPolicy::DropReason reason = P2PRelayPolicy::DropReason::kNone;
    std::uint16_t peer = 0; // the other member of the pair, for per-peer accounting
};

class Core {
public:
    Core() = default;

    // The transport-scoped epoch: monotonic, starts at 1, never returns to 0. Clear() (and the
    // transport's Start/Stop and a context destroy, which call it) invalidates every snapshot.
    std::uint64_t Epoch() const {
        return epoch_;
    }

    bool Configure(std::uint16_t self_member, std::uint64_t room_id, std::uint64_t epoch,
                   const P2PRelayPolicy::MemberEntry* members, std::size_t member_count,
                   const P2PRelayPolicy::RuleEntry* rules, std::size_t rule_count,
                   const P2PRelayPolicy::GrantEntry* grants, std::size_t grant_count) {
        if (!P2PRelayPolicy::AcceptGeneration(epoch_, epoch)) {
            return false; // a snapshot built before a clear/reset/restart is not installable
        }
        self_member_ = self_member;
        room_id_ = room_id;
        members_.assign(members, members + member_count);
        rules_.assign(rules, rules + rule_count);
        grants_.assign(grants, grants + grant_count);
        // A snapshot boundary resets the one-second windows and drops every key from the previous
        // room/member set, so junk keys cannot poison a later room.
        forward_rates_.Clear();
        control_forward_rates_.Clear();
        send_rates_.Clear();
        control_send_rates_.Clear();
        global_rate_ = {};
        global_control_rate_ = {};
        return true;
    }

    // Invalidate every snapshot in flight without dropping the tables (a roster change bumps
    // this before the freshly-built snapshot is installed with the new epoch).
    void BumpEpoch() {
        ++epoch_;
    }

    void Clear() {
        ++epoch_; // never 0, and any snapshot built before this is stale
        self_member_ = 0;
        room_id_ = 0;
        members_.clear();
        rules_.clear();
        grants_.clear();
        forward_rates_.Clear();
        control_forward_rates_.Clear();
        send_rates_.Clear();
        control_send_rates_.Clear();
        global_rate_ = {};
        global_control_rate_ = {};
        delivered_from_ = 0;
        delivered_via_ = 0;
        sent_dst_ = 0;
        sent_relay_ = 0;
    }

    P2PRelayPolicy::Snapshot Snapshot() const {
        P2PRelayPolicy::Snapshot snapshot{};
        snapshot.self_member = self_member_;
        snapshot.members = members_.data();
        snapshot.member_count = members_.size();
        snapshot.rules = rules_.data();
        snapshot.rule_count = rules_.size();
        snapshot.grants = grants_.data();
        snapshot.grant_count = grants_.size();
        return snapshot;
    }

    // Game traffic for a member: a direct link always wins over an installed rule.
    bool PrepareSend(std::uint32_t dest_addr_nbo, std::uint16_t dest_port_nbo,
                     std::int64_t now_ms, SendPlan* out) {
        return PrepareRoute(dest_addr_nbo, dest_port_nbo, now_ms, send_rates_,
                            P2PRelayPolicy::kPairRatePerSecond, out);
    }

    // A reverse request (the ordered plane's 4-byte NACK) for a member. It rides the same pair
    // route and the same authority as that pair's game traffic - the destination installed the
    // grant for this direction, and the relay only ever forwards one frame per frame - and it is
    // capped at the window's spare (see kControlRatePerSecond). A direct pair never uses it: the
    // direct NACK is the baseline.
    bool PrepareControlSend(std::uint32_t dest_addr_nbo, std::uint16_t dest_port_nbo,
                            std::int64_t now_ms, SendPlan* out) {
        return PrepareRoute(dest_addr_nbo, dest_port_nbo, now_ms, control_send_rates_,
                            P2PRelayPolicy::kControlRatePerSecond, out);
    }

    Result Handle(const P2PRelayPolicy::Header& header, std::uint16_t dest_vport,
                  const std::uint8_t* frame, std::size_t frame_size, std::uint32_t from_addr_nbo,
                  std::uint16_t from_port_nbo, std::int64_t now_ms) {
        Result result{};
        const auto snapshot = Snapshot();
        // A relayed body is always one framed input message: [u16 ordinal][u16 flags][body].
        // A body shorter than that frame is neither a message nor a request, and the relay plane
        // has no raw fallback (the direct plane's pre-compat behaviour is not a relay path), so
        // it is refused here rather than handed to the guest or forwarded.
        if (frame_size < P2PRelayPolicy::kRelayBodyOffset + P2PRelayPolicy::kControlBodyBytes) {
            result.reason = P2PRelayPolicy::DropReason::kShortBody;
            result.peer = header.dst_member == snapshot.self_member ? header.src_member
                                                                    : header.dst_member;
            return result;
        }
        // The only control body the relay plane may carry is the ordered plane's 4-byte NACK. A
        // body that claims to be one in any other shape (an extra payload, another flag) is
        // refused before it is forwarded or delivered, so the control route can never become a
        // payload route. The destination repeats this check on its own copy: neither trusts the
        // other's validation.
        if (P2PRelayPolicy::IsMalformedControlFrame(frame, frame_size)) {
            result.reason = P2PRelayPolicy::DropReason::kBadControl;
            result.peer = header.dst_member == snapshot.self_member ? header.src_member
                                                                    : header.dst_member;
            return result;
        }
        // Validate source, grant and destination before taking any rate slot.
        const auto route = P2PRelayPolicy::DecideRoute(
            snapshot, header, dest_vport, header.src_vport, from_addr_nbo, from_port_nbo,
            /*rate_ok=*/true, &result.reason);
        if (route == P2PRelayPolicy::Route::kDeliver) {
            if (P2PRelayPolicy::PlanDelivery(snapshot, header, dest_vport, frame, frame_size,
                                             &result.delivery)) {
                result.kind = Result::Kind::kDeliver;
                delivered_from_ = header.src_member;
                delivered_via_ = header.relay_member;
            } else {
                result.reason = P2PRelayPolicy::DropReason::kDeliveryPlan;
                result.peer = header.src_member;
            }
            return result;
        }
        if (route != P2PRelayPolicy::Route::kForward) {
            // Attribute the drop to the other member of the pair when the header names one, so
            // the transport can report "member X: N dropped for reason Y".
            result.peer = header.dst_member == snapshot.self_member ? header.src_member
                                                                    : header.dst_member;
            return result;
        }
        const auto* from =
            P2PRelayPolicy::FindMemberByEndpoint(snapshot, from_addr_nbo, from_port_nbo);
        const auto* dst = P2PRelayPolicy::FindMemberById(snapshot, header.dst_member);
        if (from == nullptr || dst == nullptr || dst->addr_nbo == 0 || dst->port_nbo == 0) {
            result.reason = P2PRelayPolicy::DropReason::kDstNoEndpoint;
            result.peer = header.dst_member;
            return result;
        }
        // Only a frame that will actually be forwarded consumes the budget, keyed on the
        // authenticated sender and the validated destination.
        const std::uint32_t key = (static_cast<std::uint32_t>(from->id) << 16) | dst->id;
        // Budget order matters (F2): the pair's own window first, then the global control
        // reservation for a request, then the shared global window. Each check only runs when
        // the previous one passed, so a frame that is over its own pair's share spends nothing
        // global (one flooding pair cannot eat the shared window) and a request that is over the
        // reservation takes nothing from data: data always keeps at least 400/s of the 600/s.
        const bool control = P2PRelayPolicy::IsControlFrameShape(frame, frame_size);
        if (!(control ? control_forward_rates_ : forward_rates_)
                 .Take(key, now_ms,
                       control ? P2PRelayPolicy::kControlRatePerSecond
                               : P2PRelayPolicy::kPairRatePerSecond) ||
            (control && !P2PRelayPolicy::AllowRate(global_control_rate_, now_ms,
                                                   P2PRelayPolicy::kGlobalControlRatePerSecond)) ||
            !P2PRelayPolicy::AllowRate(global_rate_, now_ms,
                                       P2PRelayPolicy::kGlobalRatePerSecond)) {
            // The relay's own budget refused a frame the source had already sent: a real,
            // otherwise silent, loss that only the relayed path has.
            result.reason = P2PRelayPolicy::DropReason::kBudget;
            result.peer = header.dst_member;
            return result;
        }
        result.kind = Result::Kind::kForward;
        result.addr_nbo = dst->addr_nbo;
        result.port_nbo = dst->port_nbo;
        return result;
    }

    bool TakeDeliveryEvent(std::uint16_t* member, std::uint16_t* relay) {
        const std::uint16_t from = delivered_from_;
        if (from == 0) {
            return false;
        }
        *member = from;
        *relay = delivered_via_;
        delivered_from_ = 0;
        delivered_via_ = 0;
        return true;
    }

    bool TakeSendEvent(std::uint16_t* dst_member, std::uint16_t* relay) {
        const std::uint16_t dst = sent_dst_;
        if (dst == 0) {
            return false;
        }
        *dst_member = dst;
        *relay = sent_relay_;
        sent_dst_ = 0;
        sent_relay_ = 0;
        return true;
    }

    void RecordSend(std::uint16_t dst_member, std::uint16_t relay) {
        sent_dst_ = dst_member;
        sent_relay_ = relay;
    }

private:
    // The one route decision both send paths use. `rates` is the window the caller's traffic is
    // charged to (game data or reverse control), so the two never take each other's budget, and
    // `per_second` is the cap of that class (kControlRatePerSecond for a reverse request).
    bool PrepareRoute(std::uint32_t dest_addr_nbo, std::uint16_t dest_port_nbo,
                      std::int64_t now_ms, P2PRelayPolicy::RateTable<32>& rates,
                      std::uint32_t per_second, SendPlan* out) {
        out->ok = false;
        out->refusal = P2PRelayPolicy::DropReason::kNone;
        if (self_member_ == 0 || dest_addr_nbo == 0) {
            out->refusal = P2PRelayPolicy::DropReason::kUnknownSource;
            return false;
        }
        const auto snapshot = Snapshot();
        // The game may address a member by an endpoint that is not complete: a member published
        // with UDP port 0 still has an installed rule for the pair, and its member id (not the
        // port) is what the relay header needs. MatchRuleDestination refuses to guess when the
        // address alone does not identify exactly one member.
        std::uint16_t dst_id = 0;
        if (!P2PRelayPolicy::MatchRuleDestination(snapshot, dest_addr_nbo, dest_port_nbo,
                                                  &dst_id)) {
            out->refusal = P2PRelayPolicy::DropReason::kUnknownSource;
            return false;
        }
        const auto* dst = P2PRelayPolicy::FindMemberById(snapshot, dst_id);
        if (dst == nullptr || dst->id == self_member_) {
            out->refusal = P2PRelayPolicy::DropReason::kDstInactive;
            return false;
        }
        out->dst_member = dst->id;
        if (dst->active) {
            // The pair is direct: the relay is not needed and the caller sends direct.
            out->refusal = P2PRelayPolicy::DropReason::kDirectActive;
            return false;
        }
        const std::uint16_t via = P2PRelayPolicy::OutboundRelay(snapshot, dst->id);
        if (via == 0) {
            out->refusal = P2PRelayPolicy::DropReason::kNoRule;
            return false;
        }
        out->relay_member = via;
        const auto* relay = P2PRelayPolicy::FindMemberById(snapshot, via);
        if (relay == nullptr || !relay->active) {
            out->refusal = P2PRelayPolicy::DropReason::kRelayInactive;
            return false;
        }
        if (relay->addr_nbo == 0 || relay->port_nbo == 0) {
            out->refusal = P2PRelayPolicy::DropReason::kDstNoEndpoint;
            return false;
        }
        if (!rates.Take(dst->id, now_ms, per_second)) {
            out->refusal = P2PRelayPolicy::DropReason::kBudget;
            return false;
        }
        out->ok = true;
        out->dst_member = dst->id;
        out->relay_member = via;
        out->addr_nbo = relay->addr_nbo;
        out->port_nbo = relay->port_nbo;
        return true;
    }

    std::uint64_t epoch_ = 1;
    std::uint16_t self_member_ = 0;
    std::uint64_t room_id_ = 0;
    std::vector<P2PRelayPolicy::MemberEntry> members_;
    std::vector<P2PRelayPolicy::RuleEntry> rules_;
    std::vector<P2PRelayPolicy::GrantEntry> grants_;
    P2PRelayPolicy::RateTable<64> forward_rates_;
    // Reverse requests forwarded by this relay, charged separately from the game data of the
    // same pair (see Handle): the request flood must not take the window the answers need.
    P2PRelayPolicy::RateTable<64> control_forward_rates_;
    P2PRelayPolicy::RateTable<32> send_rates_;
    // Reverse requests: their own send window per destination member, so a blackout recovery
    // never spends the game stream's pair budget (and vice versa).
    P2PRelayPolicy::RateTable<32> control_send_rates_;
    P2PRelayPolicy::RateWindow global_rate_{};
    // The control share of the shared global window (F2): a request may never take more than
    // kGlobalControlRatePerSecond of the 600/s, so the answers (data) keep at least 400/s even
    // with several relayed pairs recovering at once.
    P2PRelayPolicy::RateWindow global_control_rate_{};
    std::uint16_t delivered_from_ = 0;
    std::uint16_t delivered_via_ = 0;
    std::uint16_t sent_dst_ = 0;
    std::uint16_t sent_relay_ = 0;
};

} // namespace P2PRelayTransport
