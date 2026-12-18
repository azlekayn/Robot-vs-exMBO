// SPDX-License-Identifier: GPL-2.0-or-later
// Unit test for p2p_split_log.h: the split/route episode state machine the net-diag log uses.
//
// The real call pattern is one Observe() per room peer per diagnostics tick (~1 Hz) with the
// endpoint's silence, the ordered channel's gap state, the member's route and the battle frame.
// Every case below fails if the module does nothing (no events at all) and if it fires without
// a reason (events in the steady state), which is what a tester's log depends on.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "p2p_split_log.h"

namespace S = P2PSplitLog;

static int failures = 0;

static void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

static S::Observed Peer(bool battle = true) {
    S::Observed obs{};
    obs.present = true;
    obs.battle_active = battle;
    obs.silence_ms = 16;
    return obs;
}

// The steady state: a healthy peer on a direct route with a flowing channel.
static void SteadyStateIsSilent() {
    S::Peer peer{};
    S::Config cfg{};
    unsigned events = 0;
    for (int tick = 0; tick < 30; ++tick) {
        S::Observed obs = Peer();
        obs.has_channel = true;
        obs.waiting_ms = 0;
        obs.delivered = 60u * unsigned(tick);
        obs.missing = 0;
        const S::Result result = S::Observe(peer, obs, 1000ull + 1000ull * unsigned(tick),
                                            600 + 60 * tick, cfg);
        events += unsigned(result.count);
    }
    Check(events == 0, "steady state must not open any episode");
    Check(peer.changes == 0, "steady state must not count route changes");
}

static void BlackoutOpensAndClosesWithLength() {
    S::Peer peer{};
    S::Config cfg{};
    // Seed: direct route, traffic flowing.
    (void)S::Observe(peer, Peer(), 1000, 100, cfg);

    // 900 ms of silence: below the threshold, no event.
    S::Observed quiet = Peer();
    quiet.silence_ms = 900;
    S::Result r = S::Observe(peer, quiet, 2000, 160, cfg);
    Check(r.count == 0, "a 900 ms silence must not open a blackout");

    // 1100 ms: raw start plus the split marker.
    quiet.silence_ms = 1100;
    r = S::Observe(peer, quiet, 2500, 220, cfg);
    Check(r.count == 2, "a 1100 ms silence opens a blackout and the split marker");
    if (r.count == 2) {
        Check(r.events[0].kind == S::Kind::kBlackout && r.events[0].start && !r.events[0].split,
              "first event is the raw blackout start");
        Check(r.events[1].kind == S::Kind::kBlackout && r.events[1].start && r.events[1].split,
              "second event is the split start");
        Check(r.events[1].frame == 220, "the split marker carries the battle frame");
        Check(r.events[1].route == 0, "the split marker carries the route");
    }

    // Still out 2 s later: no further start rows (one per episode).
    quiet.silence_ms = 3000;
    r = S::Observe(peer, quiet, 4500, 400, cfg);
    Check(r.count == 0, "a continuing blackout must not repeat its start rows");

    // Traffic returns: raw end + split end, with the episode length measured from the start.
    S::Observed back = Peer();
    back.silence_ms = 16;
    r = S::Observe(peer, back, 6000, 580, cfg);
    Check(r.count == 2, "the blackout end reports the raw end and the split end");
    if (r.count == 2) {
        Check(r.events[0].kind == S::Kind::kBlackout && !r.events[0].start && !r.events[0].split,
              "first closing event is the raw blackout end");
        Check(r.events[0].length_ms == 4600, "the raw end carries the episode length");
        Check(r.events[0].start_frame == 220, "the end carries the frame the episode opened at");
        Check(r.events[1].split && !r.events[1].start && r.events[1].kind == S::Kind::kBlackout,
              "the split marker closes with its episode");
    }
}

