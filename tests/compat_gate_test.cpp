// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the mixed-version refusal (compat_gate.h): the sign-in minimum, the room mask and
// the per-member check. The case the 2026-12-09 fix must never allow is an rc12-style peer (0
// advertised bits) joining an rc13 room: the verdict has to refuse it, and the caller must not
// start a match (nothing is appended to any seat).

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "compat_gate.h"
#include "p2p_input_channel.h"

namespace {

using namespace ShadNetCompat;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

} // namespace

int main() {
    // H4/F9: one bit, one meaning. The channel header has no dependency on shadnet/, so the value
    // is repeated there; this fails to compile if the two ever disagree.
    static_assert(Libraries::Net::P2PInputChannel::kCompatInputOrdinal == ShadNetCompat::kInputOrdinal,
                  "the channel header and compat_gate.h must use the same capability bit");

    // 1. an rc13 build on an rc13 server, in a room of rc13 peers: allowed.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, kAll, kAll, kAll}});
        Check(v == Verdict::kOk, "rc13 everywhere: allowed");
        Check(std::string(Message(v)) == "ok", "rc13 everywhere: no message");
    }

    // 2. a pre-compat build (advertises nothing) is refused at sign-in with a readable message.
    {
        const Verdict v = AtSignIn(0, kServerMinimum);
        Check(v == Verdict::kOurBuildTooOld, "rc12-ish build: refused at sign-in");
        Check(std::string(Message(v)).find("update to rc13") != std::string::npos,
              "rc12-ish build: message says update to rc13");
    }

    // 3. a server that publishes no minimum predates the field: an rc13 build refuses it at
    //    sign-in rather than joining a room it cannot verify.
    {
        const Verdict v = AtSignIn(kAll, 0);
        Check(v == Verdict::kServerTooOld, "old server (no minimum): refused at sign-in");
        Check(std::string(Message(v)).find("update the server") != std::string::npos,
              "old server: the message names the server");
        // And the same on a join reply that carries no room mask (an old server's room).
        const Verdict join = Check(kAll, kServerMinimum, Room{0, {0, 0, kAll, 0}});
        Check(join == Verdict::kServerTooOld, "old server room: refused at join");
    }

    // 3b. a build that does not carry the server minimum is refused.
    {
        const Verdict v = AtSignIn(0, kServerMinimum);
        Check(v == Verdict::kOurBuildTooOld, "no bits: refused");
        const Verdict unknown_bit = Check(kAll, kAll | (1u << 7), Room{kAll | (1u << 7), {}});
        Check(unknown_bit == Verdict::kServerTooNew, "server needs an unknown bit: refused");
        Check(std::string(Message(unknown_bit)).find("update to rc13") != std::string::npos,
              "server bit: message says update to rc13");
    }

    // 4. an rc12-style peer inside the room: refused, even though we and the server are fine.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, 0, kAll}});
        Check(v == Verdict::kPeerTooOld, "a member with no bits: refused");
        Check(std::string(Message(v)).find("older build") != std::string::npos,
              "peer too old: message names the older build");
        Check(std::string(Message(v)).find("update to rc13") != std::string::npos,
              "peer too old: message says update to rc13");
    }

    // 4b. and the same lambda *does* append for an allowed room, so case 8 is not vacuous.
    {
        std::uint32_t appended_allowed = 0;
        auto join = [&appended_allowed](Verdict v) {
            if (v == Verdict::kOk) {
                ++appended_allowed;
            }
        };
        join(Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, kAll}}));
        Check(appended_allowed == 1, "an allowed room does build frame 0");
    }

    // 5. a room that requires a bit we do not have is refused before any join is attempted.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{kAll | (1u << 7), {kAll}});
        Check(v == Verdict::kRoomTooNew, "room requires an unknown bit: refused");
    }

    // 6. forward compatibility: extra bits we do advertise are never a reason to refuse.
    {
        const Verdict v = Check(kAll | (1u << 9), kServerMinimum, Room{RoomMask(), {kAll}});
        Check(v == Verdict::kOk, "an extra advertised bit does not refuse a room");
    }

    // 7. Covers() is exact and the room mask is the server minimum.
    {
        Check(Covers(3, 1) && Covers(3, 3) && !Covers(1, 3), "Covers is bit-exact");
        Check(RoomMask() == kServerMinimum, "room mask is the server minimum");
    }

    // 8. the refusal is a precondition, not a runtime guess: a refused room has no frame 0. The
    //    decision is the product's own JoinAllowed() (the matching reply path calls Allowed() on
    //    the same Check()), not a test-local predicate; the append counter stands for the room
    //    state the caller builds only on true. This is the shared decision, not the full
    //    DispatchRequestComplete, so the claim is scoped to the decision.
    std::uint32_t appended = 0;
    auto refused_before_first_frame = [&](const Room& room, const char* what) {
        Check(!JoinAllowed(room), what);
        if (JoinAllowed(room)) {
            ++appended; // the room would be built and the guest would start at frame 0
        }
        Check(appended == 0, std::string(what) + ": nothing appended to any seat");
    };

    // 8a. an rc13 server, a room of rc13 peers and one rc12-style peer: refused at join.
    refused_before_first_frame(Room{RoomMask(), {kAll, kAll, 0, kAll}},
                               "rc12 peer in an rc13 room: refused");

    // 8b. the old-server case the review asked about: the server publishes no minimum and the
    //     room's members advertise nothing (an rc12 peer could be among them). An rc13 client
    //     must refuse before frame 0 rather than join and misparse that peer's ordinal-less
    //     datagrams.
    refused_before_first_frame(Room{0, {0, 0, 0, 0}},
                               "old server, room of rc12/unknown peers: refused");

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
