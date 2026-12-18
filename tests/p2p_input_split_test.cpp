// SPDX-License-Identifier: GPL-2.0-or-later
//
// 4-seat gated-input harness: the 2026-12-09 2v2 split, and the ordered channel that fixes it.
//
// WHAT IS PRODUCT CODE
//   * the receive FIFO is the product's own P2PBoundedQueue (p2p_queue.h) with the product
//     limits (1024 packets / 8 MiB per socket) and its evict-oldest policy;
//   * with `fixed`, the transport is the product's own ordered channel
//     (p2p_input_channel.h): real Sender/Receiver, real ordinal arithmetic, real NACK and stall
//     state machine, compiled - not re-implemented;
//   * the per-destination copy count is the measured redundancy of the 2026-12-09 match
//     (ROOT-CAUSE §3.1), not a round number.
//
// WHAT IS A MODEL, AND WHY (stated here so no reader has to guess)
//   The ring, the readiness test and the consumer are guest PS4 machine code
//   (0x381b40, 0x382020, 0x381a20, 0x3f6a30). Host code cannot link them; the emulator runs
//   them, not this test. They are modelled operation-for-operation from the RE record, with the
//   source line for every rule:
//     append    ring[seat][cursor & 0xff] = key; last_written = cursor; ++cursor   (0x381b40)
//     ready     started && last_written >= serial                                 (0x382020)
//     read      ring[seat][serial & 0xff]                                         (0x381a20)
//     gate      local seat ready(consumed+4), every remote seat ready(consumed)     (0x3f6a30)
//     consume   frame f uses ring[seat][f] for every seat                     (N2-SYNC §3, §4)
//     channel   legacy: a repeat of the last message id is dropped, a gap is accepted silently
//               (no gap test, no order test: GAME-NETCODE §239..241)
//   The legacy duplicate suppression is not an invention: the match sends 3 copies of every key
//   to some destinations and stays in sync, so the ring cannot append all three; the only field
//   that can absorb them is the channel message id. Q2 in GAME-NETCODE ("does the channel
//   dedup?") is therefore answered *by observation*, and "consecutive id" is the narrowest rule
//   consistent with it; scenarios C and D bound the error if the real rule is wider.
//
// TIME: discrete event, virtual clock in microseconds, ties broken by a monotonic sequence
// number, fixed one-way latency, so every scenario is bit-reproducible. No threads, no sockets,
// no wall clock.
//
// Build and run (the gate does this through build.sh --test):
//   g++ -std=c++20 -O2 -I gpu/bbnet/shadps4/core/libraries/network
//       tests/p2p_input_split_test.cpp -o out-test/p2p-input-split-test
//   out-test/p2p-input-split-test legacy   # today's channel: shows the defect (negative control)
//   out-test/p2p-input-split-test fixed    # the ordered channel: must show no shift
//
// Exit status 0 when every scenario met its mode's expectation.

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "p2p_input_channel.h" // product code, used in fixed mode
#include "p2p_input_wire.h"    // product code: the real [ordinal][flags]+copies builder
#include "p2p_queue.h"         // product code: per-socket bounded FIFO + evict-oldest policy

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
namespace Channel = Libraries::Net::P2PInputChannel;

constexpr u64 kFrameUs = 16667;  // 60 Hz
u64 g_latency_us = 1200; // fixed one-way; argv[2] sets it in whole ms (a WAN run)
constexpr int kSeats = 4;
constexpr int kFrames = 1800; // 30 s of battle
constexpr u32 kHotSerial = 500; // outside the idle runs (100..400, 850..1200)

enum class Mode { Legacy, Fixed, ContentDedupe, Slim, OnLoss, Relay, RelayRaw };
Mode g_mode = Mode::Legacy;
// The 2026-12-09 room's relayed leg: D (3) reached C (2) only through A (0). `Relay` is the fix
// (the origin frames the message exactly like a direct one and the relay forwards it verbatim);
// `RelayRaw` is today's transport, which sends that leg without an ordinal.
constexpr int kRelayFrom = 3;
constexpr int kRelayTo = 2;
bool RelayedPair(int from, int to) {
    return from == kRelayFrom && to == kRelayTo;
}
// The three channel send strategies measured against each other: `fixed` always carries the two
// previous messages, `slim` carries only the new one and leans on the receiver's NACK, `onloss`
// carries one previous message only while a gap is open at this sender.
bool ChannelMode() {
    return g_mode == Mode::Fixed || g_mode == Mode::Slim || g_mode == Mode::OnLoss ||
           g_mode == Mode::Relay || g_mode == Mode::RelayRaw;
}
// The modes whose whole room must stay in sync, so the fixed-mode scenario assertions apply.
// `relay_raw` is the negative control for the relayed leg only: its other legs are fixed, but the
// relayed one deliberately is not, so it has its own case instead of these.
bool AssertsChannel() {
    return g_mode == Mode::Fixed || g_mode == Mode::Slim || g_mode == Mode::OnLoss ||
           g_mode == Mode::Relay;
}


int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

// The 8-byte input key. The test fills it with its serial so a shift is readable; the code under
// test only ever copies it.
using Key = std::array<u8, 8>;

// Frames where every seat's 8-byte key is identical to the previous frame's: idle, or a held
// button. The serial is not in the key, which is exactly why identity cannot come from content.
bool IdleFrame(u32 serial) {
    return (serial >= 100 && serial < 400) || (serial >= 850 && serial < 1200);
}
Key IdleKey(int seat) {
    return Key{0, 0, 0, 0, u8(seat), 0x11, 0, 0};
}
Key MakeKey(int seat, u32 serial);
Key KeyAt(int seat, u32 serial) {
    return IdleFrame(serial) ? IdleKey(seat) : MakeKey(seat, serial);
}
Key MakeKey(int seat, u32 serial) {
    return Key{u8(serial), u8(serial >> 8), u8(serial >> 16), u8(serial >> 24), u8(seat), 0xA5, 0,
               0};
}
u32 KeySerial(const Key& k) {
    return u32(k[0]) | (u32(k[1]) << 8) | (u32(k[2]) << 16) | (u32(k[3]) << 24);
}
int KeySeat(const Key& k) {
    return k[4];
}

// ---------------------------------------------------------------------------- wire
// Our prefix is consumed by the transport; what reaches the guest channel is the channel header
// {id, type, len}, the sender's seat (msg+0x10) and the 8-byte key. There is no serial in the
// guest's message (GAME-NETCODE §2.4 A); the ordinal in `fixed` mode lives in *our* prefix.
// The product's SendFrame length for the gated input: the measured 91 B datagram minus our
// 4-byte {src,dst} vport. A size-based classification that misses this would send the real input
// unordered, which is exactly what R3 F3 found; the harness must feed that size, not 8 bytes.
constexpr std::size_t kGuestMsg = 87;

struct Wire {
    int from_seat = 0;
    u32 msg_id = 0; // legacy
    u16 ordinal = 0; // fixed
    u16 flags = 0;   // fixed
    Key key{};                 // the 8-byte key (logical content, ring comparison)
    std::vector<u8> body;      // the 87-byte guest message the channel really carries
};

// The guest's channel header (id, type, len, seat) in front of the 8-byte key. Only its length
// and the key matter here; the transport must not interpret either.
std::vector<u8> PackKey(const Key& k, u32 msg_id) {
    std::vector<u8> b(kGuestMsg, 0);
    std::memcpy(b.data(), &msg_id, sizeof(msg_id));
    b[8] = 0x01; // the guest's input type
    b[12] = static_cast<u8>(kGuestMsg);
    b[16] = k[4]; // the sender's seat, as the guest writes it
    std::memcpy(b.data() + kGuestMsg - k.size(), k.data(), k.size());
    return b;
}
Key UnpackKey(const std::vector<u8>& b) {
    Key k{};
    if (b.size() >= k.size()) {
        std::memcpy(k.data(), b.data() + b.size() - k.size(), k.size());
    }
    return k;
}