static void HoleNeedsTheStallAge() {
    S::Peer peer{};
    S::Config cfg{};
    (void)S::Observe(peer, Peer(), 1000, 100, cfg);

    S::Observed gap = Peer();
    gap.has_channel = true;
    gap.waiting = true;
    gap.waiting_ms = 300; // the transport's stall flag is 250 ms; a one-frame hold is not a hole
    gap.delivered = 120;
    gap.missing = 1;
    gap.refused = 4;
    S::Result r = S::Observe(peer, gap, 2000, 160, cfg);
    Check(r.count == 0, "a 300 ms gap must not become a hole");

    gap.waiting_ms = 1200;
    r = S::Observe(peer, gap, 3000, 220, cfg);
    Check(r.count == 2, "a 1200 ms gap opens a hole and the split marker");
    if (r.count == 2) {
        Check(r.events[0].kind == S::Kind::kHole && r.events[0].start && !r.events[0].split,
              "the raw hole start comes first");
        Check(r.events[0].missing == 1 && r.events[0].delivered == 120 &&
                  r.events[0].refused == 4,
              "the hole row carries the channel counters");
        Check(r.events[1].split && r.events[1].kind == S::Kind::kHole, "the split marker is a hole");
    }

    S::Observed healed = Peer();
    healed.has_channel = true;
    healed.delivered = 180;
    r = S::Observe(peer, healed, 4000, 280, cfg);
    Check(r.count == 2, "the healed hole closes both rows");
    if (r.count == 2) {
        Check(r.events[0].kind == S::Kind::kHole && !r.events[0].start &&
                  r.events[0].length_ms == 2200,
              "the raw hole end carries its length");
        Check(r.events[1].split && r.events[1].kind == S::Kind::kHole && !r.events[1].start,
              "the split marker closes with the hole");
    }
}

static void FatalIsReportedOnce() {
    S::Peer peer{};
    S::Config cfg{};
    (void)S::Observe(peer, Peer(), 1000, 100, cfg);

    S::Observed stalled = Peer();
    stalled.has_channel = true;
    stalled.waiting = true;
    stalled.fatal = true;
    stalled.waiting_ms = 500;
    S::Result r = S::Observe(peer, stalled, 2000, 160, cfg);
    // hole is below hole_ms, so: raw fatal start + split start.
    Check(r.count == 2, "a fatal channel reports the fatal and the split marker");
    if (r.count == 2) {
        Check(r.events[0].kind == S::Kind::kFatal && r.events[0].start && !r.events[0].split,
              "the raw fatal start comes first");
        Check(r.events[1].split && r.events[1].kind == S::Kind::kFatal,
              "a fatal channel is split-like");
    }
    r = S::Observe(peer, stalled, 3000, 220, cfg);
    Check(r.count == 0, "a still-fatal channel must not repeat the row");

    S::Observed back = Peer();
    back.has_channel = true;
    r = S::Observe(peer, back, 4000, 280, cfg);
    Check(r.count == 1 && r.events[0].split && !r.events[0].start,
          "the fatal split marker closes when the channel recovers");
}

static void RouteChangesAreCounted() {
    S::Peer peer{};
    S::Config cfg{};
    (void)S::Observe(peer, Peer(), 1000, 100, cfg); // direct seed

    S::Observed relayed = Peer();
    relayed.route = 1;
    relayed.relay = 7;
    S::Result r = S::Observe(peer, relayed, 2000, 160, cfg);
    Check(r.count == 1 && r.events[0].kind == S::Kind::kRoute && r.events[0].start,
          "moving onto the relay reports a route event");
    if (r.count == 1) {
        Check(r.events[0].relay == 7 && r.events[0].route == 1,
              "the route event names the relay member");
        Check(r.events[0].changes == 1, "the route event counts the change");
    }
    r = S::Observe(peer, relayed, 3000, 220, cfg);
    Check(r.count == 0, "an unchanged route must not repeat the row");

    // A different relay for the same pair is a change too.
    S::Observed other = relayed;
    other.relay = 9;
    r = S::Observe(peer, other, 4000, 280, cfg);
    Check(r.count == 1 && r.events[0].changes == 2, "a different relay member is a route change");

    S::Observed direct = Peer();
    r = S::Observe(peer, direct, 5000, 340, cfg);
    Check(r.count == 1 && r.events[0].route == 0 && r.events[0].changes == 3,
          "moving back to direct is a route change");
}

