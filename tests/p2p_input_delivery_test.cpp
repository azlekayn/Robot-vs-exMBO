// SPDX-License-Identifier: GPL-2.0-or-later
//
// Queue-admission gate for the ordered input plane (DEDUPE-BOUNDARY-AUDIT T1/T3).
//
// The product rule is: the receiver may advance `expected_`/`delivered` only for the exact
// prefix that the target game socket accepted, in order, with no eviction and inside the
// process-wide byte budget. This test drives the *same* translation unit the product compiles
// (p2p_input_delivery.h/.cpp) against the real P2PBoundedQueue and P2PByteBudget, so it fails if
// the plan, the reserve, the no-evict push or the commit order is wrong:
//
//   * PlanPrefix() boundary cases (packets, socket bytes, global budget, oversize, closed);
//   * PushQueueBatch(): real queue + real budget, prefix admission, a refused batch pushes
//     nothing, a refused batch consumes no budget, nothing already queued is evicted;
//   * the real byte cap: 1 MiB payloads make the 8 MiB socket byte room (not the packet room)
//     the binding limit, including a partial prefix and a retry after the guest read;
//   * a 1025-payload release at the real 1024-packet cap: prefix commit, one held head, retry;
//   * raw/mirror/self traffic through the EnqueuePacket sequence (reserve -> no-evict -> commit)
//     refuses a full socket instead of evicting a committed input key;
//   * Deliver(): the real Receiver callback path. A refusal keeps expected_ unchanged, a
//     partial prefix advances it by exactly the accepted count, the held head is requested
//     again and a fresh copy retries it, and every key reaches the queue once and in order.
//
// The only local object is the sink wrapper: it is the same PushQueueBatch() the product calls
// from P2PSocket::TryEnqueueInputBatch, with a real queue and a real budget. PushRaw() mirrors
// P2PSocket::EnqueuePacket's reserve/no-evict/commit sequence for raw/mirror/self traffic. The
// product's registry/input lock scopes, the P2PSocket adapter and the relay transport are product
// glue, not covered here; this test covers the shared transaction under the caller's lock.
// Draining releases the budget exactly like P2PSocket::GetSocketData does.
//
// Deterministic: no sockets, no threads, no wall clock, synthetic payloads only.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "p2p_input_channel.h"
#include "p2p_input_delivery.h"
#include "p2p_queue.h"

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u64 = std::uint64_t;
namespace Adm = Libraries::Net::P2PInputDelivery;
namespace Channel = Libraries::Net::P2PInputChannel;
using Libraries::Net::P2PBoundedQueue;
using Libraries::Net::P2PByteBudget;
using Libraries::Net::P2PQueueLimits;

int failures = 0;
int checks = 0;

void Check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

std::vector<u8> Payload(u16 ord, std::size_t n = 8) {
    std::vector<u8> bytes(n);
    for (std::size_t i = 0; i < n; ++i) {
        bytes[i] = static_cast<u8>(ord + i);
    }
    bytes[0] = static_cast<u8>(ord);
    bytes[1] = static_cast<u8>(ord >> 8);
    return bytes;
}
u16 PayloadOrd(const std::vector<u8>& bytes) {
    return static_cast<u16>(bytes.at(0) | (bytes.at(1) << 8));
}
std::vector<std::vector<u8>> Batch(std::initializer_list<u16> ords, std::size_t n = 8) {
    std::vector<std::vector<u8>> payloads;
    for (u16 ord : ords) {
        payloads.push_back(Payload(ord, n));
    }
    return payloads;
}

// The socket side of the product transaction: the real queue, the real budget, the shared
// PushQueueBatch(). `open` mirrors P2PSocket::valid for the closed-socket case.
class QueueSink final : public Adm::Sink {
public:
    QueueSink(P2PQueueLimits limits, std::size_t budget_bytes)
        : queue_(limits), budget_(budget_bytes) {}

    Adm::Limits GetLimits() const override {
        return Adm::Limits{queue_.Limits().max_packets, queue_.Limits().max_bytes,
                           budget_.Limit()};
    }
    Adm::State GetState() const override {
        return Adm::State{queue_.Size(), queue_.Bytes(), budget_.Used(), open};
    }
    Adm::Result PushPrefix(std::vector<std::vector<u8>>&& payloads,
                           std::size_t* accepted) override {
        std::vector<std::size_t> sizes;
        sizes.reserve(payloads.size());
        for (const std::vector<u8>& payload : payloads) {
            sizes.push_back(payload.size());
        }
        return Adm::PushQueueBatch(queue_, budget_, std::move(payloads), std::move(sizes),
                                   accepted);
    }

