// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Ordered, exactly-once delivery for the game's input plane.
//
// The game sends one 8-byte key per produced serial and **no serial number**. Its receiver
// appends each key at its own arrival cursor and the sim reads ring[seat][consumed], so a lost
// datagram removes one append and every later read is shifted; a duplicate or a reorder adds or
// swaps one. There is no gap test, no order test and no timeout in that path, so the shift is
// silent and permanent (see .agent-work/split2v2/ROOT-CAUSE.md and the host harness that
// reproduces it).
//
// This channel puts a 16-bit ordinal and a flags word in front of the game's message, on the
// emulator-to-emulator wire only (the guest never sees them). It delivers each ordinal exactly
// once and in order, asks for retransmission of a gap, and reports a stall instead of guessing.
//
// The classes are header-only and dependency-free so the state machine can be tested without
// starting the emulator, the same shape as p2p_queue.h and p2p_relay_core.h.
//
// Rules, and the defect each one closes:
//   * exactly once - an ordinal below `expected` is dropped, however late it arrives.
//   * in order     - an ordinal above `expected` is buffered, never delivered early, so the
//                    guest's cursor always advances by one per delivered key.
//   * no silent loss - a gap is NACKed on a timer; the sender retransmits from a bounded
//                    history. A full window or a history miss is a *hard error*, reported, never
//                    a silent drop.
//   * bounded      - the reorder buffer is bounded by count and bytes; the history is bounded by
//                    count. A peer can stall this channel, it cannot grow it without limit.
//   * shared stall - a receiver that cannot advance sets kFlagStalled on its own datagrams; every
//                    peer that sees it stops delivering game input, so the four seats stop on
//                    the same frame instead of one falling behind and the room splitting.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <utility>
#include <vector>

namespace Libraries::Net::P2PInputChannel {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// Flags word in the 8-byte prefix (behind [u16 src_vport][u16 dst_vport]).
inline constexpr u16 kFlagNack = 0x0001;    // this datagram is a retransmit request
inline constexpr u16 kFlagStalled = 0x0002; // the sender cannot advance its input stream
inline constexpr u16 kFlagUnordered = 0x0004; // delivered as-is: the payload has its own ordering
inline constexpr u16 kFlagKnownMask = kFlagNack | kFlagStalled | kFlagUnordered;

// Ordinal ordering over u16 with wraparound: a is after b when the unsigned difference is in
// the lower half of the range.
inline bool OrdAfter(u16 a, u16 b) {
    return static_cast<u16>(a - b) < 0x8000 && a != b;
}
inline bool OrdBefore(u16 a, u16 b) {
    return OrdAfter(b, a);
}

struct Config {
    // Reorder buffer: count and bytes. 1024 entries is ~17 s at 60 Hz, comfortably longer than
    // the stall deadline below, so a peer that is recovering never overflows it.
    std::size_t window = 1024;
    std::size_t window_bytes = 1u * 1024u * 1024u;
    // Retransmit history on the sender, in datagrams. 1024 is ~17 s at 60 Hz.
    std::size_t keep = 1024;
    // A gap older than this marks the receiver stalled (the peers freeze with it).
    u32 stall_ms = 250;
    // A stall older than this is fatal for the channel: the transport reports it and the
    // session ends, together, instead of one seat running ahead forever. It must stay below the
    // guest's ring depth (256 frames = 4.3 s): a frozen consumer may not fall further behind
    // than the ring can hold, or the guest's own wraparound aliases the oldest slots.
    u32 fatal_ms = 3000;
    // How often a missing ordinal is requested again, and how many per request. A blackout
    // leaves a contiguous gap; asking one ordinal per round trip would take ~20 ms per lost
    // frame, i.e. four seconds for a two-second blackout, which is longer than the guest's ring
    // can hold. A batch recovers a blackout in a few rounds.
    u32 nack_retry_ms = 10;
    u16 nack_batch = 8;
    // How long a sent datagram stays retransmittable without any acknowledgement. Older than
    // this the channel is already fatal (fatal_ms), so the history is bounded by both count and
    // age and no ack field has to travel on the wire.
    u32 history_ms = 10000;
};

struct ChannelStats {
    u64 delivered{};
    u64 duplicates{};
    u64 late_dropped{};
    u64 buffered{};
    u64 window_overflow{};
    u64 history_full{};
    u64 history_miss{};
    u64 nacks_sent{};
    u64 stalls{};
    u64 fatals{};
    u64 admission_refused{}; // a sink refused the whole released batch; nothing was committed
};

// What the transport does with one received datagram.
struct Delivered {
    u16 ordinal{};
    std::vector<u8> bytes;
};

struct Delivery {
    std::vector<Delivered> deliver; // payloads for the guest, in ordinal order, with their ordinal
    std::vector<u16> nack;                // ordinals to request from the sender
    bool stalled = false;                 // this channel cannot advance
    bool fatal = false;                   // it cannot advance and the deadline has passed
    bool duplicate = false;
    bool reordered = false;
    bool overflow = false;                // window full: a hard error, the caller must log
    bool admission_refused = false;       // the sink refused the whole released batch
    int admission_reason = 0;             // P2PInputDelivery::Result when admission_refused
    std::size_t accepted = 0;             // payloads committed by this call
};

// Sender side of one (peer, source vport) channel.
class Sender {
    struct Kept {
        u16 ord{};
        u64 ms{};
        std::vector<u8> bytes;
    };

public:
    explicit Sender(Config cfg = {}) : cfg_(cfg) {}