static void NonMembersAndIdleBattleAreQuiet() {
    S::Peer peer{};
    S::Config cfg{};
    S::Observed stranger{};
    stranger.present = false;
    stranger.battle_active = true;
    stranger.silence_ms = 60000;
    S::Result r = S::Observe(peer, stranger, 1000, -1, cfg);
    Check(r.count == 0, "a non-member must never open an episode");

    S::Observed menu = Peer(false);
    menu.has_channel = true;
    menu.waiting = true;
    menu.waiting_ms = 5000;
    r = S::Observe(peer, menu, 2000, -1, cfg);
    Check(r.count == 0, "an idle battle flag must not open an episode");

    // A blackout that is open when the match ends is closed with its length.
    S::Observed battle = Peer();
    battle.silence_ms = 1500;
    r = S::Observe(peer, battle, 3000, 500, cfg);
    Check(r.count == 2, "the blackout opens while the battle runs");
    S::Observed ended = Peer(false);
    ended.silence_ms = 1500;
    r = S::Observe(peer, ended, 5000, 620, cfg);
    Check(r.count == 2, "the match end closes the raw and split rows");
    if (r.count == 2) {
        Check(r.events[0].length_ms == 3500 && r.events[1].length_ms == 3500,
              "the closing rows keep the episode length measured from its start");
    }
}

static void UnknownFrameIsCarriedAsMinusOne() {
    S::Peer peer{};
    S::Config cfg{};
    (void)S::Observe(peer, Peer(), 1000, 100, cfg);
    S::Observed quiet = Peer();
    quiet.silence_ms = 1200;
    const S::Result r = S::Observe(peer, quiet, 2000, -1, cfg);
    Check(r.count == 2, "the episode still opens without a frame");
    if (r.count == 2) {
        Check(r.events[0].frame == -1 && r.events[1].frame == -1,
              "an unknown battle frame is reported as -1, never a stale number");
    }
}

static void ThePeerLeavingClosesItsEpisodes() {
    S::Peer peer{};
    S::Config cfg{};
    (void)S::Observe(peer, Peer(), 1000, 100, cfg);
    S::Observed quiet = Peer();
    quiet.silence_ms = 1200;
    (void)S::Observe(peer, quiet, 2000, 160, cfg);

    S::Observed gone{};
    gone.present = false;
    gone.battle_active = true;
    const S::Result r = S::Observe(peer, gone, 3000, 220, cfg);
    Check(r.count == 2, "a peer that leaves closes the raw episode and the split marker");
    if (r.count == 2) {
        Check(!r.events[0].start && r.events[0].kind == S::Kind::kBlackout,
              "the raw blackout end closes first");
        Check(r.events[1].split && !r.events[1].start, "the split marker closes too");
        Check(r.events[1].length_ms == 2200, "the closing rows keep the length the episode ran");
    }
    Check(!peer.seen && !peer.blackout_open && !peer.split_open,
          "a departed peer leaves no open episode behind");

    // Coming back seeds the route again without logging a change it never saw.
    const S::Result back = S::Observe(peer, Peer(), 4000, 280, cfg);
    Check(back.count == 0, "a returning peer does not report a route change");
}

static void FieldsCarryNoEndpointAndOnlyNamedValues() {
    S::Event blackout{};
    blackout.kind = S::Kind::kBlackout;
    blackout.start = true;
    blackout.frame = 1234;
    blackout.start_frame = 1234;
    blackout.route = 0;
    blackout.length_ms = 0;
    blackout.delivered = 900;
    blackout.missing = 3;
    blackout.refused = 5;
    const std::string direct = S::FormatFields(blackout, "peeralias", "");
    Check(direct.find("\"member\":\"peeralias\"") != std::string::npos,
          "the member alias is written once");
    Check(direct.find("\"route\":\"direct\"") != std::string::npos, "the route is named");
    Check(direct.find("\"relay\"") == std::string::npos,
          "a direct row never names a relay");
    Check(direct.find("\"frame\":1234") != std::string::npos, "the battle frame is carried");
    Check(direct.find("\"missing\":3") != std::string::npos, "the counters are carried");
    Check(direct.find("\"refused\":5") != std::string::npos,
          "the refusal counter is carried");
    Check(direct.find("\"state\":\"start\"") != std::string::npos, "the episode state is named");
    Check(direct.find("addr") == std::string::npos && direct.find("port") == std::string::npos,
          "no address or port field can exist");

    S::Event relayed = blackout;
    relayed.route = 1;
    relayed.relay = 7;
    const std::string via = S::FormatFields(relayed, "peeralias", "relayalias");
    Check(via.find("\"route\":\"relay\"") != std::string::npos, "the relayed route is named");
    Check(via.find("\"relay\":\"relayalias\"") != std::string::npos,
          "the relay member alias is written");

    S::Event route{};
    route.kind = S::Kind::kRoute;
    route.start = true;
    route.route = 1;
    route.relay = 9;
    route.changes = 2;
    route.frame = 77;
    const std::string change = S::FormatFields(route, "peeralias", "relayalias");
    Check(change.find("\"changes\":2") != std::string::npos, "a route row counts its changes");
    Check(change.find("\"state\"") == std::string::npos, "a route row is not an episode");
    Check(change.find("\"start_frame\"") == std::string::npos,
          "a route row carries no episode start");
}