    // Exactly the guest read in P2PSocket::GetSocketData: pop and release the budget.
    void Pop() {
        if (queue_.Empty()) {
            return;
        }
        const std::size_t released = queue_.Front().size();
        queue_.PopFront();
        budget_.Release(released);
    }
    // Exactly P2PSocket::EnqueuePacket for non-input traffic: reserve, no-evict push, commit.
    bool PushRaw(std::vector<u8> payload) {
        const std::size_t bytes = payload.size();
        auto reservation = budget_.Reserve(bytes);
        if (!reservation.Active()) {
            return false;
        }
        if (!queue_.PushNoEvict(std::move(payload), bytes)) {
            return false;
        }
        reservation.Commit();
        return true;
    }
    std::vector<u16> Drain() {
        std::vector<u16> order;
        while (!queue_.Empty()) {
            order.push_back(PayloadOrd(queue_.Front()));
            Pop();
        }
        return order;
    }

    P2PBoundedQueue<std::vector<u8>>& Queue() {
        return queue_;
    }
    P2PByteBudget& Budget() {
        return budget_;
    }
    bool open = true;

private:
    P2PBoundedQueue<std::vector<u8>> queue_;
    P2PByteBudget budget_;
};

Channel::Delivery Feed(Channel::Receiver& receiver, QueueSink& sink, u16 ordinal, u64 now_ms) {
    const std::vector<u8> body = Payload(ordinal);
    return Adm::Deliver(receiver, ordinal, 0, body.data(), body.size(), now_ms, sink);
}

void TestPlanPrefix() {
    const Adm::Limits limits{3, 30, 100};
    Adm::State state{1, 10, 10, true};
    const std::vector<std::size_t> sizes{10, 10, 10};
    Adm::Plan plan = Adm::PlanPrefix(limits, state, sizes);
    Check(plan.result == Adm::Result::Ok, "plan: prefix fits");
    Check(plan.accepted == 2, "plan: packet room bounds the prefix");
    Check(plan.bytes == 20, "plan: prefix bytes");

    // Budget is the binding limit even though packets and socket bytes fit.
    state = Adm::State{0, 0, 10, true};
    plan = Adm::PlanPrefix(Adm::Limits{10, 100, 25}, state, sizes);
    Check(plan.result == Adm::Result::Ok && plan.accepted == 1,
          "plan: global budget bounds the prefix");

    state = Adm::State{0, 0, 25, true};
    plan = Adm::PlanPrefix(Adm::Limits{10, 100, 25}, state, sizes);
    Check(plan.result == Adm::Result::BudgetFull && plan.accepted == 0,
          "plan: exhausted budget refuses");

    state = Adm::State{0, 0, 0, true};
    plan = Adm::PlanPrefix(Adm::Limits{10, 8, 100}, state, {9});
    Check(plan.result == Adm::Result::Oversize && plan.accepted == 0,
          "plan: a payload larger than the socket refuses");

    state = Adm::State{0, 0, 0, false};
    plan = Adm::PlanPrefix(limits, state, sizes);
    Check(plan.result == Adm::Result::Closed && plan.accepted == 0,
          "plan: a closed sink refuses");

    state = Adm::State{3, 30, 0, true};
    plan = Adm::PlanPrefix(limits, state, sizes);
    Check(plan.result == Adm::Result::QueueFull && plan.accepted == 0,
          "plan: a full queue refuses");
}