    u16 NextOrdinal() const {
        return next_;
    }
    // Attach an ordinal to a new datagram and keep a copy for retransmission. Returns false when
    // the history is full: the caller must not send a fresh serial it cannot retransmit. It is
    // not an error while the receiver is stalled, because it must recover the gap first.
    bool Assign(const u8* data, std::size_t len, u64 now_ms, u16& ordinal_out) {
        Expire(now_ms);
        if (kept_.size() >= cfg_.keep) {
            ++stats_.history_full;
            return false;
        }
        const u16 ord = next_++;
        kept_.push_back(Kept{ord, now_ms, std::vector<u8>(data, data + len)});
        ordinal_out = ord;
        return true;
    }
    // Drop copies that are older than history_ms: nobody can still need them without the channel
    // having been declared fatal first.
    void Expire(u64 now_ms) {
        while (!kept_.empty() && now_ms - kept_.front().ms >= cfg_.history_ms) {
            kept_.pop_front();
        }
    }
    // A retransmission request for `ord`: the payload, or false when it is out of the history.
    bool Retransmit(u16 ord, std::vector<u8>& out) const {
        for (const auto& k : kept_) {
            if (k.ord == ord) {
                out = k.bytes;
                return true;
            }
        }
        ++stats_.history_miss;
        return false;
    }
    // The receiver's expected ordinal proves everything older was delivered: drop those copies.
    void Acknowledge(u16 expected) {
        while (!kept_.empty() && OrdBefore(kept_.front().ord, expected)) {
            kept_.pop_front();
        }
    }
    const ChannelStats& Stats() const {
        return stats_;
    }
    std::size_t KeptCount() const {
        return kept_.size();
    }

private:
    Config cfg_{};
    u16 next_{0};
    std::deque<Kept> kept_;
    mutable ChannelStats stats_{};
};

// Receiver side of one (peer, destination vport) channel.
class Receiver {
public:
    explicit Receiver(Config cfg = {}) : cfg_(cfg) {}

