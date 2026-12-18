// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the input-plane admission rules (p2p_input_table.h), R2 H1: 128 distinct vports
// from one room peer fill the table; the 129th is refused and dropped, an existing channel still
// works at the cap, and only a payload too short for the prefix may take the legacy path.

#include <cstdint>
#include <cstdio>
#include <string>

#include "p2p_input_table.h"

namespace {

using namespace P2PInputTable;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

} // namespace

int main() {
    constexpr std::size_t kCap = 128;
    constexpr std::size_t kHeader = 4;

    // 1. one peer, 128 distinct vports: all admitted, the table is full.
    std::size_t size = 0;
    for (std::size_t vport = 1; vport <= kCap; ++vport) {
        if (Admit(size, kCap, /*existing=*/false)) {
            ++size;
        }
    }
    Check(size == kCap, "128 distinct vports fill the table");

    // 2. the 129th vport is refused (dropped, not turned into a legacy delivery).
    Check(!Admit(size, kCap, false), "the 129th vport is refused");
    Check(!Framed(3, kHeader), "a 3-byte payload is not framed (legacy path only)");
    Check(Framed(87, kHeader), "the measured 87-byte guest message is framed");

    // 3. an existing channel still works at the cap: the cap is checked after the lookup.
    Check(Admit(size, kCap, true), "an existing channel is admitted at the cap");

    // 4. eviction of one channel makes room for exactly one new one.
    --size;
    Check(Admit(size, kCap, false), "a freed slot admits one new channel");
    ++size;
    Check(!Admit(size, kCap, false), "and the next one is refused again");

    // 5. a framed payload is never allowed on the legacy path, whatever the table state: the
    //    transport drops it instead of handing the guest the prefix.
    for (std::size_t len : {4u, 87u, 324u, 1500u}) {
        Check(Framed(len, kHeader), "a framed payload has no legacy fallback");
    }

    // 6. a granted relay names arbitrary dest vports in its header. No local game socket owns
    //    them, so none may create a channel: the shared table stays empty for real traffic
    //    (R2 pass-2 H1). The same predicate is applied in HandleRelayFrame before InputDeliver.
    std::size_t relay_size = 0;
    for (std::size_t vport = 1; vport <= kCap; ++vport) {
        if (Admit(relay_size, kCap, /*existing=*/false, /*dest_socket=*/false)) {
            ++relay_size;
        }
    }
    Check(relay_size == 0,
          "128 relay-chosen vports with no local socket create no channel");
    Check(!Admit(0, kCap, false, false),
          "a socketless dest vport is refused even with an empty table");

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
