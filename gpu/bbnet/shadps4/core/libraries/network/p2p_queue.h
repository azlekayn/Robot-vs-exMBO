// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Bounded FIFO helpers for the P2P transport. The emulator receives UDP datagrams from
// unauthenticated senders, so every queue that a remote host can grow must be bounded by both
// packet count and payload bytes.
//
// Two admission policies exist. Internal queues use Push(): when a push does not fit the oldest
// queued packets are evicted until it does, so a burst of new traffic is never starved behind
// older overflow, and the caller can report exactly how much was evicted or rejected. Game
// sockets use PushNoEvict()/PushBatchNoEvict(): a full queue refuses the push instead of
// discarding an older entry, because an ordered input key the receiver has already committed
// past must never be evicted by later unordered traffic. A batch is all-or-nothing (a prefix
// decision is made by the caller, never a partial append).
//
// The classes are header-only and dependency-free so the limits and accounting can be tested
// without starting the emulator or opening a socket.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libraries::Net {

struct P2PQueueLimits {
    std::size_t max_packets{0};
    std::size_t max_bytes{0};
};

struct P2PQueueStats {
    std::uint64_t accepted{};
    std::uint64_t evicted_packets{};
    std::uint64_t evicted_bytes{};
    std::uint64_t rejected_packets{};
    std::uint64_t rejected_bytes{};
    std::uint64_t rejected_oversize{};

    void Reset() {
        *this = {};
    }
};

// Default limits. These are intentionally much larger than the game's normal traffic (a few
// small signaling/matching datagrams per frame) and much smaller than the attacker-controlled
// address space. Each internal channel is kept to its own share (341 packets / 2 MiB) so a
// signaling flood evicts only signaling; control and matching2 retain their own capacity. The
// aggregate remains a second bound. A game virtual socket is bounded to 8 MiB, with a
// process-wide 32 MiB budget and a socket-count cap.
inline constexpr P2PQueueLimits kP2PInternalQueueLimits{341, 2u * 1024u * 1024u};
inline constexpr P2PQueueLimits kP2PInternalAggregateLimits{1024, 8u * 1024u * 1024u};
inline constexpr P2PQueueLimits kP2PSocketQueueLimits{1024, 8u * 1024u * 1024u};
inline constexpr std::size_t kP2PGameQueueBytes = 32u * 1024u * 1024u;
inline constexpr std::size_t kP2PVirtualSocketLimit = 256;

template <typename Packet>
class P2PBoundedQueue {
    struct Entry {
        Packet packet;
        std::size_t bytes{};
    };

public:
    P2PBoundedQueue() = default;
    explicit P2PBoundedQueue(P2PQueueLimits limits) : limits_(limits) {}

    void SetLimits(P2PQueueLimits limits) {
        limits_ = limits;
        while (!Fits(0) && !queue_.empty()) {
            EvictOldest();
        }
    }
    const P2PQueueLimits& Limits() const {
        return limits_;
    }
    const P2PQueueStats& Stats() const {
        return stats_;
    }

    bool Push(Packet packet, std::size_t bytes) {
        if (bytes > limits_.max_bytes) {
            Reject(bytes, true);
            return false;
        }
        while (!Fits(bytes) && !queue_.empty()) {
            EvictOldest();
        }
        if (!Fits(bytes)) {
            Reject(bytes, false);
            return false;
        }
        queue_.push_back(Entry{std::move(packet), bytes});
        bytes_ += bytes;
        ++stats_.accepted;
        return true;
    }

