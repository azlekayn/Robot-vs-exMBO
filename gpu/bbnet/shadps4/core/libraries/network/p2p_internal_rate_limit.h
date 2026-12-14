// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Per-source receive cap for the P2P internal plane (vport 0xFFFF).
//
// The plane is addressed by an unauthenticated UDP sender: before the per-class source rules are
// even reached, a flood can evict legitimate signaling/matching2 control packets from the bounded
// internal queues (review R2 item 1: bounded memory, unbounded starvation). A fixed 1 s window per
// source keeps one sender from consuming the shared queue while leaving the legitimate rates
// untouched (the highest is the matching2 link report at 20/s; STUN/echo are ~1/s).
//
// The budget is keyed by source *address*, not address and port: the sender chooses its source
// port, so a per-port budget could be multiplied by opening more sockets, while a NAT shares one
// public address among its players (a full 2v2 behind one public IP stays far below the cap).
//
// Header-only and dependency-free so the cap, the window reset and the bounded table can be
// tested without a socket. Only the P2P receive thread calls Allow(). The peak counter (F3-C2) is
// the largest per-source count in any 1 s window since the last TakePeak(); it never affects an
// admission decision and is only reported through net-diag.

#include <array>
#include <cstddef>
#include <cstdint>

namespace Libraries::Net {

class P2PInternalSourceRateLimit {
public:
    // Enough for the hosts of a full 2v2 room plus the server; a new source past the cap evicts
    // the oldest window instead of growing memory.
    static constexpr std::size_t kMaxSources = 64;
    // Comfortably above every legitimate internal class (the fastest is the matching2 link
    // report at 20/s per member) even when several players share one public address, and low
    // enough that one sender cannot occupy the plane.
    static constexpr std::uint32_t kPacketsPerSecond = 512;
    static constexpr std::uint64_t kWindowUs = 1'000'000;

    // True when this datagram may enter the internal queue. Counts the drop and returns false
    // once the source has used its window; the caller only ever drops the datagram.
    bool Allow(std::uint32_t addr_nbo, std::uint16_t port_nbo, std::uint64_t now_us) {
        (void)port_nbo;
        const std::uint64_t key = addr_nbo;
        Entry* entry = nullptr;
        Entry* oldest = &entries_[0];
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            Entry& candidate = entries_[i];
            if (candidate.key == key) {
                entry = &candidate;
                break;
            }
            if (candidate.key == 0 || candidate.window_start_us < oldest->window_start_us) {
                oldest = &candidate;
            }
        }
        if (entry == nullptr) {
            entry = oldest;
            entry->key = key;
            entry->window_start_us = now_us;
            entry->count = 0;
            if (tracked_ < kMaxSources) {
                ++tracked_;
            }
        }
        if (now_us < entry->window_start_us || now_us - entry->window_start_us >= kWindowUs) {
            entry->window_start_us = now_us;
            entry->count = 0;
        }
        if (entry->count >= kPacketsPerSecond) {
            ++dropped_;
            return false;
        }
        ++entry->count;
        if (entry->count > peak_) {
            peak_ = entry->count;
        }
        return true;
    }

    // Largest per-source count seen in any window since the previous call (0 = none). Reporting
    // only; the live per-source peak rate used to check the 512/s choice against a real match.
    std::uint32_t TakePeak() {
        const std::uint32_t peak = peak_;
        peak_ = 0;
        return peak;
    }

    std::uint64_t Dropped() const {
        return dropped_;
    }
    std::size_t TrackedSources() const {
        return tracked_;
    }
    void Reset() {
        entries_.fill(Entry{});
        tracked_ = 0;
        dropped_ = 0;
        peak_ = 0;
    }

private:
    struct Entry {
        std::uint64_t key{0};
        std::uint64_t window_start_us{0};
        std::uint32_t count{0};
    };

    std::array<Entry, kMaxSources> entries_{};
    std::size_t tracked_{0};
    std::uint64_t dropped_{0};
    std::uint32_t peak_{0};
};

} // namespace Libraries::Net