// The 2026-12-15 IB study: code that assumed "entry 0 is me" mislabelled a seat in 4-player
// matches. This is the lookup our battle-start row reports; it must never guess 0.
static void RosterPositionIsFoundByIdNeverByPosition() {
    const S::u16 order[4] = {11, 22, 33, 44};
    Check(S::SelfRosterPosition(order, 4, 11) == 0, "self first in the listed order is position 0");
    Check(S::SelfRosterPosition(order, 4, 33) == 2, "self third is position 2, not 0");
    Check(S::SelfRosterPosition(order, 4, 99) == -1, "a self id that is not listed is -1");
    Check(S::SelfRosterPosition(order, 4, 0) == -1, "an unknown self id is -1, never 0");
    Check(S::SelfRosterPosition(nullptr, 4, 11) == -1, "no list is -1");
}

// The battle-start roster decision (R3 C5): emitted only for 3+ members, the server's order when
// it exists, a sorted member-id fallback labelled as such, and self found by id.
static void BattleRosterDecisionIsTestedNotAssumed() {
    const S::u16 server[4] = {30, 10, 40, 20};
    const S::u16 members[3] = {7, 5, 9};
    S::RosterView two = S::BuildBattleRoster(nullptr, 0, members, 2, 7, 0);
    Check(!two.emit, "a two-member room does not emit the roster row");
    S::RosterView server_order = S::BuildBattleRoster(server, 4, nullptr, 0, 40, 1);
    Check(server_order.emit && server_order.server_order && server_order.members == 4,
          "a server order of four members is emitted as the server's order");
    Check(server_order.self_pos == 2, "self is found by id in the server's order (not position 0)");
    Check(server_order.seat == 1, "the local pad index is carried unchanged");
    S::RosterView fallback = S::BuildBattleRoster(nullptr, 0, members, 3, 5, 0);
    Check(fallback.emit && !fallback.server_order, "no server list falls back, labelled id");
    Check(fallback.ids[0] == 5 && fallback.ids[1] == 7 && fallback.ids[2] == 9,
          "the fallback order is the member ids sorted");
    Check(fallback.self_pos == 0, "self at id 5 is position 0 in the sorted fallback");
    S::RosterView absent = S::BuildBattleRoster(nullptr, 0, members, 3, 99, 0);
    Check(absent.self_pos == -1, "a self id that is not listed is -1, never 0");
}

// The per-tick emission order (R3 C2/C5): with a bound too small to hold a burst, every closing
// row is written first, so a start can be dropped but an episode already in the file never loses
// its end.
static void TickEmissionKeepsEveryClose() {
    struct Row {
        S::Event event;
        int id;
    };
    Row rows[5]{};
    rows[0].event.kind = S::Kind::kBlackout;
    rows[0].event.start = true;
    rows[0].id = 1;
    rows[1].event.kind = S::Kind::kHole;
    rows[1].event.start = true;
    rows[1].id = 2;
    rows[2].event.kind = S::Kind::kBlackout;
    rows[2].event.start = false;
    rows[2].id = 3;
    rows[3].event.kind = S::Kind::kHole;
    rows[3].event.start = false;
    rows[3].id = 4;
    rows[4].event.kind = S::Kind::kBlackout;
    rows[4].event.start = true;
    rows[4].id = 5;

    std::vector<int> order;
    const std::size_t emitted =
        S::EmitTickRows(rows, 5, 3, [&order](const Row& row) { order.push_back(row.id); });
    Check(emitted == 3, "the tick emits exactly its bound");
    Check(order.size() == 3 && order[0] == 3 && order[1] == 4,
          "every closing row is emitted before any start when the bound is tight");
    Check(order.size() == 3 && (order[2] == 1 || order[2] == 2 || order[2] == 5),
          "the remaining slot goes to a start");

    std::vector<int> all;
    const std::size_t emitted_all =
        S::EmitTickRows(rows, 5, 16, [&all](const Row& row) { all.push_back(row.id); });
    Check(emitted_all == 5 && all.size() == 5, "a roomy tick emits everything");
    Check(all[4] == 5, "starts keep their order after the closes");
}