void TestPushQueueBatchNoEvict() {
    QueueSink sink(P2PQueueLimits{3, 30}, 1000);
    std::size_t accepted = 0;

    // Two 10-byte packets fit and are committed in order.
    Adm::Result result = sink.PushPrefix(Batch({0, 1}, 10), &accepted);
    Check(result == Adm::Result::Ok && accepted == 2, "push: whole batch accepted");
    Check(sink.Queue().Size() == 2 && sink.Queue().Bytes() == 20, "push: queue accounting");
    Check(sink.Budget().Used() == 20, "push: budget charged once");

    // Only one of the next two fits: exactly that prefix is committed.
    result = sink.PushPrefix(Batch({2, 3}, 10), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1, "push: prefix admission");
    Check(sink.Queue().Size() == 3 && sink.Queue().Bytes() == 30, "push: queue at the packet cap");
    Check(sink.Budget().Used() == 30, "push: budget follows the prefix");

    // Full queue: the push is refused, the queued entries are untouched and no budget is spent.
    result = sink.PushPrefix(Batch({4}, 10), &accepted);
    Check(result == Adm::Result::QueueFull && accepted == 0, "push: full queue refuses");
    Check(sink.Queue().Size() == 3 && sink.Queue().Bytes() == 30, "push: refusal changes nothing");
    Check(sink.Budget().Used() == 30, "push: refusal spends no budget");
    Check(sink.Queue().Stats().evicted_packets == 0, "push: committed entries are never evicted");
    Check(sink.Drain() == std::vector<u16>({0, 1, 2}), "push: order preserved through refusal");
    Check(sink.Budget().Used() == 0, "push: guest read releases the budget");

    // The refused key is retryable once the guest drained a slot.
    result = sink.PushPrefix(Batch({3}, 10), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1, "push: retry after drain succeeds");
    Check(sink.Budget().Used() == 10, "push: retry is charged once");
    Check(sink.Drain() == std::vector<u16>({3}), "push: retried key is the queued one");
    Check(sink.Budget().Used() == 0, "push: drain releases the retried key");
}

void TestBudgetBoundary() {
    QueueSink sink(P2PQueueLimits{100, 1000}, 25);
    std::size_t accepted = 0;
    Check(sink.PushPrefix(Batch({0, 1}, 10), &accepted) == Adm::Result::Ok && accepted == 2,
          "budget: prefix within the process budget");
    Check(sink.Budget().Used() == 20, "budget: charged bytes");

    const Adm::Result result = sink.PushPrefix(Batch({2, 3}, 10), &accepted);
    Check(result == Adm::Result::BudgetFull && accepted == 0,
          "budget: exhausted budget refuses the batch");
    Check(sink.Queue().Size() == 2 && sink.Budget().Used() == 20,
          "budget: refusal changes nothing");
    Check(sink.Queue().Stats().evicted_packets == 0, "budget: no eviction");
    Check(sink.Drain() == std::vector<u16>({0, 1}), "budget: queued keys intact");
}

// T1: a refused key is never past expected_; a fresh copy retries it once.
void TestRefusedHeadRetries() {
    Channel::Receiver receiver;
    Channel::Sender sender;
    QueueSink sink(P2PQueueLimits{1, 64}, 1000);
    std::vector<u16> guest;

    const std::vector<u8> key0 = Payload(0);
    const std::vector<u8> key1 = Payload(1);
    u16 assigned = 0xFFFF;
    Check(sender.Assign(key0.data(), key0.size(), 0, assigned) && assigned == 0,
          "T1: sender assigns key 0");
    Check(sender.Assign(key1.data(), key1.size(), 0, assigned) && assigned == 1,
          "T1: sender assigns key 1");

    Channel::Delivery delivery = Feed(receiver, sink, 0, 0);
    Check(delivery.accepted == 1 && delivery.deliver.empty(),
          "T1: callback commits without handing the caller a copy");
    Check(receiver.Expected() == 1 && receiver.Stats().delivered == 1, "T1: expected advances");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    Check(guest.back() == 0, "T1: first key queued in order");

    // The socket is now full (one slot). Ordinal 1 is refused before any commit.
    delivery = Feed(receiver, sink, 1, 10);
    Check(delivery.admission_refused && delivery.accepted == 0,
          "T1: refused key commits nothing");
    Check(receiver.Expected() == 1, "T1: expected does not advance on refusal");
    Check(receiver.Stats().delivered == 1, "T1: delivered does not advance on refusal");
    Check(receiver.Stats().admission_refused == 1, "T1: refusal is counted");
    Check(delivery.admission_reason == static_cast<int>(Adm::Result::QueueFull),
          "T1: refusal is named");
    Check(!delivery.nack.empty() && delivery.nack.front() == 1,
          "T1: refusal requests the head again");
    Check(sink.Queue().Stats().evicted_packets == 0, "T1: nothing was evicted");
    Check(sink.Queue().Size() == 1, "T1: the queued key survived the refusal");

    // The guest reads key 0; the sender's retransmit of the requested ordinal is admitted.
    sink.Pop();
    std::vector<u8> resend;
    Check(sender.Retransmit(delivery.nack.front(), resend), "T1: sender has the key to resend");
    delivery = Adm::Deliver(receiver, delivery.nack.front(), 0, resend.data(), resend.size(),
                            20, sink);
    Check(!delivery.admission_refused && delivery.accepted == 1,
          "T1: retransmit admits the refused key");
    Check(receiver.Expected() == 2 && receiver.Stats().delivered == 2,
          "T1: expected advances only after the accept");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();

    Check(guest == std::vector<u16>({0, 1}), "T1: every key once, in order");
    Check(receiver.Stats().late_dropped == 0, "T1: no key became late");
    Check(receiver.Stats().duplicates == 0, "T1: no key was duplicated");
}

