// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project

#include "p2p_input_delivery.h"

#include <algorithm>

namespace Libraries::Net::P2PInputDelivery {

const char* Name(Result result) {
    switch (result) {
    case Result::Ok:
        return "ok";
    case Result::Closed:
        return "closed";
    case Result::QueueFull:
        return "queue_full";
    case Result::BudgetFull:
        return "budget_full";
    case Result::Oversize:
        return "oversize";
    case Result::Error:
        break;
    }
    return "error";
}

Plan PlanPrefix(const Limits& limits, const State& state,
                const std::vector<std::size_t>& sizes) {
    Plan plan{};
    if (!state.open) {
        plan.result = Result::Closed;
        return plan;
    }
    if (state.packets > limits.packets || state.bytes > limits.bytes ||
        state.budget_used > limits.budget_limit) {
        plan.result = Result::Error;
        return plan;
    }
    const std::size_t room_packets = limits.packets - state.packets;
    const std::size_t room_bytes = limits.bytes - state.bytes;
    const std::size_t room_budget = limits.budget_limit - state.budget_used;

    enum class Stop { None, Packets, Bytes, Budget, Oversize };
    Stop stop = Stop::None;
    std::size_t accepted = 0;
    std::size_t total = 0;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const std::size_t bytes = sizes[i];
        if (bytes > limits.bytes) {
            stop = Stop::Oversize;
            break;
        }
        if (i >= room_packets) {
            stop = Stop::Packets;
            break;
        }
        if (total > room_bytes || bytes > room_bytes - total) {
            stop = Stop::Bytes;
            break;
        }
        if (total > room_budget || bytes > room_budget - total) {
            stop = Stop::Budget;
            break;
        }
        total += bytes;
        ++accepted;
    }
    if (accepted == 0) {
        switch (stop) {
        case Stop::Budget:
            plan.result = Result::BudgetFull;
            break;
        case Stop::Oversize:
            plan.result = Result::Oversize;
            break;
        case Stop::Packets:
        case Stop::Bytes:
        case Stop::None:
        default:
            plan.result = Result::QueueFull;
            break;
        }
        return plan;
    }
    plan.result = Result::Ok;
    plan.accepted = accepted;
    plan.bytes = total;
    return plan;
}

Result Admit(Sink& sink, std::vector<std::vector<std::uint8_t>>&& payloads,
             std::size_t* accepted) {
    if (accepted == nullptr) {
        return Result::Error;
    }
    *accepted = 0;
    if (payloads.empty()) {
        return Result::Ok;
    }
    std::vector<std::size_t> sizes;
    sizes.reserve(payloads.size());
    for (const std::vector<std::uint8_t>& payload : payloads) {
        sizes.push_back(payload.size());
    }
    const Plan plan = PlanPrefix(sink.GetLimits(), sink.GetState(), sizes);
    if (plan.result != Result::Ok || plan.accepted == 0) {
        return plan.result;
    }
    std::vector<std::vector<std::uint8_t>> prefix;
    prefix.reserve(plan.accepted);
    for (std::size_t i = 0; i < plan.accepted; ++i) {
        prefix.push_back(std::move(payloads[i]));
    }
    std::size_t pushed = 0;
    const Result result = sink.PushPrefix(std::move(prefix), &pushed);
    if (result != Result::Ok || pushed == 0) {
        return result == Result::Ok ? Result::Error : result;
    }
    *accepted = pushed;
    return Result::Ok;
}

P2PInputChannel::Delivery Deliver(P2PInputChannel::Receiver& receiver, std::uint16_t ordinal,
                                  std::uint16_t flags, const std::uint8_t* data,
                                  std::size_t len, std::uint64_t now_ms, Sink& sink) {
    auto admit = [&](const std::vector<P2PInputChannel::Delivered>& batch,
                     std::size_t& accepted) -> int {
        std::size_t pushed = 0;
        Result result = Result::Error;
        try {
            std::vector<std::vector<std::uint8_t>> payloads;
            payloads.reserve(batch.size());
            for (const P2PInputChannel::Delivered& item : batch) {
                payloads.push_back(item.bytes);
            }
            result = Admit(sink, std::move(payloads), &pushed);
        } catch (...) {
            // Nothing was pushed: the sink's push is the last fallible step and it either
            // returned or rolled back. Report a refusal so the channel keeps its cursor.
            result = Result::Error;
            pushed = 0;
        }
        if (result == Result::Ok && pushed != 0) {
            accepted = pushed;
            return 0;
        }
        accepted = 0;
        return static_cast<int>(result == Result::Ok ? Result::Error : result);
    };
    return receiver.OnData(ordinal, flags, data, len, now_ms, admit);
}

} // namespace Libraries::Net::P2PInputDelivery