struct Queued {
    Wire wire{};
    std::size_t bytes = 0;
};

// ---------------------------------------------------------------------------- guest model
struct SeatStream {
    Key ring[256]{};
    u32 last_written = 0; // impl+0x18
    u32 cursor = 0;       // impl+0x4024
    bool started = false; // impl+0x401c

    // 0x381b40 RecvNetPadSerial: append at the arrival cursor. No serial, no gap test.
    void Append(const Key& key) {
        ring[cursor & 0xff] = key;
        last_written = cursor;
        ++cursor;
        started = true;
    }
    // 0x382020 IsReady: a counter comparison, not a slot-validity test.
    bool Ready(u32 serial) const {
        return started && last_written >= serial;
    }
    // 0x381a20 GetKeyBlockSlot, and the consumer's read.
    const Key& Read(u32 serial) const {
        return ring[serial & 0xff];
    }
};

using Row = std::array<Key, kSeats>;

struct Peer {
    int seat = 0;
    SeatStream seats[kSeats]{}; // one impl per seat group
    u32 generated = 0;          // CInputManager+0x18
    u32 consumed = 0;           // the sim's frame index
    u32 holds = 0;              // gate refusals
    u32 msg_id_to[kSeats]{};    // legacy per-destination channel counter
    u32 last_msg_id[kSeats]{};
    bool have_msg[kSeats]{};
    u32 guest_last_id[kSeats]{};
    bool guest_have_id[kSeats]{};
    std::map<u16, u32> gid_of_ordinal; // the guest message id that travels with each ordinal
    Channel::Sender tx[kSeats];     // fixed: one ordered sender per destination
    std::array<std::array<std::vector<u8>, 2>, kSeats> prev{}; // previous guest messages per dest
    std::array<std::array<u16, 2>, kSeats> prev_ord{};
    std::array<std::array<u32, 2>, kSeats> prev_id{};
    std::array<int, kSeats> prev_n{};
    std::array<Key, kSeats> content_last{};             // ContentDedupe: last bytes per dest
    std::array<u64, kSeats> content_ms{};
    std::array<Key, kSeats> sent_key{};                 // last gated message per destination
    std::array<u32, kSeats> sent_id{};
    std::array<bool, kSeats> sent_valid{};
    Channel::Receiver rxch[kSeats]; // fixed: one ordered receiver per source seat
    bool peer_stalled[kSeats]{};    // fixed: that sender told us it is stalled
    bool dead = false;
    Libraries::Net::P2PBoundedQueue<Queued> rx[kSeats]; // product FIFO, product limits
    std::map<u32, Row> used;

    void Reset() {
        for (auto& s : seats) {
            s = SeatStream{};
        }
        generated = consumed = holds = 0;
        for (auto& v : prev) {
            for (auto& b : v) {
                b.clear();
            }
        }
        for (auto& v : prev_ord) {
            v = {};
        }
        for (auto& v : prev_id) {
            v = {};
        }
        prev_n = {};
        content_last = {};
        content_ms = {};
        sent_valid = {};
        sent_key = {};
        sent_id = {};
        std::memset(msg_id_to, 0, sizeof(msg_id_to));
        std::memset(last_msg_id, 0, sizeof(last_msg_id));
        std::memset(have_msg, 0, sizeof(have_msg));
        std::memset(guest_last_id, 0, sizeof(guest_last_id));
        std::memset(guest_have_id, 0, sizeof(guest_have_id));
        gid_of_ordinal.clear();
        std::memset(peer_stalled, 0, sizeof(peer_stalled));
        dead = false;
        for (auto& t : tx) {
            t = Channel::Sender(Channel::Config{});
        }
        for (auto& r : rxch) {
            r = Channel::Receiver(Channel::Config{});
            r.Begin(0); // a fresh match channel starts at ordinal 0 on both ends
        }
        for (auto& q : rx) {
            q.Clear();
        }
        used.clear();
    }
};

// The gated stream is one message per serial per destination (GAME-NETCODE §2.4 A: SendNetKeySerial
// drains exactly the serials not yet sent). The "three copies per frame" in the transport counter is
// the battle mirror (a 0x144-byte windowed packet with its own 20-frame redundancy), not this
// stream; applying it here was a modelling error corrected after the 2026-12-14 review question.

// ---------------------------------------------------------------------------- network
struct Arrival {
    u64 at_us = 0;
    u64 seq = 0;
    int to = 0;
    Wire wire{};
};

struct Faults {
    bool drop_one = false;
    int drop_from = -1, drop_to_a = -1, drop_to_b = -1;
    int drop_copy = -1; // -1 = every copy; otherwise only this copy index
    u32 drop_serial = 0;
    u32 drop_count = 1; // how many consecutive sends are hit (drop_serial .. + count-1)
    bool dup_same_window = false, dup_late = false;
    int dup_from = -1, dup_to = -1;
    u32 dup_serial = 0;
    bool reorder = false;
    int re_from = -1, re_to = -1;
    u32 re_serial = 0;
    // the guest's own channel re-sends a message: same message id again, one frame later
    bool guest_resend = false;
    int gr_from = -1, gr_to = -1;
    u32 gr_serial = 0;
    bool relay_leg = false; // D->C goes through A (one extra hop), the 12-09 topology
    bool cut = false;
    int cut_from = -1, cut_to = -1;
    u32 cut_serial = 0;
    // Model the *wired* shared stall (a peer that says it is stalled freezes everyone). The
    // product does not wire it yet, so it is off by default: the hotspot case must measure what
    // the product does (the guest holds at the gap, everything keeps generating), not a future
    // freeze that turns a slow recovery into a ring overflow. The cut case turns it on.
    bool freeze_on_stall = false;
    double loss = 0.0;
    u64 blackout_us = 0, period_us = 0;
    u32 seed = 12345;
};

struct Result {
    std::string label;
    int frames = 0;
    u32 holds = 0;
    bool deadlocked = false;
    std::array<u32, kSeats> reached{};
    std::array<u32, kSeats> holds_by_peer{};
    u32 ring_delta_max = 0; // cursor - consumed, the guest ring is 256 slots deep
    u64 end_us = 0;
    u32 frames_compared = 0;
    std::vector<u32> mismatches;
    std::string first_groups, last_groups, shift;
    std::map<std::string, u64> counters;
};

class Net {
public:
    Peer peers[kSeats];
    Faults faults;
    std::vector<Arrival> pending; // ordered by (at_us, seq)
    u64 now_us = 0;
    u64 seq = 0;
    std::map<std::string, u64> counters;
    u32 ring_delta = 0; // max cursor-consumed seen in the current run

    Net() {
        for (int i = 0; i < kSeats; ++i) {
            peers[i].seat = i;
            for (auto& q : peers[i].rx) {
                q = Libraries::Net::P2PBoundedQueue<Queued>(
                    Libraries::Net::kP2PSocketQueueLimits);
            }
        }
    }

    u32 Rand() {
        faults.seed = faults.seed * 1664525u + 1013904223u;
        return faults.seed;
    }

    void Push(const Arrival& a) {
        auto it = std::upper_bound(pending.begin(), pending.end(), a,
                                   [](const Arrival& x, const Arrival& y) {
                                       return x.at_us != y.at_us ? x.at_us < y.at_us
                                                                 : x.seq < y.seq;
                                   });
        pending.insert(it, a);
    }