    // No-eviction admission. A full queue refuses the push instead of discarding an older
    // packet. The game socket uses this for ordered input (and for the unordered mirror) so a
    // committed key can never be evicted by later traffic; the internal queues keep Push()'s
    // evict-oldest policy.
    bool CanFitNoEvict(std::size_t packets, std::size_t bytes) const {
        return packets <= limits_.max_packets && bytes <= limits_.max_bytes &&
               queue_.size() <= limits_.max_packets - packets &&
               bytes_ <= limits_.max_bytes - bytes;
    }
    bool PushNoEvict(Packet packet, std::size_t bytes) {
        if (!CanFitNoEvict(1, bytes)) {
            Reject(bytes, bytes > limits_.max_bytes);
            return false;
        }
        queue_.push_back(Entry{std::move(packet), bytes});
        bytes_ += bytes;
        ++stats_.accepted;
        return true;
    }
    // All-or-nothing batch under the caller's lock. If any append throws, the entries this call
    // appended are popped again (the queue's older entries are never touched).
    bool PushBatchNoEvict(std::vector<Packet>&& packets,
                          const std::vector<std::size_t>& sizes) {
        if (packets.empty() || packets.size() != sizes.size()) {
            RejectBatch(packets.size(), 0, false);
            return false;
        }
        std::size_t total = 0;
        for (std::size_t bytes : sizes) {
            total += bytes;
        }
        if (!CanFitNoEvict(packets.size(), total)) {
            RejectBatch(packets.size(), total, total > limits_.max_bytes);
            return false;
        }
        std::size_t pushed = 0;
        try {
            for (std::size_t i = 0; i < packets.size(); ++i) {
                queue_.push_back(Entry{std::move(packets[i]), sizes[i]});
                bytes_ += sizes[i];
                ++pushed;
            }
        } catch (...) {
            while (pushed != 0) {
                bytes_ -= queue_.back().bytes;
                queue_.pop_back();
                --pushed;
            }
            RejectBatch(packets.size(), total, false);
            return false;
        }
        stats_.accepted += packets.size();
        return true;
    }

    bool Empty() const {
        return queue_.empty();
    }
    std::size_t Size() const {
        return queue_.size();
    }
    std::size_t Bytes() const {
        return bytes_;
    }
    Packet& Front() {
        return queue_.front().packet;
    }
    const Packet& Front() const {
        return queue_.front().packet;
    }
    void PopFront() {
        if (queue_.empty()) {
            return;
        }
        bytes_ -= queue_.front().bytes;
        queue_.pop_front();
    }
    void Clear() {
        queue_.clear();
        bytes_ = 0;
    }

private:
    bool Fits(std::size_t bytes) const {
        return queue_.size() < limits_.max_packets && bytes_ <= limits_.max_bytes &&
               bytes <= limits_.max_bytes - bytes_;
    }
    void EvictOldest() {
        if (queue_.empty()) {
            return;
        }
        ++stats_.evicted_packets;
        stats_.evicted_bytes += queue_.front().bytes;
        bytes_ -= queue_.front().bytes;
        queue_.pop_front();
    }
    void Reject(std::size_t bytes, bool oversize) {
        ++stats_.rejected_packets;
        stats_.rejected_bytes += bytes;
        if (oversize) {
            ++stats_.rejected_oversize;
        }
    }
    void RejectBatch(std::size_t packets, std::size_t bytes, bool oversize) {
        stats_.rejected_packets += packets;
        stats_.rejected_bytes += bytes;
        if (oversize) {
            ++stats_.rejected_oversize;
        }
    }

    P2PQueueLimits limits_{};
    P2PQueueStats stats_{};
    std::deque<Entry> queue_;
    std::size_t bytes_{0};
};

// Several independent FIFO queues with a shared aggregate budget. Used for the signaling,
// control and matching2 internal sockets, which share one UDP port and therefore one memory
// budget. A push evicts only from the channel being pushed (the flooding channel). It never
// removes control/matching2 work to make room for signaling; if the aggregate is full and the
// target channel is empty, the push is rejected instead of stealing another channel. Normal
// pops do not count as evictions.
template <typename Packet, std::size_t N>
class P2PBoundedQueueSet {
    struct Entry {
        Packet packet;
        std::size_t bytes{};
    };

public:
    P2PBoundedQueueSet() = default;
    P2PBoundedQueueSet(P2PQueueLimits per_queue, P2PQueueLimits aggregate)
        : per_queue_(per_queue), aggregate_(aggregate) {}

    const P2PQueueStats& Stats() const {
        return stats_;
    }
    std::size_t TotalPackets() const {
        return total_packets_;
    }
    std::size_t TotalBytes() const {
        return total_bytes_;
    }

    bool Push(std::size_t channel, Packet packet, std::size_t bytes) {
        if (channel >= N) {
            Reject(bytes, false);
            return false;
        }
        if (bytes > per_queue_.max_bytes || bytes > aggregate_.max_bytes) {
            Reject(bytes, true);
            return false;
        }
        while (!Fits(channel, bytes)) {
            if (!EvictOldest(channel)) {
                Reject(bytes, false);
                return false;
            }
        }
        queues_[channel].push_back(Entry{std::move(packet), bytes});
        bytes_[channel] += bytes;
        total_bytes_ += bytes;
        ++total_packets_;
        ++stats_.accepted;
        return true;
    }

