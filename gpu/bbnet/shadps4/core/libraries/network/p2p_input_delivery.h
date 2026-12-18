// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project

#pragma once

// Transactional admission for the ordered input plane.
//
// The ordered channel may advance its cursor only after the complete prefix it releases has
// been accepted by the target game-socket queue, in order, with no eviction, and inside the
// process-wide byte budget. This file owns that policy and the transaction itself; the product
// (p2p_sockets.cpp) and the host tests compile and call the same code, so a test cannot pass
// while the plan, the reserve, the no-evict push or the commit count is wrong.
//
// The lock that makes the plan and the push one transaction belongs to the caller:
//   product: registry_mutex -> input_mutex -> receive_mutex (the socket sink's lock)
//   test:    its own sink lock / single thread
// PlanPrefix() is pure and is re-run by the sink under that lock before anything is pushed.
//
// No payload is ever written to the guest by this file. The sink owns the queue; the channel
// owns the cursor; this file is the only place that decides how many released payloads may be
// committed together.

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "p2p_input_channel.h"
#include "p2p_queue.h"

namespace Libraries::Net::P2PInputDelivery {

enum class Result : std::uint8_t {
    Ok = 0,
    Closed = 1,
    QueueFull = 2,
    BudgetFull = 3,
    Oversize = 4,
    Error = 5,
};

// Stable names for the rate-limited refusal log; never address, port or payload data.
const char* Name(Result result);

// One ordered channel. The direct path keys on the observed source endpoint; the relay path keys
// on the advertised source the relay header carries, which is also the key the origin's send slot
// used. vport is the *destination* game vport.
struct Key {
    std::uint32_t addr = 0;
    std::uint16_t port = 0;
    std::uint16_t vport = 0;

    bool operator==(const Key&) const = default;

    struct Hash {
        std::size_t operator()(const Key& key) const noexcept {
            std::size_t h = static_cast<std::size_t>(key.addr) * 0x9e3779b1u;
            h ^= static_cast<std::size_t>(key.port) * 0x85ebca6bu;
            h ^= static_cast<std::size_t>(key.vport) * 0xc2b2ae35u;
            return h ^ (h >> 16);
        }
    };
};

inline Key DirectKey(std::uint32_t observed_addr_nbo, std::uint16_t observed_port_nbo,
                     std::uint16_t dest_vport_nbo) {
    return Key{observed_addr_nbo, observed_port_nbo, dest_vport_nbo};
}

inline Key RelayKey(std::uint32_t advertised_src_addr_nbo, std::uint16_t advertised_src_port_nbo,
                    std::uint16_t dest_vport_nbo) {
    return Key{advertised_src_addr_nbo, advertised_src_port_nbo, dest_vport_nbo};
}

struct Limits {
    std::size_t packets = 0;      // per-socket packet cap
    std::size_t bytes = 0;        // per-socket byte cap
    std::size_t budget_limit = 0; // process-wide charged-byte cap
};

struct State {
    std::size_t packets = 0;    // queued packets on this socket
    std::size_t bytes = 0;      // queued bytes on this socket
    std::size_t budget_used = 0; // charged bytes across game sockets
    bool open = true;
};

struct Plan {
    Result result = Result::Closed;
    std::size_t accepted = 0; // prefix length that fits, 1..sizes.size() when Ok
    std::size_t bytes = 0;    // total bytes of that prefix
};

// Largest prefix of `sizes` that fits with no eviction and inside the budget. Pure.
Plan PlanPrefix(const Limits& limits, const State& state, const std::vector<std::size_t>& sizes);

// The queue side of one socket. Implementations must make PushPrefix one operation under the
// socket's receive lock: re-plan against the current state, reserve the exact bytes, push the
// prefix with no eviction, commit the reservation. Nothing may be evicted from an existing
// queue entry.
class Sink {
public:
    virtual ~Sink() = default;
    virtual Limits GetLimits() const = 0;
    virtual State GetState() const = 0;
    // `payloads` is already the plan's prefix. Pushes exactly that prefix or nothing; `accepted`
    // is the number pushed (0 on failure). No eviction is allowed.
    virtual Result PushPrefix(std::vector<std::vector<std::uint8_t>>&& payloads,
                              std::size_t* accepted) = 0;
};

// Plans the largest admissible prefix and pushes it. On Ok, *accepted is 1..payloads.size()
// (the sink may trim it); on any failure, *accepted is 0 and nothing was pushed.
Result Admit(Sink& sink, std::vector<std::vector<std::uint8_t>>&& payloads,
             std::size_t* accepted);

// The actual socket-side transaction, shared by P2PSocket::TryEnqueueInputBatch and the tests.
// The caller holds the lock that guards `queue` (the socket's receive_mutex, or a test's single
// thread). It re-plans against the live queue/budget state, reserves the exact bytes, pushes the
// prefix with no eviction, and commits the reservation only after the push succeeded.
template <typename Packet>
Result PushQueueBatch(P2PBoundedQueue<Packet>& queue, P2PByteBudget& budget,
                      std::vector<Packet>&& packets, std::vector<std::size_t>&& sizes,
                      std::size_t* accepted) {
    if (accepted == nullptr) {
        return Result::Error;
    }
    *accepted = 0;
    if (packets.empty() || packets.size() != sizes.size()) {
        return Result::Error;
    }
    const Limits limits{queue.Limits().max_packets, queue.Limits().max_bytes, budget.Limit()};
    const State state{queue.Size(), queue.Bytes(), budget.Used(), true};
    const Plan plan = PlanPrefix(limits, state, sizes);
    if (plan.result != Result::Ok || plan.accepted == 0) {
        return plan.result;
    }
    if (plan.accepted < packets.size()) {
        packets.resize(plan.accepted);
        sizes.resize(plan.accepted);
    }
    auto reservation = budget.Reserve(plan.bytes);
    if (!reservation.Active()) {
        return Result::BudgetFull;
    }
    if (!queue.PushBatchNoEvict(std::move(packets), sizes)) {
        return Result::Error; // the reservation releases on return
    }
    reservation.Commit();
    *accepted = plan.accepted;
    return Result::Ok;
}

// The actual callback wiring: the real Receiver builds the candidate batch, Admit pushes the
// prefix, and only then does the Receiver advance. `out` is empty for the callback path; the
// committed count is in `out.accepted`, and `out.nack` carries any head/partial request.
P2PInputChannel::Delivery Deliver(P2PInputChannel::Receiver& receiver, std::uint16_t ordinal,
                                  std::uint16_t flags, const std::uint8_t* data,
                                  std::size_t len, std::uint64_t now_ms, Sink& sink);

} // namespace Libraries::Net::P2PInputDelivery