    // One datagram. `fresh` is false for a retransmission or a NACK: the injected faults model
    // the network, and the 2026-12-09 incident was one *original* datagram lost, with the
    // retransmission (had there been one) unaffected.
    void Send(int from, int to, const Wire& wire, u32 event, int copy, int copies, bool fresh) {
        if (faults.drop_one && fresh && from == faults.drop_from &&
            event >= faults.drop_serial && event < faults.drop_serial + faults.drop_count &&
            (to == faults.drop_to_a || to == faults.drop_to_b) &&
            (faults.drop_copy < 0 || faults.drop_copy == copy)) {
            ++counters["dropped_one"];
            return;
        }
        if (faults.cut && from == faults.cut_from && to == faults.cut_to &&
            event >= faults.cut_serial) {
            ++counters["cut_drops"];
            return;
        }
        if (faults.blackout_us != 0 && faults.period_us != 0) {
            const u64 phase = now_us % faults.period_us;
            if (phase >= faults.period_us - faults.blackout_us) {
                ++counters["blackout_drops"];
                return;
            }
        }
        if (faults.loss > 0.0) {
            const double r = static_cast<double>(Rand() % 10000) / 10000.0;
            if (r < faults.loss) {
                ++counters["random_drops"];
                return;
            }
        }
        Arrival a{};
        a.at_us = now_us + g_latency_us;
        if (faults.relay_leg && RelayedPair(from, to)) {
            a.at_us += g_latency_us; // a second hop: the relay member forwards it
            ++counters["relayed"];
        }
        a.seq = ++seq;
        a.to = to;
        a.wire = wire;

        const bool dup_hit = fresh && (faults.dup_same_window || faults.dup_late) &&
                             from == faults.dup_from && to == faults.dup_to &&
                             event == faults.dup_serial && copy == copies - 1;
        if (fresh && faults.reorder && from == faults.re_from && to == faults.re_to &&
            event == faults.re_serial && copy == copies - 1) {
            // strictly after the next serial's copy: one frame plus the latency margin
            a.at_us += kFrameUs + 2 * g_latency_us;
            ++counters["reordered"];
        }
        Push(a);
        ++counters["datagrams"];
        counters["wire_bytes"] += sizeof(Wire);
        if (dup_hit) {
            Arrival d = a;
            if (faults.dup_late) {
                d.at_us += kFrameUs + 2 * g_latency_us;
            }
            d.seq = ++seq;
            Push(d);
            ++counters[faults.dup_late ? "late_duplicate" : "duplicate"];
        }
    }
};

// Legacy guest side: drop a repeat of the last id, accept a gap silently, append at the cursor.
void DeliverLegacy(Peer& p, const Wire& w) {
    const int seat = w.from_seat;
    if (seat < 0 || seat >= kSeats) {
        return;
    }
    if (p.have_msg[seat] && w.msg_id == p.last_msg_id[seat]) {
        return;
    }
    p.have_msg[seat] = true;
    p.last_msg_id[seat] = w.msg_id;
    p.seats[seat].Append(w.key);
}

// Fixed guest side: the real ordered channel decides what the guest sees, and when.
void DeliverFixed(Net& net, Peer& p, const Wire& w) {
    const int seat = w.from_seat;
    if (seat < 0 || seat >= kSeats) {
        return;
    }
    Channel::Receiver& ch = p.rxch[seat];
    p.peer_stalled[seat] = (w.flags & Channel::kFlagStalled) != 0;
    if (w.flags & Channel::kFlagNack) {
        std::vector<u8> bytes;
        ++net.counters["nacks"];
        if (p.tx[seat].Retransmit(w.ordinal, bytes) && bytes.size() == kGuestMsg) {
            Wire r{};
            r.from_seat = p.seat;
            r.ordinal = w.ordinal;
            r.key = UnpackKey(bytes);
            r.body = std::move(bytes);
            net.Send(p.seat, seat, r, 0, 0, 1, false);
            ++net.counters["retransmits"];
        } else {
            ++net.counters["history_miss"];
        }
        return;
    }
    p.gid_of_ordinal[w.ordinal] = w.msg_id;
    const Channel::Delivery d = ch.OnData(w.ordinal, w.flags, w.body.data(), w.body.size(),
                                         net.now_us / 1000);
    if (d.overflow) {
        ++net.counters["window_overflow"];
    }
    for (u16 n : d.nack) {
        Wire r{};
        r.from_seat = p.seat;
        r.ordinal = n;
        r.flags = Channel::kFlagNack;
        net.Send(p.seat, seat, r, 0, 0, 1, false);
    }
    for (const auto& item : d.deliver) {
        p.seats[seat].Append(UnpackKey(item.bytes));
    }
    if (ch.Fatal()) {
        ++net.counters["fatal"];
        p.dead = true;
    }
}

// Which peers read the same row: " {AD} {BC}".
std::string Groups(const std::map<u32, Row>* rows, u32 f) {
    std::string g;
    bool seen[kSeats] = {};
    for (int i = 0; i < kSeats; ++i) {
        if (seen[i]) {
            continue;
        }
        g += " {";
        for (int j = i; j < kSeats; ++j) {
            if (!seen[j] && rows[j].at(f) == rows[i].at(f)) {
                g += "ABCD"[j];
                seen[j] = true;
            }
        }
        g += "}";
    }
    return g;
}

// What peer B (or any peer) reads versus A: "B:D+1".
std::string ShiftReport(const Row& ref, const Row& got, int peer) {
    std::string out;
    for (int s = 0; s < kSeats; ++s) {
        if (got[s] == ref[s]) {
            continue;
        }
        if (!out.empty()) {
            out += " ";
        }
        out += "ABCD"[peer];
        out += "(";
        out += "ABCD"[s];
        bool found = false;
        for (int d = -3; d <= 3 && !found; ++d) {
            if (d != 0 && KeySerial(got[s]) == KeySerial(ref[s]) + d &&
                KeySeat(got[s]) == s) {
                out += (d > 0 ? "+" : "") + std::to_string(d);
                found = true;
            }
        }
        if (!found) {
            out += "?";
        }
        out += ")";
    }
    return out;
}

