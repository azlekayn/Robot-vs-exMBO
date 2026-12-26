// sanctuary (rc14): the cooldown behind the battle-start diagnostics burst, as a pure predicate:
// one burst per battle arrival, so a game that rewrites its arrival marker every frame cannot make
// the texture cache print a 400-line burst (and a 5 s window) forever.
#include <cassert>
#include <cstdint>
#include "video_core/texture_cache/diag_policy.h"

using VideoCore::DiagBurstPolicy;

int main() {
    constexpr std::int64_t kCooldown = DiagBurstPolicy::CooldownNs;
    assert(kCooldown > 0);

    // The first marker of a run arms the burst (the monotonic clock's epoch is boot: "never" is 0).
    assert(DiagBurstPolicy::MayArm(false, 0, 0));
    assert(DiagBurstPolicy::MayArm(false, 1'000'000, 0));
    // Repeated markers inside the burst (a per-frame marker) do not re-arm it, and neither do
    // markers within the cooldown after it ended.
    assert(!DiagBurstPolicy::MayArm(true, 1'000'000, 1'000'000));
    assert(!DiagBurstPolicy::MayArm(false, 5'000'000'000, 1'000'000'000));
    assert(!DiagBurstPolicy::MayArm(false, 1'000'000'000 + kCooldown - 1, 1'000'000'000));
    // A marker after the cooldown starts a new burst (the next battle).
    assert(DiagBurstPolicy::MayArm(false, 1'000'000'000 + kCooldown, 1'000'000'000));
    assert(DiagBurstPolicy::MayArm(false, 1'000'000'000 + kCooldown + 1, 1'000'000'000));
}
