// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Split / route episodes for the net-diag log: what a tester's log must show when a 2v2 room
// comes apart.
//
// The 2026-12-09 session could not be explained from the logs because nothing recorded the three
// things a split is made of: which route a pair was on, when a peer stopped answering, and when
// one seat's ordered input stream stopped advancing. This module turns those observations into a
// small, bounded set of episode events:
//
//   * Blackout  - a room peer sent nothing for >= blackout_ms while a battle was running.
//   * Hole      - one seat's ordered input stream has had a gap open for >= hole_ms (the
//                 transport declares a stall at 250 ms and fatal at 3000 ms; this is the
//                 log-only marker a tester can point at).
//   * Fatal     - the ordered channel itself gave up on that seat (reported once).
//   * Route     - a pair's route changed (direct <-> relayed, or a different relay member).
//
// A `split` event is the marker a reader cares about: a blackout, hole or fatal that lasts at
// least split_ms is reported as `split start` when it reaches that threshold, and `split end`
// with its length when the same episode closes. The raw episodes are reported too, so a reader
// can tell a reconnect from a permanent loss.
//
// Rules this file keeps:
//   * header-only and clock-free: the caller passes a monotonic millisecond clock and the battle
//     frame, so every rule is unit-tested without sockets or a running emulator;
//   * identifiers only - a peer is a room member id and a route is an enum, never an address,
//     port or endpoint; the transport turns the id into the salted net-diag alias;
//   * bounded - at most a fixed set of events per peer per call, no timer thread, no allocation;
//   * no verdict on the simulation: nothing here can change a frame, and a missing observation
//     (no channel, no battle) simply reports nothing.

#include <cstddef>
#include <cstdint>
#include <string>

namespace P2PSplitLog {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using i32 = std::int32_t;
using u64 = std::uint64_t;

enum class Kind : u8 {
    kNone = 0,
    kBlackout = 1,
    kHole = 2,
    kFatal = 3,
    kRoute = 4,
};

inline const char* KindName(Kind kind) {
    switch (kind) {
    case Kind::kBlackout:
        return "blackout";
    case Kind::kHole:
        return "hole";
    case Kind::kFatal:
        return "fatal";
    case Kind::kRoute:
        return "route";
    default:
        return "none";
    }
}

inline const char* RouteName(u16 route) {
    return route == 1 ? "relay" : "direct";
}

struct Config {
    // A peer that sends nothing for this long while a battle runs is a blackout.
    u32 blackout_ms = 1000;
    // A seat whose ordered stream has an open gap for this long is a hole. Above the channel's
    // 250 ms stall flag, so a one-frame late key never becomes an episode.
    u32 hole_ms = 1000;
    // A blackout/hole that reached this age is reported as a `split` marker as well.
    u32 split_ms = 1000;
};

// One observation of one room peer, once per diagnostics tick.
struct Observed {
    bool present = false;       // false: not a room peer (never opens or closes an episode)
    bool battle_active = false; // episodes exist only inside a battle
    u16 route = 0;              // 0 direct, 1 relayed
    u16 relay = 0;              // relay member id when route == 1, else 0
    u32 silence_ms = 0;         // time since the last datagram from this peer
    bool has_channel = false;   // an ordered input channel exists for this peer
    bool waiting = false;       // that channel has a gap open
    bool fatal = false;         // that channel passed its fatal deadline
    u32 waiting_ms = 0;         // age of the open gap
    u32 delivered = 0;          // channel counters, carried into the row (never key bytes)
    u32 missing = 0;            // highest ordinal seen minus delivered
    u32 refused = 0;            // admission attempts refused before the channel committed
};

struct Event {
    Kind kind = Kind::kNone;
    bool start = false;   // true = episode opened, false = episode closed
    bool split = false;   // true = the split marker for this episode, not the raw episode
    u32 length_ms = 0;    // closed episodes: duration; open: 0
    i32 frame = -1;       // battle frame at this report (-1 when unknown)
    i32 start_frame = -1; // battle frame when the episode opened
    u16 route = 0;
    u16 relay = 0;
    u32 changes = 0;   // route changes seen so far (route events)
    u32 delivered = 0; // channel counters at report time
    u32 missing = 0;
    u32 refused = 0;
};

// Per-peer state. Plain data, so a caller can keep it in any container.
struct Peer {
    bool seen = false;
    u16 route = 0;
    u16 relay = 0;
    u32 changes = 0;

