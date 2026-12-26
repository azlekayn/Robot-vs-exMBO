// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the mixed-version refusal (compat_gate.h): the sign-in minimum, the room mask and
// the per-member check. An rc12-style peer (0 advertised bits) must never be let into a room.
// rc14's exact-FP bit is a PEER capability, never a server minimum (review 5, finding 1): two
// builds that both rewrite the console's 1/x and 1/sqrt(x) play, two builds that both withhold it
// play (the way rc13 does today), and a pair that disagrees is refused with a message that names
// the side lacking the bit. A server minimum that carried the bit refused every withholding build
// - the measured retail image among them - and therefore refused all online play.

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

// What an rc13 build advertises: the ordered input plane, nothing about host FP.
constexpr std::uint32_t kRc13Bits = kInputOrdinal;
// This build with the exact-FP rewrite off, out of proof or out of table (Advertised(false)).
constexpr std::uint32_t kDegradedBits = Advertised(false);

bool Has(const char* message, const char* part) {
    return std::string(message).find(part) != std::string::npos;
}

} // namespace

int main() {
    // H4/F9: one bit, one meaning. The channel header has no dependency on shadnet/, so the value
    // is repeated there; this fails to compile if the two ever disagree.
    static_assert(Libraries::Net::P2PInputChannel::kCompatInputOrdinal == ShadNetCompat::kInputOrdinal,
                  "the channel header and compat_gate.h must use the same capability bit");
    // rc14: the exact-FP bit is its own bit, in kAll, and NOT in the server minimum (review 5).
    static_assert((kAll & kDeterministicFp) == kDeterministicFp, "kAll carries the exact-FP bit");
    static_assert((kServerMinimum & kDeterministicFp) == 0,
                  "the server minimum does not require the exact-FP bit");
    static_assert(kServerMinimum == kInputOrdinal, "the server minimum is the ordered input plane");
    static_assert((RoomMask() & kDeterministicFp) == 0, "the room mask carries no exact-FP bit");

    // 1. rc14 build (bit) on an rc14 server, in a room of rc14 peers (bit): allowed.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, kAll, kAll, kAll}});
        Check(v == Verdict::kOk, "rc14+bit vs rc14+bit: allowed");
        Check(std::string(Message(v)) == "ok", "rc14+bit vs rc14+bit: no message");
    }

    // 1b. rc14 build without the bit against another: allowed, the way rc13 plays today. This is
    //     the case the withheld bit used to make impossible on the measured retail image.
    {
        const Verdict v = Check(kDegradedBits, kServerMinimum,
                                Room{RoomMask(), {kDegradedBits, kDegradedBits}});
        Check(v == Verdict::kOk, "rc14 no-bit vs rc14 no-bit: allowed");
    }

    // 1c. the advertised mask follows the loader: the bit is only claimed when the rewrite ran.
    {
        Check(Advertised(true) == kAll, "rewritten: the full mask is advertised");
        Check(Advertised(false) == kInputOrdinal, "not rewritten: the exact-FP bit is not claimed");
    }

    // 1d. sign-in without the exact-FP bit is accepted: an rc14 server's minimum is the ordered
    //     input plane, so a withholding build signs in (review 5, finding 1: sign-in OK).
    {
        const Verdict v = AtSignIn(kDegradedBits, kServerMinimum);
        Check(v == Verdict::kOk, "sign-in without the exact-FP bit: accepted");
        Check(AtSignIn(kRc13Bits, kServerMinimum) == Verdict::kOk, "an rc13 client signs in");
    }

    // 2. a mismatch is refused, and the message names the side that lacks the bit.
    {
        // This build rewrites, the other player does not: the peer lacks it.
        const Verdict peer = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, kDegradedBits}});
        Check(peer == Verdict::kPeerNoExactFp, "rewriting build vs withholding peer: refused");
        Check(Has(Message(peer), "a player in this room does not compute"),
              "peer lacks it: the message says which side");
        Check(Has(Message(peer), "EXMBO_DETERMINISTIC_FP=0") && Has(Message(peer), "MXCSR") &&
                  Has(Message(peer), "partial rewrite") && Has(Message(peer), "rc13"),
              "peer lacks it: the message names the ways it goes off and points at rc13");
        // This build withholds it, the other player rewrites: this build lacks it.
        const Verdict ours =
            Check(kDegradedBits, kServerMinimum, Room{RoomMask(), {kDegradedBits, kAll}});
        Check(ours == Verdict::kOurBuildNoExactFp, "withholding build vs rewriting peer: refused");
        Check(Has(Message(ours), "this build does not compute"),
              "we lack it: the message says which side");
        // With this build's own reason (src/probe.c), the message replaces the three guesses.
        const std::string exact = Message(ours, "unproven RCP/RSQRT sites outside every .eh_frame "
                                                "function");
        Check(Has(exact.c_str(), "unproven RCP/RSQRT sites outside every .eh_frame function"),
              "our cause: the loader's own reason is printed");
        Check(!Has(exact.c_str(), "EXMBO_DETERMINISTIC_FP=0"),
              "our cause: the generic list is replaced");
    }

    // 2b. an rc13 peer (the ordered input plane, host-dependent RCP/RSQRT) against an rc14 build
    //     that carries the bit: a mismatch, refused, never "plays as rc13".
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, kRc13Bits}});
        Check(v == Verdict::kPeerNoExactFp, "rc13 peer vs rc14+bit: refused as a mismatch");
        Check(Has(Message(v), "1/sqrt(x)"), "rc13 peer: the message names the exact FP results");
        // And the other direction: an rc13 build against a peer that carries the bit.
        const Verdict rc13_ours =
            Check(kRc13Bits, kServerMinimum, Room{RoomMask(), {kRc13Bits, kAll}});
        Check(rc13_ours == Verdict::kOurBuildNoExactFp,
              "rc13 build vs rc14+bit peer: refused as a mismatch");
    }

    // 2c. two rc13 builds and two withholding rc14 builds: the same bits, so they play.
    {
        const Verdict v = Check(kRc13Bits, kServerMinimum, Room{RoomMask(), {kRc13Bits, kRc13Bits}});
        Check(v == Verdict::kOk, "rc13 vs rc13: allowed");
    }

    // 3. an rc14 client on an rc13 server: the hardcoded minimum used to refuse every room here
    //    (kServerMinimum carried the bit). The server's own minimum decides, and it says "input
    //    plane only".
    {
        const std::uint32_t rc13_server_min = kInputOrdinal; // what an rc13 server publishes
        const Verdict sign_in = AtSignIn(kDegradedBits, rc13_server_min);
        Check(sign_in == Verdict::kOk, "rc14 no-bit on an rc13 server: signs in");
        const Verdict join =
            Check(kDegradedBits, rc13_server_min, Room{kInputOrdinal, {kInputOrdinal, kInputOrdinal}});
        Check(join == Verdict::kOk, "rc14 no-bit on an rc13 server: the room is allowed");
        Check(JoinAllowed(kDegradedBits, rc13_server_min,
                          Room{kInputOrdinal, {kInputOrdinal, kInputOrdinal}}),
              "rc14 no-bit on an rc13 server: JoinAllowed with the reported minimum");
        // The same rc13 server, this time with an rc14 build that carries the bit: the peers
        // disagree, so it is a mismatch (never the old "update to rc14" loop).
        const Verdict bit_join =
            Check(kAll, rc13_server_min, Room{kInputOrdinal, {kInputOrdinal, kInputOrdinal}});
        Check(bit_join == Verdict::kPeerNoExactFp,
              "rc14+bit on an rc13 server: a mismatch, not the server minimum");
    }

    // 4. a pre-compat build (advertises nothing) is refused at sign-in with a readable message.
    {
        const Verdict v = AtSignIn(0, kServerMinimum);
        Check(v == Verdict::kOurBuildTooOld, "rc12-ish build: refused at sign-in");
        Check(Has(Message(v), "update to rc14"), "rc12-ish build: message says update to rc14");
    }

    // 5. a server that publishes no minimum predates the field: an rc14 build refuses it at
    //    sign-in rather than joining a room it cannot verify.
    {
        const Verdict v = AtSignIn(kAll, 0);
        Check(v == Verdict::kServerTooOld, "old server (no minimum): refused at sign-in");
        Check(Has(Message(v), "update the server"), "old server: the message names the server");
        const Verdict join = Check(kAll, kServerMinimum, Room{0, {0, 0, kAll, 0}});
        Check(join == Verdict::kServerTooOld, "old server room: refused at join");
    }

    // 5b. a server minimum this build does not carry is still refused (an old rc14 server that
    //     required the exact-FP bit, or a server with an unknown bit), and the exact-FP case has
    //     its own message: at sign-in there is no player, so it must not say "a player here does".
    {
        const Verdict v = AtSignIn(kDegradedBits, kServerMinimum | kDeterministicFp);
        Check(v == Verdict::kServerRequiresExactFp,
              "server that requires the exact-FP bit: refused as a server requirement");
        Check(Has(Message(v), "this server requires"), "server requires exact FP: message names the server");
        Check(!Has(Message(v), "a player here does"),
              "server requires exact FP: the message does not claim a player is present");
        Check(Has(Message(v, "EXMBO_DETERMINISTIC_FP=0").c_str(), "EXMBO_DETERMINISTIC_FP=0"),
              "server requires exact FP: the loader's own reason is printed");
        const Verdict unknown_bit = Check(kAll, kAll | (1u << 7), Room{kAll | (1u << 7), {}});
        Check(unknown_bit == Verdict::kServerTooNew, "server needs an unknown bit: refused");
        Check(Has(Message(unknown_bit), "update to rc14"), "server bit: message says update to rc14");
    }

    // 6. an rc12-style peer inside the room: refused, even though we and the server are fine.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{RoomMask(), {kAll, 0, kAll}});
        Check(v == Verdict::kPeerTooOld, "a member with no bits: refused");
        Check(Has(Message(v), "older build"), "peer too old: message names the older build");
        Check(Has(Message(v), "update to rc14"), "peer too old: message says update to rc14");
        const Verdict degraded_room =
            Check(kDegradedBits, kServerMinimum, Room{RoomMask(), {kDegradedBits, 0}});
        Check(degraded_room == Verdict::kPeerTooOld,
              "a member with no bits is refused in a withholding room too");
    }

    // 7. a room that requires a bit we do not have is refused before any join is attempted.
    {
        const Verdict v = Check(kAll, kServerMinimum, Room{kAll | (1u << 7), {kAll}});
        Check(v == Verdict::kRoomTooNew, "room requires an unknown bit: refused");
        const Verdict bit = Check(kDegradedBits, kServerMinimum, Room{kAll, {kDegradedBits}});
        Check(bit == Verdict::kOurBuildNoExactFp,
              "a room mask with the exact-FP bit: refused, this build lacks it");
    }

    // 8. forward compatibility: extra bits we do advertise are never a reason to refuse.
    {
        const Verdict v = Check(kAll | (1u << 9), kServerMinimum, Room{RoomMask(), {kAll}});
        Check(v == Verdict::kOk, "an extra advertised bit does not refuse a room");
    }

    // 9. Covers() is exact, the room mask is the server minimum, and PeersAgree is the peer rule.
    //    An empty member list is refused: a room reply that names nobody cannot prove agreement
    //    (the review found `PeersAgree(ours, {}) == kOk` and a missing details() that skipped the
    //    check entirely).
    {
        Check(Covers(3, 1) && Covers(3, 3) && !Covers(1, 3), "Covers is bit-exact");
        Check(RoomMask() == kServerMinimum, "room mask is the server minimum");
        Check(PeersAgree(kAll, {}) == Verdict::kNoMemberDetails,
              "PeersAgree: an empty member list is refused, never OK");
        Check(!Allowed(PeersAgree(kAll, {})), "PeersAgree: an empty member list has no frame 0");
        Check(PeersAgree(kAll, {kAll}) == Verdict::kOk, "PeersAgree: an agreeing room is fine");
        Check(PeersAgree(kAll, {kAll, kDegradedBits}) == Verdict::kPeerNoExactFp &&
                  PeersAgree(kDegradedBits, {kAll}) == Verdict::kOurBuildNoExactFp,
              "PeersAgree names the side that lacks the bit");
        Check(Check(kAll, kServerMinimum, Room{RoomMask(), {}}) == Verdict::kNoMemberDetails,
              "Check: a room reply with no members is refused");
    }

    // 9b. symmetric creator/joiner: the creator's bit with an rc13 joiner and the reverse, each
    //     judged from both sides. Whichever build runs the check reaches "refused", and the
    //     verdict names the side that lacks the bit.
    {
        // Creator rewrites (bit), joiner is rc13 (input ordinal only).
        const Verdict creator = PeersAgree(kAll, {kAll, kRc13Bits});
        Check(creator == Verdict::kPeerNoExactFp, "creator+bit with an rc13 joiner: creator refuses");
        const Verdict joiner = PeersAgree(kRc13Bits, {kAll, kRc13Bits});
        Check(joiner == Verdict::kOurBuildNoExactFp, "creator+bit with an rc13 joiner: joiner refuses");
        Check(Has(Message(joiner), "this build does not compute"),
              "the rc13 joiner's message says it is the side that lacks the bit");
        // Reverse: an rc13 creator, a joiner that rewrites.
        Check(PeersAgree(kRc13Bits, {kRc13Bits, kAll}) == Verdict::kOurBuildNoExactFp,
              "rc13 creator with a +bit joiner: creator refuses");
        Check(PeersAgree(kAll, {kRc13Bits, kAll}) == Verdict::kPeerNoExactFp,
              "rc13 creator with a +bit joiner: joiner refuses");
        // Both clients, through the product's room decision, refuse the same room.
        const Room mixed{kServerMinimum, {kAll, kRc13Bits}};
        Check(!JoinAllowed(kAll, kServerMinimum, mixed) &&
                  !JoinAllowed(kRc13Bits, kServerMinimum, mixed),
              "both sides refuse the same mixed room (no frame 0 on either side)");
    }

    // 9c. a missing or empty reply fails closed: no details is a refusal, and so is details with
    //     no members (an older server's reply). Never "ok because nothing disagreed".
    {
        Check(PeersAgree(kAll, {}) == Verdict::kNoMemberDetails,
              "missing member details: refused");
        Check(Has(Message(Verdict::kNoMemberDetails), "update the server to rc14"),
              "missing member details: the message names the server");
        Check(Check(kAll, kServerMinimum, Room{kServerMinimum, {}}) == Verdict::kNoMemberDetails,
              "details with no members: refused");
        const Room self_only{kServerMinimum, {kAll}};
        Check(JoinAllowed(kAll, kServerMinimum, self_only),
              "the creator's own reply (itself in the list) is allowed");
    }

    // 10. the refusal is a precondition, not a runtime guess: a refused room has no frame 0. The
    //     decision is the product's own JoinAllowed() (the matching reply path calls Allowed() on
    //     the same Check()), not a test-local predicate; the append counter stands for the room
    //     state the caller builds only on true. This is the shared decision, not the full
    //     DispatchRequestComplete, so the claim is scoped to the decision. It takes this build's
    //     own bits and the server's reported minimum.
    std::uint32_t appended = 0;
    auto refused_before_first_frame = [&](std::uint32_t ours, std::uint32_t server_min,
                                          const Room& room, const char* what) {
        Check(!JoinAllowed(ours, server_min, room), what);
        if (JoinAllowed(ours, server_min, room)) {
            ++appended; // the room would be built and the guest would start at frame 0
        }
        Check(appended == 0, std::string(what) + ": nothing appended to any seat");
    };

    // 10a. an rc14 server, a room of rc14 peers and one rc12-style peer: refused at join.
    refused_before_first_frame(kAll, kServerMinimum, Room{RoomMask(), {kAll, kAll, 0, kAll}},
                               "rc12 peer in an rc14 room: refused");

    // 10b. a mismatch on the exact-FP bit is refused at join, in either direction.
    refused_before_first_frame(kAll, kServerMinimum, Room{RoomMask(), {kAll, kDegradedBits, kAll}},
                               "withholding peer in an rc14 room: refused");

    // 10c. the old-server case: the server publishes no minimum and the room's members advertise
    //      nothing. An rc14 client must refuse before frame 0 rather than join and misparse that
    //      peer's ordinal-less datagrams.
    refused_before_first_frame(kAll, kServerMinimum, Room{0, {0, 0, 0, 0}},
                               "old server, room of rc12/unknown peers: refused");

    // 10d. a withholding build in an rc14 room: its own bits are the degraded mask, so even a room
    //      of rc14 peers is refused at join. Hard-coding kAll here (R3 pass-3) let it through.
    refused_before_first_frame(kDegradedBits, kServerMinimum,
                               Room{RoomMask(), {kAll, kAll}},
                               "withholding build in an rc14 room: refused at join");
    Check(JoinAllowed(kAll, kServerMinimum, Room{RoomMask(), {kAll, kAll}}) &&
              !JoinAllowed(kDegradedBits, kServerMinimum, Room{RoomMask(), {kAll, kAll}}),
          "JoinAllowed follows the build's own bits");
    // 10e. and the room of two withholding builds does build frame 0, so 10d is not vacuous.
    Check(JoinAllowed(kDegradedBits, kServerMinimum,
                      Room{RoomMask(), {kDegradedBits, kDegradedBits}}),
          "two withholding builds do play");

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
