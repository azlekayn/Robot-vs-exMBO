// Deterministic regression for the matching2 pending-registration race.
//
// MmSubmitRequest used to call ShadNetClient::SubmitRequest() first and insert g_mm.pending
// afterwards. On loopback the reply thread could run in that window: it found no pending entry,
// dropped the callback, and the game waited forever at "Connecting..." (pkt_id=10 cmd=104).
// SubmitRegistered() now inserts first, then hands the packet to the sender. This test models a
// reply that arrives before the send call returns.
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_pending.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>

using namespace Libraries::Np::NpMatching2::Detail;

int main() {
    std::map<std::uint64_t, int> pending;
    std::set<std::uint64_t> cancelled;
    std::mutex mutex;

    /* The "reply thread" reads the table inside send(), before send() returns. The registration
     * must already be visible. */
    bool found = false;
    int value = 0;
    const bool queued = SubmitRegistered(pending, mutex, 10, 42, [&](std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = pending.find(id);
        found = it != pending.end();
        if (found)
            value = it->second;
        return true;
    });
    assert(queued && found && value == 42);
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(pending.size() == 1);
        pending.erase(10); /* the normal OnMatchingReply path consumes it */
    }

    /* A failed send must roll the registration back, then a late reply for that id must be
     * recognized as cancelled instead of looking like an unknown packet. */
    assert(!SubmitRegistered(pending, mutex, 11, 43, [](std::uint64_t) { return false; }));
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(pending.find(11) == pending.end());
    }
    CancelPending(cancelled, pending, mutex, 11);
    assert(TakeCancelled(cancelled, mutex, 11));
    assert(!TakeCancelled(cancelled, mutex, 11)); /* consumed once; a second late reply is unknown */

    /* The tombstone list stays bounded. */
    for (std::uint64_t i = 0; i < 300; ++i)
        CancelPending(cancelled, pending, mutex, 1000 + i, 4);
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(cancelled.size() <= 4);
        assert(pending.empty());
    }

    std::puts("matching2 pending test: ok");
    return 0;
}