    // A fresh match channel starts at ordinal 0 on both ends. Without this the first lost
    // datagram would be invisible (the receiver would take whatever arrives first as the base).
    void Begin(u16 first_expected = 0) {
        started_ = true;
        expected_ = first_expected;
    }
    u16 Expected() const {
        return expected_;
    }
    // Highest ordinal ever accepted (in any order). Together with Stats().delivered it gives the
    // always-on loss estimate: (highest + 1 - delivered) keys have not arrived yet or never will.
    u16 HighestSeen() const {
        return highest_seen_;
    }
    // A gap is open: the next ordinal is missing and the guest cannot advance past it. This is the
    // wait the diagnostics attribute to the seat (counters only; the reason a key is late is never
    // reported, only that this seat's stream is waiting).
    bool Waiting() const {
        return have_gap_;
    }
    bool Stalled() const {
        return stalled_;
    }
    bool Fatal() const {
        return stalled_ && stalled_since_ms_ != 0 && last_ms_ - stalled_since_ms_ >= cfg_.fatal_ms;
    }
    // The peer told us it is stalled: the caller withholds delivery to the guest, so all four
    // seats stop together. The buffer stays bounded by the window while this is set.
    void SetPeerStalled(bool value) {
        peer_stalled_ = value;
    }
    bool PeerStalled() const {
        return peer_stalled_;
    }
    const ChannelStats& Stats() const {
        return stats_;
    }
    std::size_t Pending() const {
        return pending_.size();
    }

    // One received game datagram, no sink: the caller receives the payloads and is responsible
    // for admitting them. Kept for the unit gate and for callers that do not use the ordered
    // plane's transactional path.
    Delivery OnData(u16 ordinal, u16 flags, const u8* data, std::size_t len, u64 now_ms) {
        return Process<true>(ordinal, flags, data, len, now_ms,
                             [](const std::vector<Delivered>& batch, std::size_t& accepted) {
                                 accepted = batch.size();
                                 return 0;
                             });
    }
    // The product path: `admit` must push the accepted prefix before returning 0. Nothing is
    // committed when it returns non-zero or accepts zero; `delivery.deliver` is empty and
    // `delivery.accepted` is the number committed.
    template <typename Admit>
    Delivery OnData(u16 ordinal, u16 flags, const u8* data, std::size_t len, u64 now_ms,
                    Admit&& admit) {
        return Process<false>(ordinal, flags, data, len, now_ms, std::forward<Admit>(admit));
    }

    // The NACK timer. Requests are pipelined: a tick asks for the next batch of *missing*
    // ordinals after the cursor, not the same head again. Repeating the head waits a whole round
    // trip for each batch, so a 2 s blackout (120 frames) took longer than the fatal deadline on a
    // 60 ms link (the harness found exactly that at 30 ms one-way); the cursor lets six 8-frame
    // batches be in flight over one 60 ms round trip, filling the hole in one round trip.
    Delivery OnTick(u64 now_ms) {
        last_ms_ = now_ms;
        Delivery out{};
        if (have_gap_ && now_ms - last_nack_ms_ >= cfg_.nack_retry_ms) {
            last_nack_ms_ = now_ms;
            const u16 head = expected_;
            const u16 last = pending_.empty() ? head : pending_.rbegin()->first;
            u16 cursor = nack_cursor_;
            if (OrdBefore(cursor, head) || OrdAfter(cursor, last)) {
                cursor = head;
            }
            u16 k = cursor;
            do {
                // The head is requested even when it is held in pending_ (a partial commit): a
                // fresh copy is what triggers another admission attempt. Other pending ordinals
                // are already held and are not requested.
                if (k == expected_ || pending_.find(k) == pending_.end()) {
                    out.nack.push_back(k);
                }
                k = (k == last) ? head : static_cast<u16>(k + 1);
            } while (k != cursor && out.nack.size() < cfg_.nack_batch);
            nack_cursor_ = k;
            if (out.nack.empty()) {
                out.nack.push_back(head);
                nack_cursor_ = head;
            }
            stats_.nacks_sent += out.nack.size();
        }
        UpdateStall(now_ms, out);
        return out;
    }