// T3: a saturated socket commits a prefix, holds the rest, and advances only by that prefix.
void TestPartialPrefixAdvances() {
    Channel::Receiver receiver;
    QueueSink sink(P2PQueueLimits{2, 64}, 1000);
    std::vector<u16> guest;

    Channel::Delivery delivery = Feed(receiver, sink, 0, 0);
    Check(delivery.accepted == 1, "T3: first key admitted");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop(); // guest read; two slots free again

    // Build a contiguous pending run above the missing head.
    for (u16 ord = 2; ord <= 5; ++ord) {
        delivery = Feed(receiver, sink, ord, 10 + ord);
        Check(delivery.reordered && !delivery.admission_refused, "T3: reordered key buffered");
    }
    Check(receiver.Pending() == 4 && receiver.Expected() == 1, "T3: four keys held, head missing");

    // [1,2,3,4,5] releases; only two packets fit.
    delivery = Feed(receiver, sink, 1, 20);
    Check(delivery.accepted == 2 && !delivery.admission_refused,
          "T3: partial prefix is committed");
    Check(receiver.Expected() == 3, "T3: expected advances by the prefix only");
    Check(receiver.Pending() == 3, "T3: the rest stays held");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();

    // The held head (3) is requested again even though it is buffered.
    delivery = receiver.OnTick(20 + Channel::Config{}.nack_retry_ms);
    bool head_requested = false;
    for (u16 ord : delivery.nack) {
        head_requested = head_requested || ord == 3;
    }
    Check(head_requested, "T3: the held head is requested by the tick");

    delivery = Feed(receiver, sink, 3, 60);
    Check(delivery.accepted == 2, "T3: fresh head retries the next prefix");
    Check(receiver.Expected() == 5, "T3: expected tracks the second prefix");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();

    delivery = Feed(receiver, sink, 5, 70);
    Check(delivery.accepted == 1 && receiver.Expected() == 6,
          "T3: the last held key is admitted");
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();

    Check(guest == std::vector<u16>({0, 1, 2, 3, 4, 5}),
          "T3: no loss, no duplicate, no reorder");
    Check(receiver.Stats().admission_refused == 0, "T3: no whole-batch refusal");
    Check(receiver.Stats().late_dropped == 0, "T3: nothing was late");
    Check(sink.Queue().Stats().evicted_packets == 0, "T3: nothing was evicted");
}

// The real product limits: an input key is refused when the 1024-packet game-socket FIFO is
// full, and is retryable after the guest drains one slot. No eviction.
void TestProductLimitReadStall() {
    QueueSink sink(Libraries::Net::kP2PSocketQueueLimits, Libraries::Net::kP2PGameQueueBytes);
    Channel::Receiver receiver;
    for (std::size_t i = 0; i < Libraries::Net::kP2PSocketQueueLimits.max_packets; ++i) {
        (void)sink.PushRaw(Payload(static_cast<u16>(i), 8));
    }
    Check(sink.Queue().Size() == Libraries::Net::kP2PSocketQueueLimits.max_packets,
          "read stall: the product FIFO is full");
    Check(!sink.PushRaw(Payload(0x7777)), "read stall: no-evict push refuses at the packet cap");
    Check(sink.Queue().Stats().evicted_packets == 0, "read stall: filling never evicted");

    Channel::Delivery delivery = Feed(receiver, sink, 0, 0);
    Check(delivery.admission_refused && delivery.accepted == 0,
          "read stall: input refused on a full FIFO");
    Check(delivery.admission_reason == static_cast<int>(Adm::Result::QueueFull),
          "read stall: named refusal");
    Check(receiver.Expected() == 0, "read stall: the cursor is untouched");

    sink.Pop(); // the guest reads one frame
    delivery = Feed(receiver, sink, 0, 10);
    Check(!delivery.admission_refused && delivery.accepted == 1,
          "read stall: the same key is admitted after the read");
    Check(receiver.Expected() == 1, "read stall: expected advances after the accept");
    Check(sink.Queue().Stats().evicted_packets == 0, "read stall: still no eviction");
}

