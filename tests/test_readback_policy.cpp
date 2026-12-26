// sanctuary (rc14): the decisions behind the stale-readback serve order and the drop-before-free
// write-back, kept as pure predicates so they are testable without a Vulkan device.
#include <cassert>
#include "video_core/texture_cache/readback_policy.h"

using VideoCore::ImageFreePolicy;
using VideoCore::ReadbackPrimePolicy;
using VideoCore::ReadbackServePolicy;

int main() {
    // Stale readbacks on: a range with no published copy is published first (a CPU read is never
    // answered with nothing), a range that has one keeps the fast path (served one frame late,
    // the setting's documented behaviour).
    assert(ReadbackServePolicy::MustPublishFirst(true, false));
    assert(!ReadbackServePolicy::MayServePrevious(true, false));
    assert(!ReadbackServePolicy::MustPublishFirst(true, true));
    assert(ReadbackServePolicy::MayServePrevious(true, true));
    // Stale readbacks off: every copy is waited for and nothing is served from a previous copy.
    assert(!ReadbackServePolicy::MustPublishFirst(false, false));
    assert(!ReadbackServePolicy::MustPublishFirst(false, true));
    assert(!ReadbackServePolicy::MayServePrevious(false, false));
    assert(!ReadbackServePolicy::MayServePrevious(false, true));

    // A dropped image is written back when the GPU's bytes are its newest: not when a CPU write
    // superseded them ('dirty'), not when the GPU never wrote it, and not for a tiled layout
    // (its download would not be a linear image).
    assert(ImageFreePolicy::MustDownload(true, false, false));
    assert(!ImageFreePolicy::MustDownload(true, true, false));
    assert(!ImageFreePolicy::MustDownload(false, false, false));
    assert(!ImageFreePolicy::MustDownload(false, true, false));
    assert(!ImageFreePolicy::MustDownload(true, false, true));
    assert(!ImageFreePolicy::MustDownload(true, true, true));

    // Frame-time guard: priming is on by default (unset, or any value but a leading '0'), off for
    // EXMBO_READBACK_PRIME=0. That toggle is the only thing that keeps a first copy from being
    // published: a batch primes every first copy it holds, because they all wait on one tick and,
    // in stale mode, a copy left unprimed is served pre-bake bytes outright (its page is only
    // write-watched, so a CPU read never faults and never waits for it). The 16-per-batch budget of
    // 6ed018b6 was removed for exactly that reason (READBACK-REVIEW-6ed018b6.md, R3-3).
    assert(ReadbackPrimePolicy::PrimingEnabled(nullptr));
    assert(ReadbackPrimePolicy::PrimingEnabled("1"));
    assert(ReadbackPrimePolicy::PrimingEnabled(""));
    assert(!ReadbackPrimePolicy::PrimingEnabled("0"));
    assert(!ReadbackPrimePolicy::PrimingEnabled("0 "));
    assert(ReadbackPrimePolicy::MayPrime(true, true));
    assert(!ReadbackPrimePolicy::MayPrime(false, true));  // priming disabled by the toggle
    assert(!ReadbackPrimePolicy::MayPrime(true, false));   // already published: stale fast path
    assert(!ReadbackPrimePolicy::MayPrime(false, false));
    // A batch larger than 16 primes every one of its first copies (nothing truncates it).
    constexpr unsigned kBatch = 40;
    unsigned primed = 0;
    for (unsigned i = 0; i < kBatch; ++i) {
        primed += ReadbackPrimePolicy::MayPrime(true, true);
    }
    assert(primed == kBatch);
}