    bool blackout_open = false;
    u64 blackout_since_ms = 0;
    i32 blackout_frame = -1;
    u32 blackout_peak_ms = 0;

    bool hole_open = false;
    u64 hole_since_ms = 0;
    i32 hole_frame = -1;
    u32 hole_peak_ms = 0;

    bool fatal_reported = false;

    bool split_open = false;
    u64 split_since_ms = 0;
    i32 split_frame = -1;
    Kind split_kind = Kind::kNone;

    i32 last_frame = -1;
};

// Fixed-size result: a close, a route change, an open and a split marker at most.
struct Result {
    static constexpr std::size_t kMax = 6;
    Event events[kMax];
    std::size_t count = 0;

    void Push(const Event& event) {
        if (count < kMax) {
            events[count++] = event;
        }
    }
};

namespace Detail {

inline u32 Age(u64 now_ms, u64 since_ms) {
    return now_ms >= since_ms ? static_cast<u32>(now_ms - since_ms) : 0;
}

inline Event MakeEvent(Kind kind, bool start, i32 frame, const Observed& obs) {
    Event event{};
    event.kind = kind;
    event.start = start;
    event.frame = frame;
    event.start_frame = frame;
    event.route = obs.route;
    event.relay = obs.relay;
    event.delivered = obs.delivered;
    event.missing = obs.missing;
    event.refused = obs.refused;
    return event;
}

} // namespace Detail

// One observation. `now_ms` is any monotonic millisecond clock; `frame` is the battle frame this
// observation belongs to (-1 when unknown). Returns the events the caller must log, in order.
inline Result Observe(Peer& peer, const Observed& obs, u64 now_ms, i32 frame,
                      const Config& cfg = Config{}) {
    Result out{};
    if (frame >= 0) {
        peer.last_frame = frame;
    }
    const bool battle = obs.battle_active;
    if (!obs.present) {
        // The peer left the room (or its row expired): whatever was open ends here, with its
        // length, so the file never keeps an episode `open` forever. The route is forgotten, so
        // a peer that comes back seeds itself again instead of logging a change it never saw.
        if (peer.blackout_open) {
            Event event = Detail::MakeEvent(Kind::kBlackout, false, frame, obs);
            event.length_ms = Detail::Age(now_ms, peer.blackout_since_ms);
            event.start_frame = peer.blackout_frame;
            event.route = peer.route;
            event.relay = peer.relay;
            out.Push(event);
        }
        if (peer.hole_open) {
            Event event = Detail::MakeEvent(Kind::kHole, false, frame, obs);
            event.length_ms = Detail::Age(now_ms, peer.hole_since_ms);
            event.start_frame = peer.hole_frame;
            event.route = peer.route;
            event.relay = peer.relay;
            out.Push(event);
        }
        if (peer.split_open) {
            Event event = Detail::MakeEvent(peer.split_kind, false, frame, obs);
            event.split = true;
            event.length_ms = Detail::Age(now_ms, peer.split_since_ms);
            event.start_frame = peer.split_frame;
            event.route = peer.route;
            event.relay = peer.relay;
            out.Push(event);
        }
        peer = Peer{};
        return out;
    }

    const bool blackout = battle && obs.silence_ms >= cfg.blackout_ms;
    const bool hole = battle && obs.has_channel && obs.waiting_ms >= cfg.hole_ms;
    const bool fatal = battle && obs.has_channel && obs.fatal;

    // Route changes are logged in and out of a battle: a pair that moves onto the relay before
    // the fight is exactly the path the fight will use. The first observation only seeds state.
    if (obs.route != peer.route || obs.relay != peer.relay) {
        const bool first = !peer.seen;
        peer.route = obs.route;
        peer.relay = obs.relay;
        if (!first) {
            ++peer.changes;
            Event event = Detail::MakeEvent(Kind::kRoute, true, frame, obs);
            event.changes = peer.changes;
            out.Push(event);
        }
    }
    peer.seen = true;

    // Close first, then open: a reader sees the old episode end before a new one starts.
    if (peer.blackout_open && !blackout) {
        Event event = Detail::MakeEvent(Kind::kBlackout, false, frame, obs);
        event.length_ms = Detail::Age(now_ms, peer.blackout_since_ms);
        event.start_frame = peer.blackout_frame;
        out.Push(event);
        peer.blackout_open = false;
        peer.blackout_peak_ms = 0;
    }
    if (peer.hole_open && !hole) {
        Event event = Detail::MakeEvent(Kind::kHole, false, frame, obs);
        event.length_ms = Detail::Age(now_ms, peer.hole_since_ms);
        event.start_frame = peer.hole_frame;
        out.Push(event);
        peer.hole_open = false;
        peer.hole_peak_ms = 0;
    }
    // The split marker closes with the episode that opened it, never with a different one.
    if (peer.split_open) {
        const bool ended = (peer.split_kind == Kind::kBlackout && !blackout) ||
                           (peer.split_kind == Kind::kHole && !hole) ||
                           (peer.split_kind == Kind::kFatal && !fatal);
        if (ended) {
            Event event = Detail::MakeEvent(peer.split_kind, false, frame, obs);
            event.split = true;
            event.length_ms = Detail::Age(now_ms, peer.split_since_ms);
            event.start_frame = peer.split_frame;
            out.Push(event);
            peer.split_open = false;
            peer.split_kind = Kind::kNone;
        }
    }

    if (blackout && !peer.blackout_open) {
        peer.blackout_open = true;
        peer.blackout_since_ms = now_ms >= obs.silence_ms ? now_ms - obs.silence_ms : now_ms;
        peer.blackout_frame = frame;
        peer.blackout_peak_ms = obs.silence_ms;
        out.Push(Detail::MakeEvent(Kind::kBlackout, true, frame, obs));
    } else if (blackout && obs.silence_ms > peer.blackout_peak_ms) {
        peer.blackout_peak_ms = obs.silence_ms;
    }
    if (hole && !peer.hole_open) {
        peer.hole_open = true;
        peer.hole_since_ms = now_ms >= obs.waiting_ms ? now_ms - obs.waiting_ms : now_ms;
        peer.hole_frame = frame;
        peer.hole_peak_ms = obs.waiting_ms;
        out.Push(Detail::MakeEvent(Kind::kHole, true, frame, obs));
    } else if (hole && obs.waiting_ms > peer.hole_peak_ms) {
        peer.hole_peak_ms = obs.waiting_ms;
    }
    if (fatal && !peer.fatal_reported) {
        peer.fatal_reported = true;
        Event event = Detail::MakeEvent(Kind::kFatal, true, frame, obs);
        event.length_ms = obs.waiting_ms;
        out.Push(event);
    } else if (!fatal) {
        peer.fatal_reported = false;
    }

    // The split marker: the raw episode that reached split_ms is the one that opened it.
    if (!peer.split_open) {
        if (blackout && peer.blackout_peak_ms >= cfg.split_ms) {
            peer.split_open = true;
            peer.split_since_ms = peer.blackout_since_ms;
            peer.split_frame = peer.blackout_frame;
            peer.split_kind = Kind::kBlackout;
            Event event = Detail::MakeEvent(Kind::kBlackout, true, peer.blackout_frame, obs);
            event.split = true;
            event.start_frame = peer.blackout_frame;
            out.Push(event);
        } else if (hole && peer.hole_peak_ms >= cfg.split_ms) {
            peer.split_open = true;
            peer.split_since_ms = peer.hole_since_ms;
            peer.split_frame = peer.hole_frame;
            peer.split_kind = Kind::kHole;
            Event event = Detail::MakeEvent(Kind::kHole, true, peer.hole_frame, obs);
            event.split = true;
            event.start_frame = peer.hole_frame;
            out.Push(event);
        } else if (fatal) {
            peer.split_open = true;
            peer.split_since_ms = now_ms;
            peer.split_frame = frame;
            peer.split_kind = Kind::kFatal;
            Event event = Detail::MakeEvent(Kind::kFatal, true, frame, obs);
            event.split = true;
            out.Push(event);
        }
    }
    return out;
}

// Where this cab sits in the room order the matching server listed. -1 when the local member is
// not in that list. The 2026-12-15 IB study found code that assumed "entry 0 is me" and so
// mislabelled a seat in 4-player matches; this is the number to compare with the local pad index
// before any code may assume a position. Our transport keys everything on member ids, never on a
// position, so this is diagnostics only.
inline int SelfRosterPosition(const u16* ids, std::size_t count, u16 self) {
    if (ids == nullptr || self == 0) {
        return -1;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (ids[i] == self) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// One place builds the JSON field body a row carries, so the transport and the test format the
// same fields. `member_alias` / `relay_alias` are the writer's salted aliases ('' when none);
// this function never sees an address, a port, an endpoint or a key byte, and the only numbers it
// writes are battle frames, durations and plain counters. A relay alias is written only for a
// relayed route, so a direct row cannot imply a relay peer.
inline std::string FormatFields(const Event& event, const std::string& member_alias,
                                const std::string& relay_alias) {
    std::string fields = "\"member\":\"" + member_alias + "\",\"route\":\"" +
                         RouteName(event.route) + "\"";
    if (event.route == 1 && !relay_alias.empty()) {
        fields += ",\"relay\":\"" + relay_alias + "\"";
    }
    fields += ",\"frame\":" + std::to_string(static_cast<long long>(event.frame));
    fields += ",\"length_ms\":" + std::to_string(static_cast<unsigned long long>(event.length_ms));
    if (event.kind == Kind::kRoute) {
        fields += ",\"changes\":" + std::to_string(static_cast<unsigned long long>(event.changes));
        return fields;
    }
    fields += ",\"start_frame\":" +
              std::to_string(static_cast<long long>(event.start_frame));
    fields += ",\"delivered\":" +
              std::to_string(static_cast<unsigned long long>(event.delivered));
    fields += ",\"missing\":" + std::to_string(static_cast<unsigned long long>(event.missing));
    fields += ",\"refused\":" + std::to_string(static_cast<unsigned long long>(event.refused));
    fields += ",\"state\":\"";
    fields += event.start ? "start" : "end";
    fields += "\"";
    if (event.split) {
        // Only the marker carries the kind: the raw rows are already named by their event.
        fields += ",\"kind\":\"";
        fields += KindName(event.kind);
        fields += "\"";
    }
    return fields;
}

// What the battle-start row needs, decided here so the transport and the test share one rule.
// The server's list is used when it has one; otherwise the transport's member ids are sorted (a
// deterministic order, labelled `id`). Emitted only when the list holds at least three members: a
// 1v1 has no seat-order question.
struct RosterView {
    bool emit = false;
    int seat = -1;
    int self_pos = -1;
    unsigned members = 0;
    bool server_order = false;
    u16 ids[8] = {};
};

inline RosterView BuildBattleRoster(const u16* server_ids, std::size_t server_count,
                                    const u16* member_ids, std::size_t member_count, u16 self,
                                    int seat) {
    RosterView view{};
    view.seat = seat;
    std::size_t count = 0;
    if (server_ids != nullptr && server_count > 0) {
        view.server_order = true;
        for (std::size_t i = 0; i < server_count && count < 8; ++i) {
            if (server_ids[i] != 0) {
                view.ids[count++] = server_ids[i];
            }
        }
    } else {
        for (std::size_t i = 0; i < member_count && count < 8; ++i) {
            if (member_ids[i] != 0) {
                view.ids[count++] = member_ids[i];
            }
        }
        // Insertion sort over at most eight ids: no <algorithm> std::sort (GCC 16 flags its
        // inlining on a returned member array as an out-of-bounds write under -Werror).
        for (std::size_t i = 1; i < count; ++i) {
            const u16 value = view.ids[i];
            std::size_t j = i;
            while (j > 0 && view.ids[j - 1] > value) {
                view.ids[j] = view.ids[j - 1];
                --j;
            }
            view.ids[j] = value;
        }
    }
    view.members = static_cast<unsigned>(count);
    view.self_pos = SelfRosterPosition(view.ids, count, self);
    view.emit = count >= 3;
    return view;
}

// One diagnostics tick's rows. A closing row (and the marker that closes with its episode) is
// written before any new start, so a bounded tick can only lose a start - never the end of an
// episode that is already in the file. Header-only and type-generic so the transport's row type
// and the test's can both use it; `Row` must expose `.event` (an Event).
template <typename Row, typename EmitFn>
inline std::size_t EmitTickRows(const Row* rows, std::size_t count, std::size_t cap,
                                EmitFn&& emit) {
    std::size_t emitted = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const bool want_start = pass == 1;
        for (std::size_t i = 0; i < count && emitted < cap; ++i) {
            if (rows[i].event.start != want_start) {
                continue;
            }
            emit(rows[i]);
            ++emitted;
        }
    }
    return emitted;
}

// The battle-start roster row, built here so the transport and the writer test format the same
// fields. `roster` is the comma-joined list of salted member aliases in the listed order;
// `server_order` says whether that order is the matching server's or the sorted member-id fallback.
inline std::string FormatBattleRoster(int seat, int self_pos, unsigned members, bool server_order,
                                      const std::string& self_alias, const std::string& roster,
                                      i32 frame) {
    const int matches = (seat >= 0 && self_pos >= 0) ? (seat == self_pos ? 1 : 0) : -1;
    return "\"seat\":" + std::to_string(seat) + ",\"seat_source\":\"" +
           (seat >= 0 ? "pad" : "unknown") + "\",\"pos_matches_pad\":" +
           std::to_string(matches) + ",\"members\":" + std::to_string(members) +
           ",\"self_pos\":" + std::to_string(self_pos) + ",\"order\":\"" +
           (server_order ? "server" : "id") + "\",\"self\":\"" + self_alias +
           "\",\"roster\":\"" + roster + "\",\"frame\":" +
           std::to_string(static_cast<long long>(frame));
}

// A relay rule or grant that ran out. The TTL is deliberately not reported: a grant is normally
// refreshed to 30 s but is retired after a 1 s grace once the source reports the direct link, so a
// single number would be wrong for exactly the interesting case. The row's ts_ns is the ordering key.
inline std::string FormatRelayExpired(const char* kind, const std::string& member,
                                      const std::string& dst, const std::string& relay) {
    return std::string("\"kind\":\"") + kind + "\",\"member\":\"" + member +
           "\",\"dst\":\"" + dst + "\",\"relay\":\"" + relay + "\"";
}

// The room-member alias kept beside an episode. A sample can be present without a resolving
// MemberEntry: the roster is cleared at disband (or never ran under relay-disabled play) while the
// ordered channels are still open. Only a resolved member may supply a new id, and a null member
// must never be dereferenced; otherwise the last known alias is kept so a closing row still names
// the member. See SplitStateEmit in p2p_sockets.cpp. Type-generic so the test's member and the
// transport's P2PRelayPolicy::MemberEntry share one implementation.
template <typename Member>
inline u16 MemberAliasOnSample(bool present, const Member* member, u16 current) {
    return (present && member != nullptr) ? member->id : current;
}

// One sample's split transition: the alias update that used to be the disband-crash site, plus the
// episode state machine, in one place so the transport and the regression test run the same code.
// `member` may be null: a live ordered channel can outlive the room roster.
struct SampleResult {
    Result result;
    u16 member = 0;
};

template <typename Member>
inline SampleResult ObserveSample(Peer& peer, const Observed& obs, const Member* member,
                                  u16 current_member, u64 now_ms, i32 frame) {
    const u16 member_id = MemberAliasOnSample(obs.present, member, current_member);
    const Result result = Observe(peer, obs, now_ms, frame);
    return {result, member_id};
}

} // namespace P2PSplitLog