// The process-wide budget is the binding limit: a full budget refuses, a release retries.
void TestBudgetExhaustion() {
    QueueSink sink(P2PQueueLimits{8, 64}, 8);
    Check(sink.PushRaw(Payload(0x7777)), "budget: the test budget is charged");
    Channel::Receiver receiver;
    Channel::Delivery delivery = Feed(receiver, sink, 0, 0);
    Check(delivery.admission_refused && delivery.accepted == 0,
          "budget: input refused by the aggregate budget");
    Check(delivery.admission_reason == static_cast<int>(Adm::Result::BudgetFull),
          "budget: named refusal");
    Check(receiver.Expected() == 0 && receiver.Stats().delivered == 0,
          "budget: the cursor is untouched");
    Check(sink.Queue().Stats().evicted_packets == 0, "budget: no eviction");

    sink.Pop();
    delivery = Feed(receiver, sink, 0, 10);
    Check(!delivery.admission_refused && delivery.accepted == 1,
          "budget: the release makes the retry fit");
    Check(receiver.Expected() == 1, "budget: expected advances after the accept");
}

// The relay plane keys the channel on the advertised source: its receiver is independent from
// the direct plane's, and a refusal on the relay key leaves the direct channel at ordinal 0.
void TestRelayKeyedDrive() {
    QueueSink sink(P2PQueueLimits{2, 64}, 1000);
    std::unordered_map<Adm::Key, Channel::Receiver, Adm::Key::Hash> channels;
    const Adm::Key direct = Adm::DirectKey(0x0100007f, 0x1111, 0x4000);
    const Adm::Key relay = Adm::RelayKey(0x0200007f, 0x2222, 0x4000);
    Channel::Receiver& relay_rx = channels[relay];

    const std::vector<u8> key0 = Payload(0);
    Channel::Delivery delivery = Adm::Deliver(relay_rx, 0, 0, key0.data(), key0.size(), 0, sink);
    Check(delivery.accepted == 1, "relay: first key admitted on the relay key");
    Check(sink.PushRaw(Payload(0x7777)), "relay: the second slot is taken by non-input traffic");

    const std::vector<u8> key1 = Payload(1);
    delivery = Adm::Deliver(relay_rx, 1, 0, key1.data(), key1.size(), 10, sink);
    Check(delivery.admission_refused && relay_rx.Expected() == 1,
          "relay: a full socket refuses without advancing");
    Check(channels[direct].Expected() == 0, "relay: the direct key is a separate channel");

    sink.Pop();
    sink.Pop();
    delivery = Adm::Deliver(relay_rx, 1, 0, key1.data(), key1.size(), 20, sink);
    Check(!delivery.admission_refused && delivery.accepted == 1,
          "relay: the retry is admitted on the relay key");
    Check(relay_rx.Expected() == 2, "relay: the relay channel advanced");
    Check(sink.Queue().Stats().evicted_packets == 0, "relay: no eviction");
}

