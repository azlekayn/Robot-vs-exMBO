// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Per-match connection class: the small, read-only summary another subsystem (the smart-delay
// controller) needs to size its lookahead before the first battle frame. It is derived from the
// transport's own RTT samples and input-frame counters; it is counters only (no addresses, ports,
// peer ids or key material) and it never changes transport behaviour.
//
// The class is deliberately conservative: a sample above `outage_us` is an outage, not jitter, so
// it fixes the percentile bound instead of dragging the p95 to the maximum (no lookahead covers a
// hole). The suggested lookahead is advisory; the controller clamps and applies it.
//
// Header-only and clock-free so the arithmetic (p95, lateness, LAN test, frame target) is
// unit-tested without a socket or a battle.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace P2PConnectionClass {

struct Config {
    std::size_t min_samples = 8;   // below this the class is not usable
    std::uint32_t frame_us = 16667; // 60 Hz
    std::uint32_t outage_us = 300000; // 300 ms: an outage, not jitter
    std::uint32_t lan_rtt_us = 2000;
    std::uint32_t lan_lateness_us = 2000;
    std::uint32_t margin_frames_on_loss = 2;
    std::uint32_t min_frames = 4;
    std::uint32_t max_frames = 20;
    std::uint32_t fresh_us = 2000000; // a sample older than this is not evidence about now
};

struct Result {
    bool valid = false;
    std::uint32_t samples = 0;
    std::uint32_t rtt_p50_us = 0;
    std::uint32_t rtt_p95_us = 0;
    std::uint32_t lateness_p95_us = 0; // p95 of (rtt - min rtt), capped at outage_us
    std::uint32_t loss_permille_5s = 0;
    bool loss_known = false;
    bool lan = false;
    std::uint32_t suggested_frames = 4;
};

// Nearest-rank percentile over an already sorted vector; 0 for an empty vector.
inline std::uint32_t Percentile(const std::vector<std::uint32_t>& sorted, unsigned pct) {
    if (sorted.empty()) {
        return 0;
    }
    std::size_t rank = (sorted.size() * pct + 99) / 100; // ceil(n*pct/100)
    if (rank == 0) {
        rank = 1;
    }
    if (rank > sorted.size()) {
        rank = sorted.size();
    }
    return sorted[rank - 1];
}

inline Result Compute(const std::vector<std::uint32_t>& rtt_samples, std::uint64_t frames_expected_5s,
                      std::uint64_t frames_missed_5s, bool loss_known, Config cfg = {}) {
    Result out{};
    if (rtt_samples.size() < cfg.min_samples) {
        return out; // valid == false, suggested_frames == floor
    }
    std::vector<std::uint32_t> rtt;
    rtt.reserve(rtt_samples.size());
    for (std::uint32_t v : rtt_samples) {
        rtt.push_back(std::min(v, cfg.outage_us));
    }
    const std::uint32_t best = *std::min_element(rtt.begin(), rtt.end());
    std::vector<std::uint32_t> late;
    late.reserve(rtt.size());
    for (std::uint32_t v : rtt) {
        late.push_back(std::min<std::uint32_t>(v - best, cfg.outage_us));
    }
    std::sort(rtt.begin(), rtt.end());
    std::sort(late.begin(), late.end());

    out.valid = true;
    out.samples = static_cast<std::uint32_t>(rtt.size());
    out.rtt_p50_us = Percentile(rtt, 50);
    out.rtt_p95_us = Percentile(rtt, 95);
    out.lateness_p95_us = Percentile(late, 95);

    if (loss_known && frames_expected_5s != 0) {
        const std::uint64_t lost = std::min(frames_missed_5s, frames_expected_5s);
        out.loss_permille_5s =
            static_cast<std::uint32_t>(lost * 1000 / frames_expected_5s);
        out.loss_known = true;
    }

    out.lan = out.rtt_p95_us <= cfg.lan_rtt_us && out.lateness_p95_us <= cfg.lan_lateness_us &&
              out.loss_permille_5s == 0;

    // One-way wait is about half the round trip; lateness is recoverable up to the outage bound.
    const std::uint64_t need_us =
        static_cast<std::uint64_t>(out.rtt_p95_us / 2) + out.lateness_p95_us;
    std::uint64_t frames = (need_us + cfg.frame_us - 1) / cfg.frame_us;
    if (out.loss_known && out.loss_permille_5s != 0) {
        frames += cfg.margin_frames_on_loss;
    }
    if (frames < cfg.min_frames) {
        frames = cfg.min_frames;
    }
    if (frames > cfg.max_frames) {
        frames = cfg.max_frames;
    }
    out.suggested_frames = static_cast<std::uint32_t>(frames);
    if (out.lan) {
        out.suggested_frames = cfg.min_frames; // a LAN never moves
    }
    return out;
}