    // Every ordinal below `expected` has been delivered: the sender may drop its copies.
    u16 Ack() const {
        return expected_;
    }

private:
    // The shared state machine for both entry points. `admit` is called once with the whole
    // candidate batch (the arriving head plus every consecutive pending ordinal) and returns 0
    // with `accepted` payloads to commit, or non-zero when nothing may be committed. The prefix is
    // committed in order; a partial accept leaves the rest pending and requests the new head.
    template <bool kReturnPayloads, typename Admit>
    Delivery Process(u16 ordinal, u16 flags, const u8* data, std::size_t len, u64 now_ms,
                     Admit&& admit) {
        last_ms_ = now_ms;
        Delivery out{};
        if (flags & kFlagNack) {
            return out; // a retransmit request, not data
        }
        // The peer's tail flag is what freezes us; it rides on data only.
        if (!have_highest_ || OrdAfter(ordinal, highest_seen_)) {
            highest_seen_ = ordinal;
            have_highest_ = true;
        }
        if (!started_) {
            started_ = true;
            // A channel always starts at ordinal 0: the sender's slot starts there too, so a lost
            // *first* datagram is a gap (covered by the re-sent copies), and a datagram that
            // claims to start far ahead is not trusted. Resyncing to a far-ahead first ordinal let
            // one forged datagram from the room move the cursor and drop the real stream, and a
            // receiver-side key change (relay/direct) could silently skip a key. Both now stop
            // (the fatal deadline ends the match together) instead of shifting or skipping.
            expected_ = 0;
        }
        if (ordinal == expected_) {
            // A partial commit leaves the head in pending_ from the previous attempt. The
            // arriving copy is authoritative for the head; drop the stale copy instead of
            // counting it twice.
            if (auto stale = pending_.find(expected_); stale != pending_.end()) {
                pending_bytes_ -= stale->second.size();
                pending_.erase(stale);
            }
            std::vector<Delivered> batch;
            batch.push_back(Delivered{ordinal, std::vector<u8>(data, data + len)});
            u16 scan = static_cast<u16>(expected_ + 1);
            while (true) {
                auto it = pending_.find(scan);
                if (it == pending_.end()) {
                    break;
                }
                batch.push_back(Delivered{scan, it->second});
                ++scan;
            }
            std::size_t accepted = 0;
            const int reason = admit(batch, accepted);
            if (reason != 0 || accepted == 0) {
                ++stats_.admission_refused;
                out.admission_refused = true;
                out.admission_reason = reason;
                if (!have_gap_) {
                    have_gap_ = true;
                    gap_since_ms_ = now_ms;
                }
                out.nack.push_back(expected_);
                last_nack_ms_ = now_ms;
                ++stats_.nacks_sent;
                last_arrival_ms_ = now_ms;
                UpdateStall(now_ms, out);
                return out;
            }
            if (accepted > batch.size()) {
                accepted = batch.size();
            }
            std::size_t consumed_pending_bytes = 0;
            for (std::size_t i = 1; i < accepted; ++i) {
                consumed_pending_bytes += batch[i].bytes.size();
                pending_.erase(batch[i].ordinal);
            }
            pending_bytes_ -= consumed_pending_bytes;
            expected_ = static_cast<u16>(expected_ + accepted);
            stats_.delivered += accepted;
            out.accepted = accepted;
            last_delivery_ms_ = now_ms;
            // A committed prefix is progress: the seat is not stalled while it advances, even
            // if a later gap keeps `have_gap_` open. The gap timer restarts from this point.
            stalled_ = false;
            stalled_since_ms_ = 0;
            if (have_gap_) {
                gap_since_ms_ = now_ms;
            }
            if (pending_.empty()) {
                have_gap_ = false;
                nack_cursor_ = expected_;
            } else if (accepted < batch.size()) {
                // The rest is held in pending_; a new copy of the head is the retry trigger.
                out.nack.push_back(expected_);
                last_nack_ms_ = now_ms;
                ++stats_.nacks_sent;
            }
            if (kReturnPayloads) {
                out.deliver.reserve(accepted);
                for (std::size_t i = 0; i < accepted; ++i) {
                    out.deliver.push_back(std::move(batch[i]));
                }
            }
        } else if (OrdAfter(ordinal, expected_)) {
            out.reordered = true;
            if (pending_.count(ordinal) != 0) {
                out.duplicate = true;
                ++stats_.duplicates;
                return out;
            }
            if (pending_.size() >= cfg_.window || pending_bytes_ + len > cfg_.window_bytes) {
                out.overflow = true;
                ++stats_.window_overflow;
                ++stats_.stalls;
                stalled_ = true;
                stalled_since_ms_ = now_ms;
                return out;
            }
            pending_.emplace(ordinal, std::vector<u8>(data, data + len));
            pending_bytes_ += len;
            ++stats_.buffered;
            if (!have_gap_) {
                have_gap_ = true;
                gap_since_ms_ = now_ms;
                // Ask at once: the gap is known now, and a retry timer that waits first only
                // lengthens the shift window.
                out.nack.push_back(expected_);
                last_nack_ms_ = now_ms;
                ++stats_.nacks_sent;
            }
        } else {
            out.duplicate = true; // already delivered, however late it is
            ++stats_.late_dropped;
        }
        last_arrival_ms_ = now_ms;
        UpdateStall(now_ms, out);
        return out;
    }
    void UpdateStall(u64 now_ms, Delivery& out) {
        // A stall is "this channel is not making progress", not "a gap exists": under ordinary
        // loss a gap heals in one round trip and must never freeze the room. Two cases make no
        // progress: a gap older than stall_ms, and a channel that has delivered nothing for
        // stall_ms (a cut link looks exactly like that; the guest sees no evidence at all).
        const bool gap_stuck = have_gap_ && now_ms - gap_since_ms_ >= cfg_.stall_ms;
        const bool silent = started_ && last_arrival_ms_ != 0 &&
                            now_ms - last_arrival_ms_ >= cfg_.stall_ms;
        if ((gap_stuck || silent) && !stalled_) {
            stalled_ = true;
            stalled_since_ms_ = now_ms;
            ++stats_.stalls;
        }
        out.stalled = stalled_;
        if (stalled_) {
            out.fatal = now_ms - stalled_since_ms_ >= cfg_.fatal_ms;
            if (out.fatal) {
                ++stats_.fatals;
            }
        }
    }