    // F4 (copy-before-bound): a caller that must copy a payload before Push() can ask first.
    // This simulates the eviction Push() would perform on the same channel, so it does not
    // reject traffic that fits after dropping that channel's oldest packets. The answer is only
    // a hint unless the caller holds the same lock Push() uses.
    bool WouldAccept(std::size_t channel, std::size_t bytes) const {
        if (channel >= N || bytes > per_queue_.max_bytes || bytes > aggregate_.max_bytes) {
            return false;
        }
        const std::size_t channel_bytes = bytes_[channel];
        const std::size_t channel_packets = queues_[channel].size();
        const std::size_t other_bytes = total_bytes_ - channel_bytes;
        const std::size_t other_packets = total_packets_ - channel_packets;
        return other_bytes <= aggregate_.max_bytes && bytes <= aggregate_.max_bytes - other_bytes &&
               other_packets < aggregate_.max_packets && per_queue_.max_packets != 0;
    }

    // Count a rejection without constructing/copying a packet.
    void RecordReject(std::size_t channel, std::size_t bytes) {
        const bool oversize = channel >= N || bytes > per_queue_.max_bytes ||
                              bytes > aggregate_.max_bytes;
        Reject(bytes, oversize);
    }

    bool Empty(std::size_t channel) const {
        return channel >= N || queues_[channel].empty();
    }
    std::size_t Size(std::size_t channel) const {
        return channel >= N ? 0 : queues_[channel].size();
    }
    std::size_t Bytes(std::size_t channel) const {
        return channel >= N ? 0 : bytes_[channel];
    }
    Packet& Front(std::size_t channel) {
        return queues_[channel].front().packet;
    }
    const Packet& Front(std::size_t channel) const {
        return queues_[channel].front().packet;
    }
    void PopFront(std::size_t channel) {
        if (channel >= N || queues_[channel].empty()) {
            return;
        }
        const auto& entry = queues_[channel].front();
        bytes_[channel] -= entry.bytes;
        total_bytes_ -= entry.bytes;
        --total_packets_;
        queues_[channel].pop_front();
    }
    void Clear() {
        for (auto& queue : queues_) {
            queue.clear();
        }
        bytes_.fill(0);
        total_packets_ = 0;
        total_bytes_ = 0;
    }

private:
    bool Fits(std::size_t channel, std::size_t bytes) const {
        return queues_[channel].size() < per_queue_.max_packets &&
               bytes_[channel] <= per_queue_.max_bytes &&
               bytes <= per_queue_.max_bytes - bytes_[channel] &&
               total_packets_ < aggregate_.max_packets && total_bytes_ <= aggregate_.max_bytes &&
               bytes <= aggregate_.max_bytes - total_bytes_;
    }
    bool EvictOldest(std::size_t channel) {
        if (channel >= N || queues_[channel].empty()) {
            return false;
        }
        const auto& entry = queues_[channel].front();
        ++stats_.evicted_packets;
        stats_.evicted_bytes += entry.bytes;
        bytes_[channel] -= entry.bytes;
        total_bytes_ -= entry.bytes;
        --total_packets_;
        queues_[channel].pop_front();
        return true;
    }
    void Reject(std::size_t bytes, bool oversize) {
        ++stats_.rejected_packets;
        stats_.rejected_bytes += bytes;
        if (oversize) {
            ++stats_.rejected_oversize;
        }
    }

    P2PQueueLimits per_queue_{};
    P2PQueueLimits aggregate_{};
    P2PQueueStats stats_{};
    std::array<std::deque<Entry>, N> queues_{};
    std::array<std::size_t, N> bytes_{};
    std::size_t total_packets_{0};
    std::size_t total_bytes_{0};
};

// Virtual-port registry with a hard socket-count cap. P2PTransport uses one guard for both the
// cap and the vport uniqueness check, and the same class is small enough to test without the
// emulator. Insert rejects a null socket, a duplicate vport, and the 257th registration.
template <typename Socket>
class P2PVirtualSocketTable {
public:
    explicit P2PVirtualSocketTable(std::size_t limit = kP2PVirtualSocketLimit) : limit_(limit) {}

