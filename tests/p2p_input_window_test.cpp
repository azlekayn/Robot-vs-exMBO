// SPDX-License-Identifier: GPL-2.0-or-later
// Per-peer input-stream view for net-diag: the game's redundant-window packet (20 frames of 16 B
// plus a u32 base index at +0x140) is what the tracker is fed. These pin the
// arithmetic that turns received packets into "highest frame seen", "frames never covered" and
// "redundant repeat" — the numbers that answer "did peer X have frame N" during a divergence
// (2026-12-09 2v2: the room split along the relay-rule holders and nothing measured this).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "p2p_input_window.h"

namespace {

using namespace P2PInputWindow;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

// One documented input packet with `base` at +0x140 and a marker in each frame record.
std::vector<std::uint8_t> Packet(std::uint32_t base) {
    std::vector<std::uint8_t> packet(kPacketBytes, 0);
    for (std::size_t f = 0; f < kFrames; ++f) {
        const std::uint32_t word = base + static_cast<std::uint32_t>(f);
        std::memcpy(packet.data() + f * kRecordBytes, &word, sizeof(word));
    }
    std::memcpy(packet.data() + kBaseFrameOffset, &base, sizeof(base));
    return packet;
}

} // namespace

int main() {
    // The layout itself: 20 x 16 B + a u32 index.
    Check(kBaseFrameOffset == 0x140, "base frame index sits at +0x140");
    Check(kPacketBytes == 324, "the input packet is 324 bytes");
    {
        const auto packet = Packet(1000);
        std::uint32_t base = 0;
        Check(ReadBaseFrame(packet.data(), packet.size(), &base) && base == 1000,
              "a documented packet is recognised");
        // A short, long or implausible payload is not guessed at.
        Check(!ReadBaseFrame(packet.data(), kPacketBytes - 1, &base), "a short payload is refused");
        Check(!ReadBaseFrame(packet.data(), kPacketBytes + 64, &base),
              "a much longer payload is refused");
        auto implausible = packet;
        const std::uint32_t huge = kMaxPlausibleFrame + 1;
        std::memcpy(implausible.data() + kBaseFrameOffset, &huge, sizeof(huge));
        Check(!ReadBaseFrame(implausible.data(), implausible.size(), &base),
              "an implausible index is refused");
        Check(!ReadBaseFrame(nullptr, kPacketBytes, &base), "no data, no index");
    }

    // The first window only establishes the high-water mark: nothing before it is a loss.
    {
        Stats stats;
        const auto first = Feed(stats, 500);
        Check(first.advanced && !first.gap && !first.duplicate, "the first window advances");
        Check(stats.highest == 500 + kFrames - 1, "the high-water mark covers the whole window");
        Check(stats.gaps == 0 && stats.frames_missed == 0, "the first window is not a gap");
    }

    // Normal stream: every packet advances by one frame and overlaps the previous 19. That is
    // redundancy, not duplication.
    {
        Stats stats;
        for (std::uint32_t base = 100; base < 160; ++base) {
            Feed(stats, base);
        }
        Check(stats.gaps == 0 && stats.frames_missed == 0, "a continuous stream has no gaps");
        Check(stats.duplicates == 0, "overlapping windows are advances, not duplicates");
        Check(stats.highest == 159 + kFrames - 1, "the highest frame tracks the stream");
        Check(stats.windows == 60, "every advancing window is counted");
    }

    // One lost datagram that a later packet covers anyway: no gap in coverage.
    {
        Stats stats;
        Feed(stats, 100);
        Feed(stats, 102); // 101 lost
        Check(stats.gaps == 0, "a window the next one still covers is not a gap");
        Check(stats.highest == 102 + kFrames - 1, "the high-water mark still advances");
    }

    // A hole larger than the redundancy window: frames really were missed.
    {
        Stats stats;
        Feed(stats, 100);            // covers 100..119
        const auto note = Feed(stats, 150); // 120..149 never arrived
        Check(note.gap, "a hole beyond the window is a gap");
        Check(stats.gaps == 1, "one gap event");
        Check(stats.frames_missed == 30, "every uncovered frame is counted");
        Check(stats.highest == 169, "the stream resumes at the new window");
    }

    // A stale/repeated window (a duplicated datagram, or a peer that fell back) is redundancy.
    {
        Stats stats;
        Feed(stats, 200);
        Feed(stats, 201);
        const auto again = Feed(stats, 200);
        Check(again.duplicate && !again.gap, "a fully covered window is a duplicate");
        Check(stats.duplicates == 1 && stats.gaps == 0, "duplicates are counted separately");
        Check(stats.highest == 220, "a duplicate does not move the high-water mark");
    }

    // A window that starts inside what we have but extends past it advances without a gap.
    {
        Stats stats;
        Feed(stats, 300); // 300..319
        const auto note = Feed(stats, 315); // 315..334
        Check(note.advanced && !note.gap && !note.duplicate, "a partially new window advances");
        Check(stats.highest == 334, "the high-water mark extends");
    }

    // A 20-frame redundancy window makes a short burst of losses invisible; only a hole wider
    // than the window becomes a measured gap. This is the arithmetic the divergence report
    // relies on: "two packets missing" is not evidence, "20 frames never covered" is.
    {
        Stats stats;
        for (std::uint32_t base = 1; base <= 10; ++base) {
            Feed(stats, base); // covers 1..29
        }
        const auto short_burst = Feed(stats, 13); // 11 and 12 still inside the window
        Check(!short_burst.gap && stats.frames_missed == 0,
              "a two-packet loss inside the redundancy window is not a gap");
        const auto after_hole = Feed(stats, 50); // 33..49 never arrived (13's window ended at 32)
        Check(after_hole.gap && stats.frames_missed == 17,
              "a hole wider than the redundancy window becomes a measured gap");
    }

    if (failures == 0) {
        std::printf("p2p input window: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