// The real 8 MiB per-socket byte cap, not the packet cap: 1 MiB payloads make byte room the
// binding limit, including a prefix that fits exactly and a retry after the guest read.
void TestByteBoundPrefix() {
    constexpr std::size_t kBig = 1u << 20;
    QueueSink sink(Libraries::Net::kP2PSocketQueueLimits, Libraries::Net::kP2PGameQueueBytes);
    Check(sink.Queue().Limits().max_bytes == 8 * kBig, "byte cap: real 8 MiB socket limit");

    bool filled = true;
    for (u16 i = 0; i < 7; ++i) {
        filled = filled && sink.PushRaw(Payload(i, kBig));
    }
    Check(filled && sink.Queue().Bytes() == 7 * kBig && sink.Queue().Size() == 7,
          "byte cap: seven 1 MiB payloads queued");

    std::size_t accepted = 0;
    Adm::Result result = sink.PushPrefix(Batch({7, 8}, kBig), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1,
          "byte cap: byte room bounds the prefix to one payload");
    Check(sink.Queue().Bytes() == 8 * kBig && sink.Queue().Size() == 8 &&
              sink.Budget().Used() == 8 * kBig,
          "byte cap: exact byte and budget accounting");
    Check(sink.Queue().Stats().evicted_packets == 0, "byte cap: no eviction");

    result = sink.PushPrefix(Batch({9}, kBig), &accepted);
    Check(result == Adm::Result::QueueFull && accepted == 0,
          "byte cap: a full-byte socket refuses");
    Check(sink.Queue().Bytes() == 8 * kBig, "byte cap: refusal changes nothing");

    sink.Pop();
    result = sink.PushPrefix(Batch({9}, kBig), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1,
          "byte cap: guest read makes the retry fit");
    Check(sink.Queue().Bytes() == 8 * kBig && sink.Budget().Used() == 8 * kBig,
          "byte cap: retry accounting");
    Check(sink.Queue().Stats().evicted_packets == 0, "byte cap: still no eviction");
}

// The real 32 MiB process budget is the binding limit mid-batch, then exhausted.
void TestBudgetPrefix() {
    QueueSink sink(P2PQueueLimits{8, 128}, 25);
    std::size_t accepted = 0;
    Check(sink.PushPrefix(Batch({0, 1}, 10), &accepted) == Adm::Result::Ok && accepted == 2,
          "budget prefix: initial keys fit");
    Adm::Result result = sink.PushPrefix(Batch({2, 3}, 5), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1,
          "budget prefix: budget room bounds the prefix");
    Check(sink.Queue().Size() == 3 && sink.Queue().Bytes() == 25 &&
              sink.Budget().Used() == 25,
          "budget prefix: exact accounting at the limit");
    result = sink.PushPrefix(Batch({4}, 5), &accepted);
    Check(result == Adm::Result::BudgetFull && accepted == 0,
          "budget prefix: exhausted budget refuses");
    sink.Pop(); // release 10 bytes
    result = sink.PushPrefix(Batch({4}, 5), &accepted);
    Check(result == Adm::Result::Ok && accepted == 1,
          "budget prefix: guest read makes the retry fit");
    Check(sink.Budget().Used() == 20 && sink.Queue().Bytes() == 20,
          "budget prefix: retry accounting");
    Check(sink.Queue().Stats().evicted_packets == 0, "budget prefix: no eviction");
}

// A 1025-payload release at the real 1024-packet cap commits the prefix, holds one head and
// retries it; no deadlock, no eviction.
void Test1025Batch() {
    QueueSink sink(Libraries::Net::kP2PSocketQueueLimits, Libraries::Net::kP2PGameQueueBytes);
    Channel::Receiver receiver;

    bool buffered = true;
    for (u16 ord = 1; ord <= 1024; ++ord) {
        const Channel::Delivery d = Feed(receiver, sink, ord, ord);
        buffered = buffered && d.reordered && !d.admission_refused;
    }
    Check(buffered && receiver.Pending() == 1024, "1025: 1024 pending keys buffered");

    Channel::Delivery delivery = Feed(receiver, sink, 0, 2000);
    Check(delivery.accepted == 1024 && !delivery.admission_refused,
          "1025: the batch commits the 1024-packet prefix");
    Check(receiver.Expected() == 1024 && receiver.Pending() == 1,
          "1025: cursor advances by the prefix, one head held");
    Check(!delivery.nack.empty() && delivery.nack.front() == 1024,
          "1025: the held head is requested");
    Check(sink.Queue().Size() == 1024 && sink.Queue().Stats().evicted_packets == 0,
          "1025: full packet cap, no eviction");

    std::vector<u16> guest;
    guest.push_back(PayloadOrd(sink.Queue().Front()));
    sink.Pop();
    delivery = Feed(receiver, sink, 1024, 2010);
    Check(delivery.accepted == 1 && receiver.Expected() == 1025 &&
              receiver.Pending() == 0,
          "1025: fresh head admits the last key");
    while (!sink.Queue().Empty()) {
        guest.push_back(PayloadOrd(sink.Queue().Front()));
        sink.Pop();
    }

    bool ordered = guest.size() == 1025;
    for (std::size_t i = 0; ordered && i < guest.size(); ++i) {
        ordered = guest[i] == static_cast<u16>(i);
    }
    Check(ordered, "1025: every key once, in order");
    Check(receiver.Stats().delivered == 1025, "1025: delivered counts the accepted keys");
}

