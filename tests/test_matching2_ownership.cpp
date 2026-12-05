// Deterministic newer-session-wins ownership test for ClearMmShadNetClient(expected).
// The actual SetMm/ClearMm calls are serialized by g_mm.lifecycle_mutex; this exercises the
// predicate that must not let a stale A clear a newer B.
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_mm.h"
#include <cassert>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>

using namespace Libraries::Np::NpMatching2;

int main() {
    auto a = std::make_shared<int>(1);
    auto b = std::make_shared<int>(2);
    assert(MmOwnerStillCurrent(a, a));
    assert(!MmOwnerStillCurrent(b, a));
    assert(MmOwnerStillCurrent(b, std::shared_ptr<int>{})); // force clear
    assert(MmOwnerStillCurrent(std::shared_ptr<int>{}, std::shared_ptr<int>{}));

    for (int round = 0; round < 100; ++round) {
        std::shared_ptr<int> current;
        std::mutex mutex;

        // A (old session) installs itself first.
        std::thread set_a([&] {
            std::lock_guard lock(mutex);
            current = a;
        });
        set_a.join();

        // B (new session) installs later. A stale Clear(A) must not remove B.
        std::thread set_b([&] {
            std::lock_guard lock(mutex);
            current = b;
        });
        set_b.join();

        {
            std::lock_guard lock(mutex);
            assert(current == b);
            if (MmOwnerStillCurrent(current, a))
                current.reset(); // must not run for stale A
            assert(current == b);
        }

        // The legal order: A still current, then Clear(A) removes it.
        {
            std::lock_guard lock(mutex);
            current = a;
            if (MmOwnerStillCurrent(current, a))
                current.reset();
            assert(current == nullptr);
        }
    }

    std::puts("matching2 ownership predicate: ok");
    return 0;
}