    Config cfg_{};
    bool started_{false};
    u16 expected_{0};
    bool have_highest_{false};
    u16 highest_seen_{0};
    std::map<u16, std::vector<u8>> pending_;
    std::size_t pending_bytes_{0};
    bool have_gap_{false};
    u64 gap_since_ms_{0};
    u64 last_nack_ms_{0};
    u16 nack_cursor_{0}; // next missing ordinal to request (pipelining, not the head again)
    u64 last_arrival_ms_{0};
    u64 last_delivery_ms_{0};
    u64 last_ms_{0};
    bool stalled_{false};
    u64 stalled_since_ms_{0};
    bool peer_stalled_{false};
    ChannelStats stats_{};
};

// Whether a peer that advertises `peer_compat` may carry game input with this build.
// The bit lives in the shadnet compat field (OI-11 merge plan §3), it is not a wire version.
// Kept in step with compat_gate.h (kInputOrdinal = 1u << 0): one bit, one meaning. This header
// has no dependency on shadnet/, so the value is repeated, not included; the tests cross-check it.
inline constexpr u32 kCompatInputOrdinal = 1u << 0;

inline bool CompatAllowsInputOrdinal(u32 peer_compat) {
    return (peer_compat & kCompatInputOrdinal) != 0;
}

} // namespace Libraries::Net::P2PInputChannel