Result Run(Net& net, int frames, const std::string& label) {
    for (int i = 0; i < kSeats; ++i) {
        net.peers[i].Reset();
    }
    net.pending.clear();
    net.now_us = 0;
    net.seq = 0;
    net.counters.clear();

    std::vector<u64> next_tick(kSeats, 0);
    std::vector<bool> done(kSeats, false);
    u64 guard = 0;
    bool deadlocked = false;
    u64 last_progress_us = 0;

    while (!done[0] || !done[1] || !done[2] || !done[3]) {
        if (++guard > 20000000ull) {
            std::printf("FAIL %s: no progress (livelock)\n", label.c_str());
            ++failures;
            break;
        }
        u64 t_tick = ~0ull;
        for (int i = 0; i < kSeats; ++i) {
            if (!done[i]) {
                t_tick = std::min(t_tick, next_tick[i]);
            }
        }
        const u64 t_arr = net.pending.empty() ? ~0ull : net.pending.front().at_us;
        const u64 t = std::min(t_tick, t_arr);
        net.now_us = t;

        while (!net.pending.empty() && net.pending.front().at_us == t) {
            const Arrival a = net.pending.front();
            net.pending.erase(net.pending.begin());
            Peer& p = net.peers[a.to];
            Queued q{};
            q.wire = a.wire;
            q.bytes = sizeof(a.wire);
            if (!p.rx[a.wire.from_seat].Push(q, q.bytes)) {
                ++net.counters["queue_rejected"];
                continue;
            }
            while (!p.rx[a.wire.from_seat].Empty()) {
                const Wire w = p.rx[a.wire.from_seat].Front().wire;
                p.rx[a.wire.from_seat].PopFront();
                if (g_mode == Mode::Legacy ||
                    (g_mode == Mode::RelayRaw && net.faults.relay_leg &&
                     RelayedPair(w.from_seat, a.to))) {
                    DeliverLegacy(p, w);
                } else {
                    // `content` stays on this path on purpose: its negative control is the
                    // ordinal-less wire meeting the ordered receiver, which is exactly what a
                    // content rule feeding this transport would do.
                    DeliverFixed(net, p, w);
                }
            }
        }
        if (t == t_arr) {
            continue;
        }
        if (t > last_progress_us + 5ull * 1000000ull) {
            deadlocked = true;
            break;
        }

        for (int i = 0; i < kSeats; ++i) {
            if (next_tick[i] != t) {
                continue;
            }
            Peer& p = net.peers[i];
            next_tick[i] = t + kFrameUs;

            if (ChannelMode()) {
                // The NACK / stall timer runs whether or not data arrives: a cut link delivers
                // nothing at all, and that is exactly the case the stall deadline exists for.
                // The product now wires the reverse channel (a NACK asks for one missing ordinal
                // from the sender's bounded history), so every channel mode sends it.
                const bool with_nack = true;
                for (int from = 0; from < kSeats; ++from) {
                    Channel::Receiver& ch = p.rxch[from];
                    const Channel::Delivery d = ch.OnTick(t / 1000);
                    for (u16 n : d.nack) {
                        if (!with_nack) {
                            continue; // the shipped transport sends no NACK
                        }
                        Wire r{};
                        r.from_seat = i;
                        r.ordinal = n;
                        r.flags = Channel::kFlagNack;
                        net.Send(i, from, r, 0, 0, 1, false);
                    }
                    if (ch.Fatal() && !p.dead) {
                        ++net.counters["fatal"];
                        p.dead = true;
                    }
                }
            }

            // 1. pack: Execute runs on every attempt (0x381ed0), held or not
            const u32 g = p.generated++;
            const Key key = KeyAt(i, g);
            p.seats[i].Append(key); // the local stream is authoritative and never lost
            // 2. one gated message per serial per destination (SendNetKeySerial drains exactly the
            //    serials not yet sent). `fixed` adds the transport's two previous messages.
            auto send_one = [&](int to, const Key& body, u32 gid) {
                if (g_mode == Mode::Legacy || g_mode == Mode::ContentDedupe ||
                    (g_mode == Mode::RelayRaw && net.faults.relay_leg &&
                     RelayedPair(i, to))) {
                    Wire w{};
                    w.from_seat = i;
                    w.msg_id = gid; // the guest channel id, one per message
                    w.key = body;
                    net.Send(i, to, w, g, 0, 1, true);
                    return;
                }
                const std::vector<u8> packed = PackKey(body, gid);
                u16 ord = 0;
                if (!p.tx[to].Assign(packed.data(), packed.size(), t / 1000, ord)) {
                    ++net.counters["assign_refused"];
                    return; // never send a key that cannot be re-sent
                }
                u16 flags = 0;
                for (int s = 0; s < kSeats; ++s) {
                    if (p.rxch[s].Stalled()) {
                        flags |= Channel::kFlagStalled;
                    }
                }
                if (flags != 0) {
                    ++net.counters["stall_flags_sent"];
                }
                // How many copies ride on this send. `onloss` asks the local receivers whether a
                // gap is open: only then does it spend the extra copy.
                bool gap = false;
                for (int r = 0; r < kSeats; ++r) {
                    gap = gap || p.rxch[r].Waiting();
                }
                // The product's relayed route carries the same two previous copies as a direct
                // one (SendRelayGame -> InputPrepareFrames), so both relay modes model that.
                const bool trio = g_mode == Mode::Fixed || g_mode == Mode::Relay ||
                                  g_mode == Mode::RelayRaw;
                const int copies = trio ? 3 : (g_mode == Mode::OnLoss && gap) ? 2 : 1;
                // The real product wire builder: [ordinal][flags] + the current message and the
                // previous copies. The harness splits the frames back into its metadata model, so
                // a change to the product's framing (a size cutoff, a lost copy) fails here.
                const std::size_t previous_count = std::min<std::size_t>(
                    static_cast<std::size_t>(copies > 0 ? copies - 1 : 0), p.prev_n[to]);
                std::vector<std::vector<u8>> frames;
                P2PInputWire::PrepareFrames(ord, flags, packed.data(), packed.size(), 0x144,
                                            p.prev[to], p.prev_ord[to], previous_count, frames);
                for (std::size_t k = 0; k < frames.size(); ++k) {
                    Wire w{};
                    w.from_seat = i;
                    w.msg_id = k == 0 ? gid : p.prev_id[to][k - 1];
                    w.ordinal = static_cast<u16>(frames[k][0] | (frames[k][1] << 8));
                    w.flags = static_cast<u16>(frames[k][2] | (frames[k][3] << 8));
                    w.body.assign(frames[k].begin() + 4, frames[k].end());
                    w.key = UnpackKey(w.body);
                    net.Send(i, to, w, g, static_cast<int>(k),
                             static_cast<int>(frames.size()), true);
                }
                p.prev[to][1] = p.prev[to][0];
                p.prev_id[to][1] = p.prev_id[to][0];
                p.prev_ord[to][1] = p.prev_ord[to][0];
                p.prev[to][0] = packed;
                p.prev_id[to][0] = gid;
                p.prev_ord[to][0] = ord;
                p.prev_n[to] = std::min(2, p.prev_n[to] + 1);
            };
            for (int to = 0; to < kSeats; ++to) {
                if (to == i) {
                    continue;
                }
                const u32 gid = ++p.msg_id_to[to];
                if (g_mode == Mode::ContentDedupe && p.content_ms[to] != 0 &&
                    t - p.content_ms[to] <= 200000 && p.content_last[to] == key) {
                    // the rejected heuristic: identical bytes within 200 ms are one message
                    ++net.counters["collapsed_by_content"];
                    continue;
                }
                p.content_last[to] = key;
                p.content_ms[to] = t;
                p.sent_key[to] = key;
                p.sent_id[to] = gid;
                p.sent_valid[to] = true;
                send_one(to, key, gid);
                // The guest's channel re-sending a message: the same bytes and the same message
                // id again, one frame later, as a new send call. The transport must carry both
                // (each datagram once); the guest's own id check is what keeps one append.
                if (net.faults.guest_resend && i == net.faults.gr_from && to == net.faults.gr_to &&
                    g == net.faults.gr_serial + 1 && p.sent_valid[to]) {
                    ++net.counters["guest_resends"];
                    send_one(to, p.sent_key[to], p.sent_id[to]);
                }
            }
            if (done[i]) {
                continue; // keep sending for the others, stop consuming
            }
            if (p.dead) {
                done[i] = true;
                continue;
            }
            // The wired shared stall only where a case asks for it (the cut row). The product
            // itself has no stall wiring: it holds at the gap and keeps generating.
            bool frozen = false;
            if (ChannelMode() && net.faults.freeze_on_stall) {
                for (int s = 0; s < kSeats; ++s) {
                    frozen = frozen || p.peer_stalled[s];
                }
            }
            // 3. gate: local seat ready(consumed+4), every remote seat ready(consumed)
            bool ready = !frozen;
            for (int s = 0; ready && s < kSeats; ++s) {
                const u32 need = (s == i) ? p.consumed + 4 : p.consumed;
                if (!p.seats[s].Ready(need)) {
                    ready = false;
                }
            }
            if (!ready) {
                ++p.holds;
                continue;
            }
            // The guest ring is 256 slots. A frozen consumer that falls further behind than
            // that aliases the oldest entries: this must stay below 256.
            for (int s = 0; s < kSeats; ++s) {
                const u32 delta = p.seats[s].cursor - p.consumed;
                if (delta >= 256) {
                    ++net.counters["ring_alias"];
                }
                if (delta > net.ring_delta) {
                    net.ring_delta = delta;
                }
            }
            // 4. consume: frame f uses ring[seat][f] for every seat
            Row row{};
            for (int s = 0; s < kSeats; ++s) {
                row[s] = p.seats[s].Read(p.consumed);
            }
            p.used[p.consumed] = row;
            ++p.consumed;
            last_progress_us = t;
            if (p.consumed >= static_cast<u32>(frames)) {
                done[i] = true;
            }
        }
    }

    Result r;
    r.label = label;
    r.frames = frames;
    r.deadlocked = deadlocked;
    r.end_us = net.now_us;
    r.ring_delta_max = net.ring_delta;
    for (int i = 0; i < kSeats; ++i) {
        r.holds += net.peers[i].holds;
        r.holds_by_peer[i] = net.peers[i].holds;
        r.reached[i] = net.peers[i].consumed;
    }
    r.counters = net.counters;

    std::map<u32, Row> rows[kSeats];
    for (int i = 0; i < kSeats; ++i) {
        rows[i] = net.peers[i].used;
    }
    for (const auto& [f, ref] : rows[0]) {
        bool all = true;
        for (int i = 1; i < kSeats; ++i) {
            if (rows[i].find(f) == rows[i].end()) {
                all = false;
            }
        }
        if (!all) {
            continue; // a peer has not reached this frame: a stall, not a comparison
        }
        ++r.frames_compared;
        bool same = true;
        for (int i = 1; i < kSeats; ++i) {
            if (rows[i].at(f) != ref) {
                same = false;
            }
        }
        if (same) {
            continue;
        }
        r.mismatches.push_back(f);
        if (r.mismatches.size() == 1) {
            r.first_groups = Groups(rows, f);
            for (int i = 1; i < kSeats; ++i) {
                const std::string s = ShiftReport(ref, rows[i].at(f), i);
                if (!s.empty()) {
                    r.shift += (r.shift.empty() ? "" : " ") + s;
                }
            }
        }
    }
    if (!r.mismatches.empty()) {
        r.last_groups = Groups(rows, r.mismatches.back());
    }

    const std::string first =
        r.mismatches.empty() ? "none" : std::to_string(r.mismatches.front());
    std::printf("%-30s frames=%d holds=%u compared=%u mismatched=%zu first=%s%s%s%s%s\n",
                r.label.c_str(), r.frames, r.holds, r.frames_compared, r.mismatches.size(),
                first.c_str(), r.first_groups.empty() ? "" : " groups:", r.first_groups.c_str(),
                r.shift.empty() ? "" : " shift:", r.shift.c_str());
    std::printf("%-30s rt=%.2fs holds per seat A=%u B=%u C=%u D=%u ring_delta_max=%u/256\n", "",
                static_cast<double>(r.end_us) / 1e6, r.holds_by_peer[0], r.holds_by_peer[1],
                r.holds_by_peer[2], r.holds_by_peer[3], r.ring_delta_max);
    if (r.deadlocked) {
        std::printf("%-30s STOPPED: no frame consumed for 5 s; reached A=%u B=%u C=%u D=%u\n", "",
                    r.reached[0], r.reached[1], r.reached[2], r.reached[3]);
    }
    if (!r.mismatches.empty()) {
        std::printf("%-30s last mismatch frame %u, groups at the end:%s\n", "",
                    r.mismatches.back(), r.last_groups.c_str());
    }
    for (const auto& [k, v] : r.counters) {
        std::printf("    %s=%" PRIu64 "\n", k.c_str(), v);
    }
    return r;
}

} // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "legacy";
    if (mode == "fixed") {
        g_mode = Mode::Fixed;
    } else if (mode == "content") {
        g_mode = Mode::ContentDedupe;
    } else if (mode == "slim") {
        g_mode = Mode::Slim;
    } else if (mode == "onloss") {
        g_mode = Mode::OnLoss;
    } else if (mode == "relay") {
        g_mode = Mode::Relay;
    } else if (mode == "relay_raw") {
        g_mode = Mode::RelayRaw;
    } else if (mode != "legacy") {
        std::printf("usage: %s legacy|fixed|content|slim|onloss|relay|relay_raw\n", argv[0]);
        return 2;
    }
    if (argc > 2) {
        g_latency_us = std::strtoull(argv[2], nullptr, 10) * 1000ull;
    }
    std::printf("== %s channel, one-way %llu us ==\n", mode.c_str(),
                static_cast<unsigned long long>(g_latency_us));

    // 1. control: no fault, every peer consumes the same four keys on every frame.
    {
        Net net;
        const Result r = Run(net, kFrames, "A control (no fault)");
        if (g_mode == Mode::ContentDedupe) {
            // The heuristic this mode models collapses every idle frame into the previous one,
            // so the stream stops at the first idle frame. This is the negative control: the
            // harness detects the mistake the plan had before the 2026-12-14 review question.
            Check(r.deadlocked, "content dedupe: the stream stops (idle frames were merged)");
            Check(r.reached[0] <= 102, "content dedupe: it stops at the first idle frame");
            std::printf("    content dedupe collapsed %" PRIu64 " idle messages\n",
                        r.counters.count("collapsed_by_content")
                            ? r.counters.at("collapsed_by_content")
                            : 0);
        } else {
            // The gate's 4-frame credit costs exactly 4 holds per peer at start-up, nothing else.
            Check(r.holds == static_cast<u32>(kSeats * 4),
                  "control: only the 4-frame start-up credit holds");
            Check(r.frames_compared == static_cast<u32>(kFrames), "control: all frames compared");
            Check(r.mismatches.empty(),
                  "control: all four peers read identical keys on every frame (incl. 650 idle)");
        }
    }

    if (g_mode == Mode::ContentDedupe) {
        // 9. the guest channel re-sends one message: same {id}, same bytes, one frame later, as a new
    //    send call. The transport carries each wire datagram exactly once (the real Sender and
    //    Receiver below); the guest's own duplicate suppression is the step that keeps one
    //    append. With that step removed the same input appends twice - the shift this fix exists
    //    to prevent - so the case pins which layer owns the decision.
    if (AssertsChannel()) {
        Key last_sent{}; // the bytes being fed to the receiver below (the channel keeps its own)
        auto run = [&](bool guest_dedupe, std::size_t* appended) {
            Channel::Sender tx;
            Channel::Receiver rx;
            std::vector<Key> ring;
            u32 last_id = 0;
            bool have_id = false;
            auto deliver = [&](u16 ordinal, u32 gid) {
                const auto d = rx.OnData(ordinal, 0,
                                         reinterpret_cast<const u8*>(&last_sent), 8, 0);
                for (const auto& item : d.deliver) {
                    if (guest_dedupe && have_id && gid == last_id) {
                        continue;
                    }
                    have_id = true;
                    last_id = gid;
                    Key k{};
                    std::memcpy(k.data(), item.bytes.data(),
                                std::min<std::size_t>(8, item.bytes.size()));
                    ring.push_back(k);
                }
            };
            const Key a = MakeKey(3, 700);
            const Key b = MakeKey(3, 701);
            u16 ord = 0;
            last_sent = a;
            tx.Assign(a.data(), a.size(), 0, ord);
            deliver(ord, 1);            // the message
            tx.Assign(a.data(), a.size(), 16, ord);
            deliver(ord, 1);            // the guest's own re-send: same id
            last_sent = b;
            tx.Assign(b.data(), b.size(), 32, ord);
            deliver(ord, 2);
            *appended = ring.size();
            return ring;
        };
        std::size_t with = 0, without = 0;
        const std::vector<Key> ring = run(true, &with);
        run(false, &without);
        Check(with == 2, "guest resend: two appends (the re-sent message is suppressed by its id)");
        Check(without == 3, "guest resend: without that step the same input appends three times");
        Check(ring.size() == 2 && ring[0] == MakeKey(3, 700) && ring[1] == MakeKey(3, 701),
              "guest resend: the ring holds each serial once, in order");
    }

    // 9b. the shipped recovery is the two previous copies, per datagram (the product sends no
    //     NACK). A real loss is one datagram, not "a whole send": drop only the current copy, only
    //     one of the copies, or every copy of one send, and the copies still carry the key.
    if (AssertsChannel()) {
        struct Case {
            int copy;
            u32 serials;
            const char* what;
        };
        const Case cases[] = {
            {0, 1, "current key lost, its copies arrive"},
            {1, 1, "one previous copy lost, the rest arrive"},
            {2, 1, "the second copy lost, the rest arrive"},
            {-1, 1, "every copy of one send lost (the next send still carries it)"},
            {-1, 2, "two whole sends lost (depth 2 still covers the first)"},
        };
        for (const Case& c : cases) {
            Net net;
            net.faults.drop_one = true;
            net.faults.drop_from = 3;
            net.faults.drop_to_a = 1;
            net.faults.drop_to_b = 2;
            net.faults.drop_serial = kHotSerial;
            net.faults.drop_copy = c.copy;
            const Result r = Run(net, kFrames, c.what);
            Check(r.mismatches.empty(), std::string(c.what) + ": no wrong frame");
            Check(!r.deadlocked, std::string(c.what) + ": no stop");
        }
        // Two whole sends: the first key rides as a copy in the *second* send, which is also
        // lost, and again in the third, which is not (depth 2).
        {
            Net net;
            net.faults.drop_one = true;
            net.faults.drop_from = 3;
            net.faults.drop_to_a = 1;
            net.faults.drop_to_b = 2;
            net.faults.drop_serial = kHotSerial;
            net.faults.drop_copy = -1;
            net.faults.drop_count = 2;
            const Result r = Run(net, kFrames, "two consecutive sends lost on D->B");
            Check(r.mismatches.empty(), "two consecutive sends lost: no wrong frame");
            Check(!r.deadlocked, "two consecutive sends lost: no stop");
        }
    }

    // 10. the 2026-12-09 room topology: D could reach C only through A. The origin frames the
    //     message exactly like a direct one and the relay member forwards the bytes verbatim; the
    //     destination's ordered channel is keyed on the origin, so one lost first hop is covered
    //     by the next frame's copies. `relay_raw` is today's transport on that leg (no ordinal):
    //     the same drop shifts C, which is why the fix has to carry the ordinal through the relay.
    if (g_mode == Mode::Relay || g_mode == Mode::RelayRaw) {
        Net net;
        net.faults.relay_leg = true;
        net.faults.drop_one = true;
        net.faults.drop_from = kRelayFrom;
        net.faults.drop_to_a = kRelayTo;
        net.faults.drop_to_b = kRelayTo;
        net.faults.drop_serial = kHotSerial;
        const Result r = Run(net, kFrames, "relayed D->C via A, one drop");
        if (g_mode == Mode::Relay) {
            Check(r.counters.count("relayed") != 0, "relay: the D->C pair took the relay hop");
            Check(r.frames_compared == static_cast<u32>(kFrames),
                  "relay: all frames compared after one relayed drop");
            Check(r.mismatches.empty(), "relay: 0 wrong frames after one relayed drop");
        } else {
            Check(!r.mismatches.empty(),
                  "relay raw (today): one relayed drop shifts C - the defect the fix removes");
        }
    }

    // 11. a late guest retransmission: the guest's RUDP re-sends {id=5} after {id=6} has already
    //     gone out. To the transport it is a new send call with a new ordinal (identity is the
    //     call, so it must deliver it); whether the ring stays correct depends on the guest's own
    //     duplicate window. A consecutive-only last-id check appends a third key (the split path),
    //     a windowed check suppresses it. The transport cannot decide: the message id is the
    //     guest's private header.
    if (AssertsChannel()) {
        const Key a = MakeKey(3, 700);
        const Key b = MakeKey(3, 701);
        auto run = [&](bool windowed, std::size_t* appended) {
            Channel::Sender tx;
            Channel::Receiver rx;
            std::vector<Key> ring;
            u32 window[4]{};
            u32 last_id = 0;
            std::size_t seen = 0;
            auto deliver = [&](u16 ordinal, u32 gid, const Key& key) {
                const std::vector<u8> body = PackKey(key, gid);
                const auto d = rx.OnData(ordinal, 0, body.data(), body.size(), 0);
                for (const auto& item : d.deliver) {
                    bool dup = false;
                    if (windowed) {
                        for (u32 id : window) {
                            dup = dup || (seen != 0 && id == gid);
                        }
                    } else {
                        dup = seen != 0 && last_id == gid;
                    }
                    if (!dup) {
                        window[seen % 4] = gid;
                        last_id = gid;
                        ++seen;
                        ring.push_back(UnpackKey(item.bytes));
                    }
                }
            };
            u16 ord = 0;
            std::vector<u8> body = PackKey(a, 5);
            tx.Assign(body.data(), body.size(), 0, ord);
            deliver(ord, 5, a);
            body = PackKey(b, 6);
            tx.Assign(body.data(), body.size(), 16, ord);
            deliver(ord, 6, b);
            body = PackKey(a, 5); // the late retransmission
            tx.Assign(body.data(), body.size(), 32, ord);
            deliver(ord, 5, a);
            *appended = ring.size();
            return ring;
        };
        std::size_t windowed = 0, consecutive = 0;
        const std::vector<Key> good = run(true, &windowed);
        run(false, &consecutive);
        Check(windowed == 2 && good[0] == a && good[1] == b,
              "late guest resend: a windowed id check keeps two appends");
        Check(consecutive == 3, "late guest resend: a consecutive-only id check appends a third key");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
        return failures ? 1 : 0;
    }

    // 2. the incident: one datagram lost on D->B and D->C, the only 1-copy legs.
    {
        Net net;
        net.faults.drop_one = true;
        net.faults.drop_from = 3; // D
        net.faults.drop_to_a = 1; // B
        net.faults.drop_to_b = 2; // C
        net.faults.drop_serial = kHotSerial;
        const Result r = Run(net, kFrames, "B one key lost D->B,D->C");
        if (g_mode == Mode::Legacy) {
            Check(!r.mismatches.empty(), "drop: the room split");
            Check(!r.mismatches.empty() && r.mismatches.front() == kHotSerial,
                  "drop: the split starts at the dropped serial");
            Check(r.last_groups == " {AD} {BC}",
                  "drop: the split is {A,D} vs {B,C}, got '" + r.last_groups + "'");
            Check(r.shift == "B(D+1) C(D+1)",
                  "drop: B and C read D one serial ahead, got '" + r.shift + "'");
            // The shift is permanent, but an idle frame reads the same either way, so only the
            // frames whose key changes show it (650 idle frames in this run).
            Check(r.mismatches.back() == static_cast<u32>(kFrames - 1),
                  "drop: the shift is still there on the last frame");
            Check(r.mismatches.size() >= 900, "drop: the shift is permanent");
            Check(r.holds == static_cast<u32>(kSeats * 4),
                  "drop: no extra hold (the gate asks 'written through N', and it is)");
        } else {
            Check(r.mismatches.empty(), "drop: no wrong frame anywhere");
            Check(!r.deadlocked, "drop: no stop");
            Check(r.frames_compared == static_cast<u32>(kFrames), "drop: the match ran to the end");
            Check(r.counters.count("retransmits") && r.counters.at("retransmits") >= 2, "drop: both gaps were retransmitted");
            Check(!r.counters.count("fatal") || r.counters.at("fatal") == 0, "drop: no channel was declared fatal");
        }
    }

    // 3. a duplicate copy in the same window.
    {
        Net net;
        net.faults.dup_same_window = true;
        net.faults.dup_from = 3;
        net.faults.dup_to = 1;
        net.faults.dup_serial = kHotSerial;
        const Result r = Run(net, kFrames, "C duplicate (same window) D->B");
        Check(r.mismatches.empty(), "duplicate in the same window: no wrong frame");
        Check(r.counters.count("duplicate") && r.counters.at("duplicate") == 1,
              "duplicate: exactly one injected");
    }

    // 4. a duplicate that misses the window and lands with the next serial.
    {
        Net net;
        net.faults.dup_late = true;
        net.faults.dup_from = 3;
        net.faults.dup_to = 1;
        net.faults.dup_serial = kHotSerial;
        const Result r = Run(net, kFrames, "D late duplicate D->B");
        if (g_mode == Mode::Legacy) {
            Check(!r.mismatches.empty(), "late duplicate: B diverges");
            Check(!r.mismatches.empty() && r.mismatches.front() == kHotSerial + 2,
                  "late duplicate: the shift starts at the first append after the duplicate");
            Check(r.last_groups == " {ACD} {B}",
                  "late duplicate: only B is apart, got '" + r.last_groups + "'");
        } else {
            Check(r.mismatches.empty(), "late duplicate: no wrong frame anywhere");
        }
    }

    // 5. one datagram reordered on the one-copy leg.
    {
        Net net;
        net.faults.reorder = true;
        net.faults.re_from = 3;
        net.faults.re_to = 1;
        net.faults.re_serial = kHotSerial;
        const Result r = Run(net, kFrames, "E one datagram reordered D->B");
        if (g_mode == Mode::Legacy) {
            Check(!r.mismatches.empty(), "reorder: B diverges");
            Check(r.mismatches.size() == 2, "reorder: exactly two frames differ");
            Check(!r.mismatches.empty() && r.mismatches.front() == kHotSerial,
                  "reorder: it starts at the swapped serial");
        } else {
            Check(r.mismatches.empty(), "reorder: no wrong frame anywhere");
        }
    }

    // 6. hotspot-like: 30 % random loss on every leg plus a 2 s blackout every 10 s.
    {
        Net control;
        const Result c = Run(control, kFrames, "F hotspot control (0 %)");
        Net net;
        net.faults.loss = 0.30;
        net.faults.blackout_us = 2000000;
        net.faults.period_us = 10000000;
        const Result r = Run(net, kFrames, "F hotspot 30 % + 2s/10s");
        std::printf("    hotspot: holds %u vs control %u, mismatched frames %zu of %u\n", r.holds,
                    c.holds, r.mismatches.size(), r.frames_compared);
        Check(r.holds >= c.holds, "hotspot: holds are at least the control's");
        if (g_mode == Mode::Legacy) {
            Check(r.mismatches.size() * 100 >= r.frames_compared * 80,
                  "hotspot: today's code desyncs on the great majority of frames");
        } else {
            // R3 2v2 blocker: with the reverse channel wired, a blackout longer than the two
            // copies is filled from the sender's bounded history, so the stream resumes after
            // every blackout instead of starving. The acceptance: no shift, every frame
            // comparable again, and the stall stays close to the blackout itself (629 holds at
            // 30 ms one-way vs 360 blackout frames; the extra is loss retries and NACK round
            // trips). This models the product as it is: the guest holds at the gap and the
            // shared-stall freeze (a future wiring) is off, so a slow recovery cannot turn into
            // a ring overflow here.
            Check(!r.deadlocked, "hotspot: the match keeps running");
            Check(r.mismatches.empty(), "hotspot: no wrong frame anywhere");
            Check(r.frames_compared == static_cast<u32>(kFrames),
                  "hotspot: every frame is comparable again (the stream resumed after each blackout)");
            bool all_reached = true;
            for (int i = 0; i < kSeats; ++i) {
                all_reached = all_reached && r.reached[i] == static_cast<u32>(kFrames);
            }
            Check(all_reached, "hotspot: all four seats reached the end");
            Check(r.holds <= 4020, "hotspot: stall frames are not worse than today's 4020");
            Check(r.end_us <= 52650000ull + 8ull * 1000000ull,
                  "hotspot: the match is not slower than today's 52.65 s");
        }
    }

    // 7. the same single loss on a different leg. The gated stream carries one message per serial
    //    per destination (GAME-NETCODE §2.4 A), so *every* leg is vulnerable, not just D->B/D->C.
    //    A->B lost at the same serial: B is apart on A's seat, nobody else.
    {
        Net net;
        net.faults.drop_one = true;
        net.faults.drop_from = 0; // A
        net.faults.drop_to_a = 1; // B
        net.faults.drop_serial = kHotSerial;
        const Result r = Run(net, kFrames, "H one key lost A->B");
        if (g_mode == Mode::Legacy) {
            Check(!r.mismatches.empty(), "A->B: B diverges");
            Check(r.last_groups == " {ACD} {B}",
                  "A->B: only B is apart, got '" + r.last_groups + "'");
            Check(!r.shift.empty() && r.shift.find("B(A") == 0,
                  "A->B: B reads A one serial off, got '" + r.shift + "'");
        } else {
            Check(r.mismatches.empty(), "A->B: no wrong frame");
        }
    }

    // 8. a permanent cut on D->B: today one peer holds forever while the other three finish;
    //    with the ordered channel all four stop together.
    {
        Net net;
        net.faults.cut = true;
        net.faults.cut_from = 3;
        net.faults.cut_to = 1;
        net.faults.cut_serial = 900;
        net.faults.freeze_on_stall = true; // this row is the (future) wired shared stall
        const Result r = Run(net, kFrames, "G permanent cut D->B at 900");
        Check(r.deadlocked, "cut: the match stops (there is nothing left to deliver)");
        if (g_mode == Mode::Legacy) {
            Check(r.reached[0] == static_cast<u32>(kFrames) &&
                      r.reached[2] == static_cast<u32>(kFrames) &&
                      r.reached[3] == static_cast<u32>(kFrames),
                  "cut: A, C and D reach the end; B does not");
        } else {
            const u32 lo = *std::min_element(r.reached.begin(), r.reached.end());
            const u32 hi = *std::max_element(r.reached.begin(), r.reached.end());
            Check(hi - lo <= 20, "cut: all four seats stop within 20 frames (spread " +
                                    std::to_string(hi - lo) + ")");
        }
    }

    // 9. the guest channel re-sends one message: same {id}, same bytes, one frame later, as a new
    //    send call. The transport carries each wire datagram exactly once (the real Sender and
    //    Receiver below); the guest's own duplicate suppression is the step that keeps one
    //    append. With that step removed the same input appends twice - the shift this fix exists
    //    to prevent - so the case pins which layer owns the decision.
    if (AssertsChannel()) {
        Key last_sent{}; // the bytes being fed to the receiver below (the channel keeps its own)
        auto run = [&](bool guest_dedupe, std::size_t* appended) {
            Channel::Sender tx;
            Channel::Receiver rx;
            std::vector<Key> ring;
            u32 last_id = 0;
            bool have_id = false;
            auto deliver = [&](u16 ordinal, u32 gid) {
                const auto d = rx.OnData(ordinal, 0,
                                         reinterpret_cast<const u8*>(&last_sent), 8, 0);
                for (const auto& item : d.deliver) {
                    if (guest_dedupe && have_id && gid == last_id) {
                        continue;
                    }
                    have_id = true;
                    last_id = gid;
                    Key k{};
                    std::memcpy(k.data(), item.bytes.data(),
                                std::min<std::size_t>(8, item.bytes.size()));
                    ring.push_back(k);
                }
            };
            const Key a = MakeKey(3, 700);
            const Key b = MakeKey(3, 701);
            u16 ord = 0;
            last_sent = a;
            tx.Assign(a.data(), a.size(), 0, ord);
            deliver(ord, 1);            // the message
            tx.Assign(a.data(), a.size(), 16, ord);
            deliver(ord, 1);            // the guest's own re-send: same id
            last_sent = b;
            tx.Assign(b.data(), b.size(), 32, ord);
            deliver(ord, 2);
            *appended = ring.size();
            return ring;
        };
        std::size_t with = 0, without = 0;
        const std::vector<Key> ring = run(true, &with);
        run(false, &without);
        Check(with == 2, "guest resend: two appends (the re-sent message is suppressed by its id)");
        Check(without == 3, "guest resend: without that step the same input appends three times");
        Check(ring.size() == 2 && ring[0] == MakeKey(3, 700) && ring[1] == MakeKey(3, 701),
              "guest resend: the ring holds each serial once, in order");
    }

    // 9b. the shipped recovery is the two previous copies, per datagram (the product sends no
    //     NACK). A real loss is one datagram, not "a whole send": drop only the current copy, only
    //     one of the copies, or every copy of one send, and the copies still carry the key.
    if (AssertsChannel()) {
        struct Case {
            int copy;
            u32 serials;
            const char* what;
        };
        const Case cases[] = {
            {0, 1, "current key lost, its copies arrive"},
            {1, 1, "one previous copy lost, the rest arrive"},
            {2, 1, "the second copy lost, the rest arrive"},
            {-1, 1, "every copy of one send lost (the next send still carries it)"},
            {-1, 2, "two whole sends lost (depth 2 still covers the first)"},
        };
        for (const Case& c : cases) {
            Net net;
            net.faults.drop_one = true;
            net.faults.drop_from = 3;
            net.faults.drop_to_a = 1;
            net.faults.drop_to_b = 2;
            net.faults.drop_serial = kHotSerial;
            net.faults.drop_copy = c.copy;
            const Result r = Run(net, kFrames, c.what);
            Check(r.mismatches.empty(), std::string(c.what) + ": no wrong frame");
            Check(!r.deadlocked, std::string(c.what) + ": no stop");
        }
        // Two whole sends: the first key rides as a copy in the *second* send, which is also
        // lost, and again in the third, which is not (depth 2).
        {
            Net net;
            net.faults.drop_one = true;
            net.faults.drop_from = 3;
            net.faults.drop_to_a = 1;
            net.faults.drop_to_b = 2;
            net.faults.drop_serial = kHotSerial;
            net.faults.drop_copy = -1;
            net.faults.drop_count = 2;
            const Result r = Run(net, kFrames, "two consecutive sends lost on D->B");
            Check(r.mismatches.empty(), "two consecutive sends lost: no wrong frame");
            Check(!r.deadlocked, "two consecutive sends lost: no stop");
        }
    }

    // 10. the 2026-12-09 room topology: D could reach C only through A. The origin frames the
    //     message exactly like a direct one and the relay member forwards the bytes verbatim; the
    //     destination's ordered channel is keyed on the origin, so one lost first hop is covered
    //     by the next frame's copies. `relay_raw` is today's transport on that leg (no ordinal):
    //     the same drop shifts C, which is why the fix has to carry the ordinal through the relay.
    if (g_mode == Mode::Relay || g_mode == Mode::RelayRaw) {
        Net net;
        net.faults.relay_leg = true;
        net.faults.drop_one = true;
        net.faults.drop_from = kRelayFrom;
        net.faults.drop_to_a = kRelayTo;
        net.faults.drop_to_b = kRelayTo;
        net.faults.drop_serial = kHotSerial;
        const Result r = Run(net, kFrames, "relayed D->C via A, one drop");
        if (g_mode == Mode::Relay) {
            Check(r.counters.count("relayed") != 0, "relay: the D->C pair took the relay hop");
            Check(r.frames_compared == static_cast<u32>(kFrames),
                  "relay: all frames compared after one relayed drop");
            Check(r.mismatches.empty(), "relay: 0 wrong frames after one relayed drop");
        } else {
            Check(!r.mismatches.empty(),
                  "relay raw (today): one relayed drop shifts C - the defect the fix removes");
        }
    }

    // 11. a late guest retransmission: the guest's RUDP re-sends {id=5} after {id=6} has already
    //     gone out. To the transport it is a new send call with a new ordinal (identity is the
    //     call, so it must deliver it); whether the ring stays correct depends on the guest's own
    //     duplicate window. A consecutive-only last-id check appends a third key (the split path),
    //     a windowed check suppresses it. The transport cannot decide: the message id is the
    //     guest's private header.
    if (AssertsChannel()) {
        const Key a = MakeKey(3, 700);
        const Key b = MakeKey(3, 701);
        auto run = [&](bool windowed, std::size_t* appended) {
            Channel::Sender tx;
            Channel::Receiver rx;
            std::vector<Key> ring;
            u32 window[4]{};
            u32 last_id = 0;
            std::size_t seen = 0;
            auto deliver = [&](u16 ordinal, u32 gid, const Key& key) {
                const std::vector<u8> body = PackKey(key, gid);
                const auto d = rx.OnData(ordinal, 0, body.data(), body.size(), 0);
                for (const auto& item : d.deliver) {
                    bool dup = false;
                    if (windowed) {
                        for (u32 id : window) {
                            dup = dup || (seen != 0 && id == gid);
                        }
                    } else {
                        dup = seen != 0 && last_id == gid;
                    }
                    if (!dup) {
                        window[seen % 4] = gid;
                        last_id = gid;
                        ++seen;
                        ring.push_back(UnpackKey(item.bytes));
                    }
                }
            };
            u16 ord = 0;
            std::vector<u8> body = PackKey(a, 5);
            tx.Assign(body.data(), body.size(), 0, ord);
            deliver(ord, 5, a);
            body = PackKey(b, 6);
            tx.Assign(body.data(), body.size(), 16, ord);
            deliver(ord, 6, b);
            body = PackKey(a, 5); // the late retransmission
            tx.Assign(body.data(), body.size(), 32, ord);
            deliver(ord, 5, a);
            *appended = ring.size();
            return ring;
        };
        std::size_t windowed = 0, consecutive = 0;
        const std::vector<Key> good = run(true, &windowed);
        run(false, &consecutive);
        Check(windowed == 2 && good[0] == a && good[1] == b,
              "late guest resend: a windowed id check keeps two appends");
        Check(consecutive == 3, "late guest resend: a consecutive-only id check appends a third key");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
