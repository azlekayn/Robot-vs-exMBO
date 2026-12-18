// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-peer view of the game's redundant-window input stream, for net-diag.
//
// The battle core's network input packet is 20 frames of 16 B followed by a u32 base frame index
// at +0x140 (read at the core's receive path: `mov 0x140(%rdi),%eax` then the 16-byte record
// indexed by frame), and the core copies whichever of those frames it does not have yet.
// Because every packet repeats the previous 20 frames, a single lost datagram is normally
// harmless — but a *gap* in the coverage of the
// stream is exactly the evidence that one was lost and not covered by a later packet, and a
// *repeated* window is normal redundancy rather than loss. The 2026-12-09 divergence split the
// room along the clients that held an outbound relay rule, and no log could say whether a peer
// ever missed a frame; this tracker answers that from the packets themselves.
//
// Kept header-only and clock-free so the arithmetic is unit-tested without sockets.
#pragma once

#include <cstddef>
#include <cstdint>

namespace P2PInputWindow {

constexpr std::size_t kFrames = 20;                     // frames per redundant window
constexpr std::size_t kRecordBytes = 16;                // 4 x u32, one per local player slot
constexpr std::size_t kBaseFrameOffset = kFrames * kRecordBytes; // 0x140
constexpr std::size_t kPacketBytes = kBaseFrameOffset + sizeof(std::uint32_t);
// A base index is a battle frame counter: 10 minutes at 60 Hz is 36 000. Allow a generous cap so
// a uint32 that happens to sit at the offset in some other channel is not mistaken for one.
constexpr std::uint32_t kMaxPlausibleFrame = 1u << 24;

// True when `size`/`data` look like the documented input packet. A payload longer than the packet
// is accepted only for a small trailer (a game that appends a sequence word); anything else is
// reported as "not input-shaped" so the next session shows what the real shape is.
constexpr bool ReadBaseFrame(const std::uint8_t* data, std::size_t size, std::uint32_t* base) {
    if (data == nullptr || base == nullptr || size < kPacketBytes || size > kPacketBytes + 16) {
        return false;
    }
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < sizeof(value); ++i) {
        value |= static_cast<std::uint32_t>(data[kBaseFrameOffset + i]) << (8 * i);
    }
    if (value >= kMaxPlausibleFrame) {
        return false;
    }
    *base = value;
    return true;
}

struct Stats {
    std::uint64_t packets = 0;    // input-shaped packets seen from this peer
    std::uint64_t windows = 0;    // windows that advanced the stream
    std::uint64_t duplicates = 0; // windows fully covered by what we already had (normal)
    std::uint64_t gaps = 0;       // events where the stream jumped
    std::uint64_t frames_missed = 0; // frames never covered by any received window
    std::uint32_t highest = 0;    // highest frame index received (base + kFrames - 1)
};

struct Note {
    bool advanced = false;  // this window covered frames we did not have
    bool duplicate = false; // this window was entirely inside what we already had
    bool gap = false;       // frames between the old high-water mark and this window were missed
};

// Feed one received window. The first window only establishes the high-water mark: whatever the
// peer sent before we joined is not a loss. A window that starts beyond the high-water mark + 1
// leaves a hole, which is counted as frames_missed; a window that ends at or below the
// high-water mark is pure redundancy.
constexpr Note Feed(Stats& stats, std::uint32_t base, std::size_t frames = kFrames) {
    Note note{};
    if (frames == 0) {
        return note;
    }
    const std::uint32_t last = base + static_cast<std::uint32_t>(frames) - 1;
    ++stats.packets;
    if (stats.packets == 1) {
        stats.highest = last;
        ++stats.windows;
        note.advanced = true;
        return note;
    }
    if (base > stats.highest + 1) {
        note.gap = true;
        ++stats.gaps;
        stats.frames_missed += base - (stats.highest + 1);
        stats.highest = last;
        ++stats.windows;
        note.advanced = true;
        return note;
    }
    if (last <= stats.highest) {
        note.duplicate = true;
        ++stats.duplicates;
        return note;
    }
    stats.highest = last;
    ++stats.windows;
    note.advanced = true;
    return note;
}

} // namespace P2PInputWindow