// All game traffic uses the same no-evict EnqueuePacket sequence: a raw/mirror/self push at a
// full socket is refused, never evicting a committed input key, and is retryable after a read.
void TestRawGameTrafficNoEvict() {
    QueueSink sink(P2PQueueLimits{2, 64}, 1000);
    Channel::Receiver receiver;
    const Channel::Delivery d = Feed(receiver, sink, 0, 0);
    Check(d.accepted == 1, "raw: committed input key queued");
    Check(sink.PushRaw(Payload(0x9000)), "raw: mirror/self traffic fills the second slot");
    Check(!sink.PushRaw(Payload(0x9001)),
          "raw: a full socket refuses instead of evicting");
    Check(sink.Queue().Size() == 2 && sink.Queue().Stats().evicted_packets == 0,
          "raw: committed input survives the refused raw push");
    Check(PayloadOrd(sink.Queue().Front()) == 0, "raw: committed input still first");
    sink.Pop();
    Check(sink.PushRaw(Payload(0x9001)), "raw: retry fits after the guest read");
    Check(sink.Drain() == std::vector<u16>({0x9000, 0x9001}), "raw: order after retry");
}

// A closed target socket refuses without touching the channel cursor.
void TestClosedSink() {
    Channel::Receiver receiver;
    QueueSink sink(P2PQueueLimits{8, 64}, 1000);
    sink.open = false;
    const Channel::Delivery delivery = Feed(receiver, sink, 0, 0);
    Check(delivery.admission_refused && delivery.accepted == 0, "closed: refusal");
    Check(delivery.admission_reason == static_cast<int>(Adm::Result::Closed),
          "closed: named reason");
    Check(receiver.Expected() == 0 && receiver.Stats().delivered == 0,
          "closed: cursor unchanged");
    Check(sink.Queue().Size() == 0 && sink.Budget().Used() == 0, "closed: nothing queued");
}

// The direct and relay planes key the same datagram differently, and neither aliases the
// other's channel.
void TestKeyMapping() {
    const Adm::Key direct = Adm::DirectKey(0x0100007f, 0x1234, 0x4000);
    const Adm::Key relay = Adm::RelayKey(0x0200007f, 0x5678, 0x4000);
    Check(direct.addr == 0x0100007f && direct.port == 0x1234 && direct.vport == 0x4000,
          "key: direct uses the observed source");
    Check(relay.addr == 0x0200007f && relay.port == 0x5678 && relay.vport == 0x4000,
          "key: relay uses the advertised source");
    Check(!(direct == relay), "key: observed and advertised endpoints never alias");
    std::unordered_map<Adm::Key, int, Adm::Key::Hash> channels;
    channels.emplace(direct, 0);
    channels.emplace(relay, 1);
    Check(channels.size() == 2, "key: two distinct channel entries");
}

} // namespace

int main() {
    TestPlanPrefix();
    TestPushQueueBatchNoEvict();
    TestBudgetBoundary();
    TestRefusedHeadRetries();
    TestPartialPrefixAdvances();
    TestProductLimitReadStall();
    TestBudgetExhaustion();
    TestRelayKeyedDrive();
    TestByteBoundPrefix();
    TestBudgetPrefix();
    Test1025Batch();
    TestRawGameTrafficNoEvict();
    TestClosedSink();
    TestKeyMapping();

    if (failures != 0) {
        std::printf("%d queue-admission check(s) failed\n", failures);
        return 1;
    }
    std::printf("p2p input delivery: all checks passed\n");
    std::printf("p2p input delivery: checks=%d\n", checks);
    return 0;
}