    bool Insert(std::uint16_t vport, Socket* socket) {
        if (socket == nullptr || sockets_.size() >= limit_ || sockets_.contains(vport)) {
            return false;
        }
        return sockets_.emplace(vport, socket).second;
    }
    bool Remove(std::uint16_t vport, const Socket* socket) {
        const auto it = sockets_.find(vport);
        if (it == sockets_.end() || it->second != socket) {
            return false;
        }
        sockets_.erase(it);
        return true;
    }
    Socket* Find(std::uint16_t vport) const {
        const auto it = sockets_.find(vport);
        return it == sockets_.end() ? nullptr : it->second;
    }
    bool Contains(std::uint16_t vport) const {
        return sockets_.contains(vport);
    }
    std::size_t Size() const {
        return sockets_.size();
    }
    std::size_t Limit() const {
        return limit_;
    }

private:
    std::unordered_map<std::uint16_t, Socket*> sockets_;
    const std::size_t limit_;
};

// Process-wide byte budget for all per-game virtual-socket queues. The game/guest creates the
// sockets, but a remote sender fills them; the per-socket bound alone leaves the aggregate
// unbounded by socket count. TryReserve is lock-free; Release clamps at zero. Reserve returns an
// RAII Reservation so an exception between the reserve and the queue insertion cannot leak the
// charge: the destructor releases unless Commit() hands ownership to the queued bytes.
class P2PByteBudget {
public:
    class Reservation {
    public:
        Reservation() = default;
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        Reservation(Reservation&& other) noexcept
            : budget_(other.budget_), bytes_(other.bytes_) {
            other.budget_ = nullptr;
            other.bytes_ = 0;
        }
        Reservation& operator=(Reservation&& other) noexcept {
            if (this != &other) {
                ReleaseNow();
                budget_ = other.budget_;
                bytes_ = other.bytes_;
                other.budget_ = nullptr;
                other.bytes_ = 0;
            }
            return *this;
        }
        ~Reservation() {
            ReleaseNow();
        }
        void Commit() {
            budget_ = nullptr;
            bytes_ = 0;
        }
        bool Active() const {
            return budget_ != nullptr;
        }
        std::size_t Bytes() const {
            return bytes_;
        }

    private:
        friend class P2PByteBudget;
        Reservation(P2PByteBudget& budget, std::size_t bytes)
            : budget_(&budget), bytes_(bytes) {}
        void ReleaseNow() {
            if (budget_ != nullptr) {
                budget_->Release(bytes_);
                budget_ = nullptr;
                bytes_ = 0;
            }
        }

        P2PByteBudget* budget_{nullptr};
        std::size_t bytes_{0};
    };

    explicit P2PByteBudget(std::size_t limit) : limit_(limit) {}

    Reservation Reserve(std::size_t bytes) {
        return TryReserve(bytes) ? Reservation(*this, bytes) : Reservation();
    }

    bool TryReserve(std::size_t bytes) {
        std::size_t current = used_.load(std::memory_order_relaxed);
        for (;;) {
            if (current > limit_ || bytes > limit_ - current) {
                return false;
            }
            if (used_.compare_exchange_weak(current, current + bytes,
                                            std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
                return true;
            }
        }
    }
    void Release(std::size_t bytes) {
        if (bytes == 0) {
            return;
        }
        std::size_t current = used_.load(std::memory_order_relaxed);
        for (;;) {
            const std::size_t next = bytes >= current ? 0 : current - bytes;
            if (used_.compare_exchange_weak(current, next, std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
                return;
            }
        }
    }
    // Hint for a caller about to copy a payload: the authoritative reservation still happens in
    // Reserve(). Safe against `bytes` overflow and against concurrent reservations.
    bool HasRoom(std::size_t bytes) const {
        const std::size_t current = used_.load(std::memory_order_acquire);
        return current <= limit_ && bytes <= limit_ - current;
    }
    std::size_t Used() const {
        return used_.load(std::memory_order_acquire);
    }
    std::size_t Limit() const {
        return limit_;
    }

private:
    const std::size_t limit_;
    std::atomic<std::size_t> used_{0};
};

} // namespace Libraries::Net