// Why a class is unusable. The runtime reports the name; it never invents a delay.
enum class Reason : std::uint32_t {
    kNone = 0,
    kNoPeers = 1,  // no current room peer at all
    kSamples = 2,  // some current peer has fewer than min_samples fresh samples
    kRelay = 3,    // relayed traffic: the direct RTT does not describe the path
    kStale = 4,    // every peer is known but its newest sample is older than fresh_us
    kAbi = 5,      // caller and module disagree on the struct (size or ABI)
};

struct MultiResult {
    Result result{};              // worst peer; valid only when reason == kNone
    std::uint32_t peers = 0;      // current room peers considered
    std::uint32_t peers_missing = 0; // of those, fewer than min_samples fresh
    std::uint32_t stale_missing = 0; // of the missing, had samples but none fresh
    std::uint32_t max_age_us = 0; // oldest newest-sample across peers
    bool relay_unknown = false;
    Reason reason = Reason::kNone;
};

// Several peers: the wait is set by the slowest leg, so p95/lateness/frames are the max over the
// peers and LAN requires every leg to be LAN. An unreachable or relayed peer is an explicit
// unknown, never silently dropped: a missing peer makes the whole class unusable, because the
// local lookahead would otherwise cover only the peers we happened to measure.
inline MultiResult ComputePeers(const std::vector<std::vector<std::uint32_t>>& per_peer,
                                std::uint64_t frames_expected_5s,
                                std::uint64_t frames_missed_5s, bool loss_known,
                                bool relay_unknown, std::uint32_t max_age_us,
                                std::uint32_t stale_missing = 0, Config cfg = {}) {
    MultiResult out{};
    out.peers = static_cast<std::uint32_t>(per_peer.size());
    out.max_age_us = max_age_us;
    out.relay_unknown = relay_unknown;
    out.stale_missing = stale_missing;
    for (const auto& samples : per_peer) {
        if (samples.size() < cfg.min_samples) {
            ++out.peers_missing;
        }
    }
    if (relay_unknown) {
        out.reason = Reason::kRelay;
        return out;
    }
    if (out.peers == 0) {
        out.reason = Reason::kNoPeers;
        return out;
    }
    if (out.peers_missing != 0) {
        out.reason = out.stale_missing == out.peers_missing ? Reason::kStale : Reason::kSamples;
        return out;
    }
    if (max_age_us > cfg.fresh_us) {
        out.reason = Reason::kStale;
        return out;
    }

    Result worst{};
    worst.valid = true;
    worst.lan = true;
    worst.suggested_frames = cfg.min_frames;
    worst.samples = 0xffffffffu;
    std::uint32_t frames = cfg.min_frames;
    for (const auto& samples : per_peer) {
        const Result r = Compute(samples, frames_expected_5s, frames_missed_5s, loss_known, cfg);
        if (!r.valid) {
            out.reason = Reason::kSamples;
            return out;
        }
        worst.rtt_p50_us = std::max(worst.rtt_p50_us, r.rtt_p50_us);
        worst.rtt_p95_us = std::max(worst.rtt_p95_us, r.rtt_p95_us);
        worst.lateness_p95_us = std::max(worst.lateness_p95_us, r.lateness_p95_us);
        worst.samples = std::min(worst.samples, r.samples);
        worst.lan = worst.lan && r.lan;
        worst.loss_known = r.loss_known;
        worst.loss_permille_5s = r.loss_permille_5s;
        frames = std::max(frames, r.suggested_frames);
    }
    worst.suggested_frames = frames;
    out.result = worst;
    out.reason = Reason::kNone;
    return out;
}

} // namespace P2PConnectionClass
