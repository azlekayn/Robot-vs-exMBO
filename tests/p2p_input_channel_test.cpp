// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the ordered input channel (p2p_input_channel.h): the state machine that the
// transport uses to make the game's serial-less key stream exactly-once and in order, and to
// report a stall instead of shifting silently.
//
// Header-only, no sockets, no threads, no clock: every case below is deterministic.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "p2p_input_channel.h"

namespace {

using namespace Libraries::Net::P2PInputChannel;

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

std::vector<u8> Bytes(u8 seed, std::size_t n = 8) {
    std::vector<u8> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        v[i] = static_cast<u8>(seed + i);
    }
    return v;
}

// The delivered ordinal is encoded in the first two bytes of the payload by Send(), so a test can
// assert the order the guest would see.
std::vector<u8> Payload(u16 ord) {
    return std::vector<u8>{static_cast<u8>(ord), static_cast<u8>(ord >> 8)};
}
u16 PayloadOrd(const std::vector<u8>& p) {
    return static_cast<u16>(p.at(0) | (p.at(1) << 8));
}

} // namespace

int main() {
    // 1. in order: every ordinal delivered once, in order.
    {
        Receiver rx;
        std::vector<u16> got;
        for (u16 i = 0; i < 100; ++i) {
            const auto p = Payload(i);
            const Delivery d = rx.OnData(i, 0, p.data(), p.size(), 0);
            for (const auto& e : d.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        }
        bool ok = got.size() == 100;
        for (u16 i = 0; ok && i < 100; ++i) {
            ok = got[i] == i;
        }
        Check(ok, "in order: 100 ordinals delivered once each, in order");
        Check(rx.Expected() == 100, "in order: expected advances to 100");
    }

    // 2. a duplicate in the same window is dropped (exactly once).
    {
        Receiver rx;
        const auto p = Payload(0);
        Check(rx.OnData(0, 0, p.data(), p.size(), 0).deliver.size() == 1, "duplicate: first delivered");
        const Delivery d = rx.OnData(0, 0, p.data(), p.size(), 0);
        Check(d.deliver.empty() && d.duplicate, "duplicate: second dropped, marked duplicate");
        Check(rx.Expected() == 1, "duplicate: expected does not move");
    }

    // 3. a duplicate that arrives 100 ordinals late is still dropped (today's rule cannot).
    {
        Receiver rx;
        for (u16 i = 0; i < 100; ++i) {
            const auto p = Payload(i);
            rx.OnData(i, 0, p.data(), p.size(), 0);
        }
        const auto old = Payload(50);
        const Delivery d = rx.OnData(50, 0, old.data(), old.size(), 0);
        Check(d.deliver.empty() && d.duplicate, "late duplicate: dropped");
        Check(rx.Expected() == 100, "late duplicate: expected does not move");
    }

    // 4. reorder: 0,2,1,3 is delivered 0,1,2,3 - the guest never sees the swap.
    {
        Receiver rx;
        std::vector<u16> got;
        auto feed = [&](u16 ord) {
            const auto p = Payload(ord);
            const Delivery d = rx.OnData(ord, 0, p.data(), p.size(), 0);
            for (const auto& e : d.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        };
        feed(0);
        feed(2);
        Check(got.size() == 1, "reorder: 2 is buffered, not delivered");
        feed(1);
        Check(got.size() == 3 && got[0] == 0 && got[1] == 1 && got[2] == 2,
              "reorder: 1 releases 2, in order");
        feed(3);
        Check(got.size() == 4 && got[3] == 3, "reorder: then 3");
    }

    // 5. a gap is NACKed on the timer and heals in order when the missing ordinal arrives.
    {
        Receiver rx;
        std::vector<u16> got;
        const auto p0 = Payload(0), p1 = Payload(1), p3 = Payload(3), p2 = Payload(2);
        Delivery last{};
        for (const auto& p : {p0, p1, p3}) {
            const u16 ord = PayloadOrd(p);
            last = rx.OnData(ord, 0, p.data(), p.size(), 0);
            for (const auto& e : last.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        }
        Check(got.size() == 2, "gap: 3 is buffered behind 2");
        Check(last.nack.size() == 1 && last.nack[0] == 2, "gap: the head is NACKed at once");
        Check(rx.OnTick(5).nack.empty(), "gap: no repeat before the retry interval");
        const Delivery retry = rx.OnTick(20);
        Check(retry.nack.size() == 1 && retry.nack[0] == 2, "gap: repeated after the interval");
        {
            const Delivery d = rx.OnData(2, 0, p2.data(), p2.size(), 20);
            for (const auto& e : d.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        }
        Check(got.size() == 4 && got[2] == 2 && got[3] == 3, "gap: heals in order");
        Check(rx.Expected() == 4 && !rx.Stalled(), "gap: expected 4, not stalled");
    }

    // 6. a gap that outlives stall_ms marks the channel stalled, then fatal after fatal_ms.
    {
        Config cfg;
        cfg.stall_ms = 250;
        cfg.fatal_ms = 10000;
        Receiver rx(cfg);
        const auto p0 = Payload(0), p2 = Payload(2);
        rx.OnData(0, 0, p0.data(), p0.size(), 0);
        const Delivery d = rx.OnData(2, 0, p2.data(), p2.size(), 0);
        Check(!d.stalled, "stall: not yet at t=0");
        const Delivery s = rx.OnTick(250);
        Check(s.stalled && !s.fatal, "stall: stalled at stall_ms, not yet fatal");
        const Delivery f = rx.OnTick(10250);
        Check(f.fatal, "stall: fatal at fatal_ms");
    }

    // 6a. a lost FIRST datagram is still a gap: the channel starts at 0, not at whatever
    //     arrives first (the sender's re-sent copy fills it).
    {
        Receiver rx; // no Begin(): the transport creates the channel on the first datagram
        std::vector<u16> got;
        auto feed = [&](u16 ord, u64 ms) {
            const auto p = Payload(ord);
            const Delivery d = rx.OnData(ord, 0, p.data(), p.size(), ms);
            for (const auto& e : d.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        };
        feed(1, 0);
        Check(got.empty(), "first loss: ordinal 1 waits for 0");
        feed(0, 16);
        Check(got.size() == 2 && got[0] == 0 && got[1] == 1,
              "first loss: 0 arriving later releases 0 then 1");
    }
    {
        // A datagram that claims to start far ahead is not trusted (H2): the channel starts at 0,
        // so a far-ahead first ordinal is a gap that only the real stream's copies can fill. The
        // cursor cannot be moved or skipped; the residual is that the forged payload is buffered
        // and delivered at that ordinal (see the injection case below).
        Receiver rx;
        const auto p = Payload(5000);
        const Delivery d = rx.OnData(5000, 0, p.data(), p.size(), 0);
        Check(d.deliver.empty(), "far-ahead first ordinal: not delivered (no forged resync)");
        Check(rx.Expected() == 0, "far-ahead first ordinal: the cursor stays at 0");
    }
    {
        // H2 residual, recorded: a forged future ordinal from inside the room is buffered, not
        // resynced. When the real stream reaches it, the forged payload is delivered at that
        // ordinal and the real one is a duplicate. The cursor cannot be moved or skipped, but the
        // forged key is injected - the accepted endpoint-spoofing residual (no end-to-end MAC).
        Receiver rx;
        const auto forged = Bytes(0xEE, 8);
        const Delivery f = rx.OnData(1, 0, forged.data(), forged.size(), 0);
        Check(f.deliver.empty(), "H2 injection: the forged future ordinal waits");
        const auto zero = Payload(0);
        const Delivery z = rx.OnData(0, 0, zero.data(), zero.size(), 16);
        Check(z.deliver.size() == 2, "H2 injection: real 0 releases 0 and the buffered 1");
        Check(!z.deliver.empty() && PayloadOrd(z.deliver[0].bytes) == 0,
              "H2 injection: ordinal 0 is the real payload");
        Check(z.deliver.size() == 2 && z.deliver[1].bytes == forged,
              "H2 residual recorded: the forged payload is delivered at ordinal 1");
        const auto real1 = Payload(1);
        const Delivery r = rx.OnData(1, 0, real1.data(), real1.size(), 32);
        Check(r.duplicate && r.deliver.empty(),
              "H2 residual: the real ordinal 1 is dropped as a duplicate");
    }

    // 6b. identity is the send call, not the bytes: two messages with identical payloads (idle,
    //     held button) get two ordinals, and both are delivered.
    {
        Sender tx;
        u16 o1 = 0, o2 = 0;
        const auto idle = Payload(0); // the same 8-byte key twice, as an idle frame does
        Check(tx.Assign(idle.data(), idle.size(), 0, o1), "identity: first idle message");
        Check(tx.Assign(idle.data(), idle.size(), 16, o2), "identity: second idle message");
        Check(o2 == static_cast<u16>(o1 + 1), "identity: identical bytes are still a new message");

        Receiver rx;
        std::vector<u16> got;
        for (u16 o : {o1, o2}) {
            const Delivery d = rx.OnData(o, 0, idle.data(), idle.size(), 0);
            got.insert(got.end(), d.deliver.size(), o);
        }
        Check(got.size() == 2, "identity: both idle frames are delivered (no collapse)");
    }

    // 7. a full window is a hard error, not a silent drop.
    {
        Config cfg;
        cfg.window = 4;
        Receiver rx(cfg);
        const auto p0 = Payload(0);
        rx.OnData(0, 0, p0.data(), p0.size(), 0);
        bool saw_overflow = false;
        for (u16 i = 2; i < 10; ++i) {
            const auto p = Payload(i);
            const Delivery d = rx.OnData(i, 0, p.data(), p.size(), 0);
            if (d.overflow) {
                saw_overflow = true;
            }
        }
        Check(saw_overflow, "window: overflow reported");
        Check(rx.Stalled(), "window: the channel stalls rather than growing");
        Check(rx.Stats().window_overflow >= 1, "window: counted");
    }

    // 8. a byte-bounded window behaves the same.
    {
        Config cfg;
        cfg.window = 1024;
        cfg.window_bytes = 32;
        Receiver rx(cfg);
        const auto p0 = Payload(0);
        rx.OnData(0, 0, p0.data(), p0.size(), 0);
        bool saw_overflow = false;
        for (u16 i = 2; i < 40; ++i) {
            const auto p = Bytes(static_cast<u8>(i), 16);
            if (rx.OnData(i, 0, p.data(), p.size(), 0).overflow) {
                saw_overflow = true;
            }
        }
        Check(saw_overflow, "window bytes: overflow reported");
    }

    // 9. the ordinal wraps at 0xFFFF without a false gap.
    {
        Receiver rx;
        std::vector<u16> got;
        const u16 base = 0xFFFE;
        rx.Begin(base); // a stream already running: the cursor is where it left off
        for (u16 i = 0; i < 5; ++i) {
            const u16 ord = static_cast<u16>(base + i);
            const auto p = Payload(ord);
            const Delivery d = rx.OnData(ord, 0, p.data(), p.size(), 0);
            for (const auto& e : d.deliver) {
                got.push_back(PayloadOrd(e.bytes));
            }
        }
        Check(got.size() == 5, "wrap: all five delivered across the wrap");
        Check(got[2] == 0x0000 && got[3] == 0x0001, "wrap: 0x0000 follows 0xFFFF");
    }

    // 10. sender history: bounded, retransmittable, and acknowledged in order.
    {
        Config cfg;
        cfg.keep = 4;
        Sender tx(cfg);
        u16 ord = 0;
        for (int i = 0; i < 4; ++i) {
            const auto p = Payload(static_cast<u16>(i));
            Check(tx.Assign(p.data(), p.size(), 0, ord), "history: assign within keep");
        }
        bool full = false;
        {
            const auto p = Payload(99);
            full = !tx.Assign(p.data(), p.size(), 0, ord);
        }
        Check(full, "history: full is refused, not silently evicted");
        Check(tx.Stats().history_full == 1, "history: counted as full");
        std::vector<u8> out;
        Check(tx.Retransmit(1, out) && PayloadOrd(out) == 1, "history: retransmit 1");
        tx.Acknowledge(3);
        Check(!tx.Retransmit(1, out), "history: acknowledged entry is gone");
        Check(tx.Retransmit(3, out), "history: the unacknowledged tail stays");
        const auto misses_before = tx.Stats().history_miss;
        Check(!tx.Retransmit(7, out) && tx.Stats().history_miss == misses_before + 1,
              "history: an unknown ordinal is a reported miss");
        // age-based release: a copy older than history_ms cannot still be needed (fatal first)
        {
            Config aging;
            aging.keep = 8;
            aging.history_ms = 100;
            Sender old(aging);
            u16 o = 0;
            const auto p = Payload(0);
            Check(old.Assign(p.data(), p.size(), 0, o), "history age: assign at t=0");
            old.Expire(50);
            std::vector<u8> bytes;
            Check(old.Retransmit(0, bytes), "history age: kept before history_ms");
            old.Expire(100);
            Check(!old.Retransmit(0, bytes), "history age: released at history_ms");
            Check(old.Assign(p.data(), p.size(), 100, o) && o == 1,
                  "history age: a released slot is reusable");
        }
    }

    // 11. the compat predicate: an old build (no bit) may not carry game input.
    {
        Check(!CompatAllowsInputOrdinal(0), "compat: rc12 (0) refused");
        Check(!CompatAllowsInputOrdinal(0x0004), "compat: other bits do not imply the input channel");
        Check(CompatAllowsInputOrdinal(kCompatInputOrdinal), "compat: the bit is accepted");
        Check(CompatAllowsInputOrdinal(0xFFFF), "compat: a future superset is accepted");
    }

    // 12. the peer's stall flag is what freezes the local gate; it is set and cleared from the
    //     wire, not inferred.
    {
        Receiver rx;
        Check(!rx.PeerStalled(), "peer stall: starts clear");
        rx.SetPeerStalled(true);
        Check(rx.PeerStalled(), "peer stall: set from the peer's flag");
        rx.SetPeerStalled(false);
        Check(!rx.PeerStalled(), "peer stall: cleared when the peer resumes");
    }

    // 13. a NACK datagram is not data: it must never advance the stream.
    {
        Receiver rx;
        const auto p = Payload(0);
        const Delivery d = rx.OnData(0, kFlagNack, p.data(), p.size(), 0);
        Check(d.deliver.empty() && !rx.Stalled(), "nack: not delivered as data");
        Check(rx.OnData(0, 0, p.data(), p.size(), 0).deliver.size() == 1,
              "nack: the real 0 is still delivered once");
    }

    // 14. the callback entry point: the committed count is the callback's, not the batch size.
    //     A refusal moves no cursor; a partial accept advances by the prefix and holds the rest.
    {
        Receiver rx;
        const auto p0 = Payload(0);
        const auto p1 = Payload(1);
        auto refuse = [](const std::vector<Delivered>&, std::size_t& accepted) {
            accepted = 0;
            return 1;
        };
        Delivery d = rx.OnData(0, 0, p0.data(), p0.size(), 0, refuse);
        Check(d.admission_refused && d.accepted == 0 && d.deliver.empty(),
              "callback: refusal commits nothing");
        Check(rx.Expected() == 0 && rx.Stats().delivered == 0,
              "callback: refusal leaves the cursor");
        Check(!d.nack.empty() && d.nack.front() == 0, "callback: refusal requests the head");
        Check(rx.Stats().admission_refused == 1, "callback: refusal is counted");

        (void)rx.OnData(1, 0, p1.data(), p1.size(), 1); // buffered, gap on 0
        auto one = [](const std::vector<Delivered>&, std::size_t& accepted) {
            accepted = 1;
            return 0;
        };
        d = rx.OnData(0, 0, p0.data(), p0.size(), 2, one);
        Check(!d.admission_refused && d.accepted == 1, "callback: prefix accepted");
        Check(rx.Expected() == 1 && rx.Pending() == 1,
              "callback: only the prefix is committed");
        Check(!d.nack.empty() && d.nack.front() == 1, "callback: held head requested");
        Check(d.deliver.empty(), "callback: no payload handed over");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