// Regression for the room-disband crash (rc13 065dca1): the roster is cleared while the ordered
// channels are still open, so a sample is present with no resolving MemberEntry. The old call site
// dereferenced member->id on the receive thread's next diagnostics tick (both peers, 2026-12-16
// 19:37). Only a resolved member may replace the alias; a null member must keep the last one.
static void MemberAliasSurvivesAnEmptyRoster() {
    struct FakeMember {
        S::u16 id;
    };
    const FakeMember member{0x23};
    Check(S::MemberAliasOnSample<FakeMember>(true, nullptr, 0x22) == 0x22,
          "a present sample without a roster keeps the last member alias");
    Check(S::MemberAliasOnSample(true, &member, 0x22) == 0x23,
          "a resolved member updates the alias");
    Check(S::MemberAliasOnSample<FakeMember>(true, nullptr, 0) == 0,
          "an unseeded alias stays zero when the roster is already gone");
    Check(S::MemberAliasOnSample(false, &member, 0x22) == 0x22,
          "an absent sample never updates the alias");
    Check(S::MemberAliasOnSample<FakeMember>(false, nullptr, 0x22) == 0x22,
          "an absent sample without a roster keeps the alias");
}

// The real per-sample path SplitStateEmit runs: alias update + split state machine. Unlike the
// helper-only case above, this covers the pre-fix input end to end: a present sample with no room
// roster (the roster was cleared at disband, the ordered channel is still live). Reaching the
// empty-roster `Check` below at all is the no-crash assertion; the row data is what EmitSplitRow
// receives.
//
// Pre-fix repro (documented, not run): the 065dca1 call site was `state.member = member->id` on
// this same input (obs.present true, member null), a 2-byte read at address 0. As the closest
// test-only compile, replace MemberAliasOnSample's body with
// `return present ? member->id : current;` and run this test: the non-null seed Check above runs,
// then the empty-roster call below dies with SIGSEGV. That is a crash, not failing assertions.
// No run of either form is claimed here.
static void SamplePathSurvivesAnEmptyRoster() {
    struct FakeMember {
        S::u16 id;
    };

    S::Peer peer{};
    S::Observed live{};
    live.present = true;
    live.battle_active = true;
    live.silence_ms = 16;

    const FakeMember first{0x23};
    const S::SampleResult seeded = S::ObserveSample(peer, live, &first, 0, 1000, 100);
    Check(seeded.member == 0x23 && seeded.result.count == 0,
          "a live member seeds the alias without opening an episode");

    S::Observed closing = live;
    closing.silence_ms = 1500;
    const S::SampleResult empty =
        S::ObserveSample<FakeMember>(peer, closing, nullptr, seeded.member, 2500, 160);
    Check(empty.member == 0x23, "the empty-roster closing row keeps the last alias");
    Check(empty.result.count >= 1 && empty.result.events[0].kind == S::Kind::kBlackout &&
              empty.result.events[0].start,
          "the empty-roster closing row still emits the blackout start");

    S::Peer live_peer{};
    const FakeMember second{0x24};
    const S::SampleResult seeded_live = S::ObserveSample(live_peer, live, &second, 0, 1000, 100);
    const S::SampleResult closed_live =
        S::ObserveSample(live_peer, closing, &second, seeded_live.member, 2000, 160);
    Check(seeded_live.member == 0x24, "a live member supplies its alias");
    Check(closed_live.member == 0x24 && closed_live.result.count >= 1,
          "a live member's closing row carries its alias");
}

int main() {
    SteadyStateIsSilent();
    BlackoutOpensAndClosesWithLength();
    HoleNeedsTheStallAge();
    FatalIsReportedOnce();
    RouteChangesAreCounted();
    NonMembersAndIdleBattleAreQuiet();
    UnknownFrameIsCarriedAsMinusOne();
    ThePeerLeavingClosesItsEpisodes();
    FieldsCarryNoEndpointAndOnlyNamedValues();
    RosterPositionIsFoundByIdNeverByPosition();
    BattleRosterDecisionIsTestedNotAssumed();
    TickEmissionKeepsEveryClose();
    MemberAliasSurvivesAnEmptyRoster();
    SamplePathSurvivesAnEmptyRoster();
    if (failures != 0) {
        std::printf("p2p-split-log-test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("p2p-split-log-test: ok (14 cases)\n");
    return 0;
}
