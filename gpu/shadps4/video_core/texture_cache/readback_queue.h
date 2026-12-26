#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cassert>
#include <deque>
#include <utility>

namespace VideoCore {

/// sanctuary (rc14): which guest ranges already have a copy the GPU published (retired into
/// memory). A range not remembered is primed again: a forgotten entry costs one extra GPU wait,
/// never a stale serve, so the fixed table may drop entries on collision. Guarded by the caller's
/// readback mutex.
class ReadbackPublished {
public:
    /// The copy of [address, address + size) reached guest memory.
    void Note(std::uint64_t address, std::uint64_t size) {
        const std::size_t base = Index(address, size);
        for (unsigned way = 0; way < Ways; ++way) {
            auto& slot = slots[base + way];
            if (slot.address == address && slot.size == size) {
                return;
            }
            if (slot.address == 0) {
                slot = {address, size};
                return;
            }
        }
        // Both ways hold other ranges: forget the first (re-priming it is safe).
        slots[base] = {address, size};
    }
    /// Whether a published copy of exactly this range is remembered.
    [[nodiscard]] bool Has(std::uint64_t address, std::uint64_t size) const {
        const std::size_t base = Index(address, size);
        for (unsigned way = 0; way < Ways; ++way) {
            const auto& slot = slots[base + way];
            if (slot.address == address && slot.size == size) {
                return true;
            }
        }
        return false;
    }
    /// The image at this range is gone: its replacement's first copy has to be published again.
    void Forget(std::uint64_t address, std::uint64_t size) {
        const std::size_t base = Index(address, size);
        for (unsigned way = 0; way < Ways; ++way) {
            auto& slot = slots[base + way];
            if (slot.address == address && slot.size == size) {
                slot = {};
                return;
            }
        }
    }

private:
    struct Slot {
        std::uint64_t address = 0, size = 0;
    };
    static constexpr unsigned Buckets = 1024;
    static constexpr unsigned Ways = 2;
    static std::size_t Index(std::uint64_t address, std::uint64_t size) {
        const std::uint64_t hash = (address >> 12) ^ (size * 0x9e3779b97f4a7c15ull);
        return static_cast<std::size_t>(hash % Buckets) * Ways;
    }
    std::array<Slot, Buckets * Ways> slots{};
};

// Copies retire in submission order, including overlapping guest ranges.
template <typename Payload>
class ReadbackQueue {
public:
    struct Entry {
        std::uint64_t address, size, tick;
        Payload payload;
        bool valid = true;
        bool watched = true; ///< still protects its pages (see ReleaseOutside)
        /// Its range has no published copy yet: the caller publishes this one now instead of
        /// letting a stale CPU read be answered with nothing (rc14, ReadbackServePolicy).
        bool prime = false;
    };
    /// A prime batch: the tick to wait for and how many first copies it holds.
    struct Primes {
        std::uint64_t tick = 0;
        unsigned count = 0;
    };
    bool CanFit(std::uint64_t size) const {
        return entries.size() < 64 && size <= MaxBytes && bytes <= MaxBytes - size;
    }
    void Push(std::uint64_t address, std::uint64_t size, std::uint64_t tick, Payload payload,
              bool prime = false) {
        assert(CanFit(size));
        entries.push_back({address, size, tick, std::move(payload), true, true, prime});
        bytes += size;
    }
    /// First copies still held (see Entry::prime). Waiting for `tick` and then retiring publishes
    /// all of them: every entry pushed before them has been submitted by then.
    Primes FirstCopies() const {
        Primes primes;
        for (const auto& entry : entries) {
            if (entry.valid && entry.prime) {
                primes.tick = std::max(primes.tick, entry.tick);
                ++primes.count;
            }
        }
        return primes;
    }
    std::uint64_t RequiredTick(std::uint64_t address, std::uint64_t size) const {
        std::uint64_t tick = 0;
        for (const auto& entry : entries) {
            if (entry.valid && entry.watched && OverlapsPage(entry, address, size)) tick = entry.tick;
        }
        return tick;
    }
    template <typename Callback>
    void Cancel(std::uint64_t address, std::uint64_t size, Callback&& cancel) {
        for (auto& entry : entries) {
            if (entry.valid && OverlapsPage(entry, address, size)) {
                cancel(entry);
                entry.valid = false;
            }
        }
    }
    /// sanctuary: a CPU access to [address, address + size) that shares pages with small copies but
    /// not their bytes stops waiting for them: each such copy is unwatched (`release` drops its
    /// page protection) and still published when the GPU is done. Returns the copies released.
    template <typename Release>
    unsigned ReleaseOutside(std::uint64_t address, std::uint64_t size, std::uint64_t max_size,
                            Release&& release) {
        unsigned released = 0;
        for (auto& entry : entries) {
            if (entry.valid && entry.watched && entry.size <= max_size &&
                OverlapsPage(entry, address, size) &&
                !(address < entry.address + entry.size && entry.address < address + size)) {
                release(entry);
                entry.watched = false;
                ++released;
            }
        }
        return released;
    }
    template <typename Ready, typename Complete>
    void Retire(Ready&& ready, Complete&& complete) {
        while (!entries.empty() && ready(entries.front().tick)) {
            complete(entries.front());
            bytes -= entries.front().size;
            entries.pop_front();
        }
    }
    std::uint64_t Bytes() const { return bytes; }

private:
    static bool OverlapsPage(const Entry& entry, std::uint64_t address, std::uint64_t size) {
        if (!size) return false;
        const auto begin = entry.address & ~std::uint64_t{4095};
        const auto end = (entry.address + entry.size + 4095) & ~std::uint64_t{4095};
        return address < end && begin < address + size;
    }
    static constexpr std::uint64_t MaxBytes = 64ull << 20;
    std::deque<Entry> entries;
    std::uint64_t bytes = 0;
};
} // namespace VideoCore
