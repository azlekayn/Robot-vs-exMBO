#include <cstdint>
#include <cassert>
#include <vector>
#include "video_core/texture_cache/readback_policy.h"
#include "video_core/texture_cache/readback_queue.h"

int main() {
    VideoCore::ReadbackQueue<int> queue;
    std::vector<int> published;
    auto complete = [&](auto& entry) {
        if (entry.valid) published.push_back(entry.payload);
    };
    queue.Push(0x1000, 4096, 3, 1);
    queue.Push(0x1000, 4096, 4, 2);
    assert(queue.RequiredTick(0x1fff, 8) == 4);
    assert(queue.RequiredTick(0x2000, 8) == 0);
    queue.Retire([](auto tick) { return tick <= 2; }, complete);
    assert(published.empty());
    queue.Retire([](auto tick) { return tick <= 3; }, complete);
    assert((published == std::vector<int>{1}));
    unsigned canceled = 0;
    queue.Cancel(0x1001, 1, [&](auto&) { ++canceled; });
    queue.Cancel(0x1001, 1, [&](auto&) { ++canceled; });
    assert(canceled == 1);
    queue.Push(0x1000, 4096, 5, 3);
    queue.Retire([](auto) { return true; }, complete);
    assert((published == std::vector<int>{1, 3}));
    assert(queue.Bytes() == 0);
    assert(!queue.CanFit(65ull << 20));
    for (int i = 0; i < 64; ++i) queue.Push(0x1000, 1, 6, i);
    assert(!queue.CanFit(1));
    assert(queue.RequiredTick(0x1ff0, 1) == 6);
    assert(queue.RequiredTick(0x3000, 1) == 0);
    queue.Retire([](auto) { return true; }, [](auto&) {});
    queue.Push(0x1000, 64ull << 20, 7, 4);
    assert(!queue.CanFit(1));
    assert(queue.RequiredTick(0x1000, 0) == 0);
    queue.Retire([](auto) { return true; }, [](auto&) {});
    assert(queue.CanFit(64ull << 20));

    // Byte rule: a CPU write next to a small pending copy, on the same page but outside its
    // bytes, releases that copy's page protection instead of waiting for the GPU.
    std::vector<std::uint64_t> released;
    auto release = [&](auto& entry) { released.push_back(entry.address); };
    queue.Push(0x10000c00, 4, 8, 5);            // 1x1 image
    queue.Push(0x10001000, 4096, 9, 6);         // a page fully covered by a copy
    queue.Push(0x20000000, 1u << 20, 10, 7);    // large copy
    assert(queue.ReleaseOutside(0x10000100, 8, 64 << 10, release) == 1);
    assert((released == std::vector<std::uint64_t>{0x10000c00}));
    assert(queue.RequiredTick(0x10000100, 8) == 0);   // nothing left to wait for there
    assert(queue.RequiredTick(0x10000c00, 4) == 0);   // released copies never block again
    assert(queue.ReleaseOutside(0x10001010, 8, 64 << 10, release) == 0);  // inside the bytes
    assert(queue.RequiredTick(0x10001010, 8) == 9);
    assert(queue.ReleaseOutside(0x20000008, 8, 64 << 10, release) == 0);  // too large
    assert(queue.RequiredTick(0x20000008, 8) == 10);
    unsigned watched = 0, published_released = 0;
    queue.Retire([](auto) { return true; }, [&](auto& entry) {
        watched += entry.watched;
        published_released += entry.valid && !entry.watched;  // still published, no watcher left
    });
    assert(watched == 2 && published_released == 1);

    // rc14: the first copy of a range is published before the guest may read it, so a range a
    // stale read could reach always has a published copy behind it. FirstCopies() names the tick
    // the caller waits for, once for the whole batch.
    assert(queue.Bytes() == 0);
    assert(queue.FirstCopies().count == 0);
    published.clear();
    queue.Push(0x30000000, 4096, 20, 11, true);  // first copy of this range
    queue.Push(0x40000000, 4096, 21, 12);        // steady per-frame copy
    assert(queue.FirstCopies().count == 1 && queue.FirstCopies().tick == 20);
    queue.Retire([](auto tick) { return tick <= 19; }, complete);
    assert(published.empty());                            // nothing published yet
    assert(queue.RequiredTick(0x30000000, 8) == 20);      // a CPU access would have to wait
    assert(queue.FirstCopies().count == 1);
    queue.Retire([](auto tick) { return tick <= 20; }, complete);
    assert((published == std::vector<int>{11}));          // the first copy reached guest memory
    assert(queue.RequiredTick(0x30000000, 8) == 0);       // and its range is served from it now
    assert(queue.FirstCopies().count == 0);
    assert(queue.RequiredTick(0x40000008, 8) == 21);      // the steady copy still waits
    queue.Cancel(0x40000000, 4096, [](auto&) {});         // a canceled copy is not published
    // A canceled first copy is not waited for either.
    queue.Push(0x50000000, 4096, 22, 13, true);
    assert(queue.FirstCopies().count == 1);
    queue.Cancel(0x50000000, 4096, [](auto&) {});
    assert(queue.FirstCopies().count == 0);
    queue.Retire([](auto) { return true; }, complete);
    assert((published == std::vector<int>{11}));          // 12 and 13 were canceled
    assert(queue.Bytes() == 0);

    // rc14, review R3-3 (6ed018b6): every first copy of a batch is primed, however large the batch.
    // The primes share one wait (FirstCopies names the last tick), so there are no per-copy drains
    // to cap; a first copy left unprimed would be served pre-bake bytes, because in stale mode a
    // page with a pending copy is only write-watched and a CPU read never waits for it.
    unsigned primes = 0;
    for (unsigned i = 0; i < 40; ++i) {
        const bool prime = VideoCore::ReadbackPrimePolicy::MayPrime(true, true);
        primes += prime;
        queue.Push(0x80000000ull + i * 0x10000, 4096, 30 + i, 100 + int(i), prime);
    }
    assert(primes == 40);
    const auto batch = queue.FirstCopies();
    assert(batch.count == 40);                 // nothing was dropped at 16
    assert(batch.tick == 69);                  // one wait for the whole batch
    queue.Retire([](auto tick) { return tick <= 69; }, complete);
    assert(published.size() == 1 + 40);        // all 40 reached guest memory together
    assert(queue.FirstCopies().count == 0);
    assert(queue.Bytes() == 0);

    // rc14: the per-range memory that decides prime vs stale serve. A range is remembered only
    // once a copy of it was retired into guest memory; forgetting it (the image was dropped) makes
    // the next copy there a first copy again. The table is fixed and bounded: a collision forgets a
    // range (one extra wait, never a stale serve), it cannot invent a published copy.
    VideoCore::ReadbackPublished pubs;
    assert(!pubs.Has(0x70000000, 4096));
    pubs.Note(0x70000000, 4096);
    assert(pubs.Has(0x70000000, 4096));
    assert(!pubs.Has(0x70000000, 8192));   // a different copy size is not remembered
    assert(!pubs.Has(0x70001000, 4096));   // nor another address
    pubs.Forget(0x70000000, 4096);
    assert(!pubs.Has(0x70000000, 4096));
    for (std::uint64_t i = 0; i < 4096; ++i) pubs.Note(0x10000000 + i * 0x10000, 0x10000);
    unsigned remembered = 0;
    for (std::uint64_t i = 0; i < 4096; ++i) {
        remembered += pubs.Has(0x10000000 + i * 0x10000, 0x10000);
    }
    assert(remembered > 0 && remembered <= 2048);
}
