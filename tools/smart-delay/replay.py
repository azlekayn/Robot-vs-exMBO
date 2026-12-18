#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Trace-driven evaluation of the connection-aware input delay (src/runtime_smart_delay.c).

The delay is D = generated - consumed, the game's own lookahead. The holds that pay for raises
total final D - initial D (every unit of lookahead is bought with one held frame), and the gate
also holds for a stalled peer, which buys no lookahead, so a controller can only decide *when*
the raises happen. The number a player feels is therefore the number of **hold episodes** (a run
of held frames), and this harness reports episodes (with their length and how many fall after
1/2/5/10/30 s).

The class is computed with the same arithmetic as `P2PConnectionClass::Compute`
(gpu/bbnet/shadps4/core/libraries/network/p2p_connection_class.h), from the trace's own fields:

* RTT samples: the `p2p_peer` rows' `rtt_us` (the matching handshake's measured ping). The
  transport's ring receives one value per handshake, so consecutive equal rows are the same
  sample repeated by the once-per-second diagnostics row, not new samples.
* Loss: the class uses the input channel's (seen, delivered) window, which the net-diag writer
  does not export. `loss_known` is therefore False: no loss margin is claimed.

If the class is invalid (fewer than `min_samples`) its suggested lookahead is the floor 4, and
`auto` stores nothing. That is the honest reading of these traces.

Scheduling model: the trace's D(t) is the delay the link demanded and the gate paid; a class
applied at the first frame can only put the gate ahead of that curve, so the scheduled series is
D'(t) = max(class, D(t)). This is a bound, not a simulation of the ratchet: it assumes the holds
the observed run paid are still demanded. It is the strongest claim these traces support.

Usage:
  python3 tools/smart-delay/replay.py --logs <rc12 test-logs dir> [--out RESULT.md]
"""
import argparse
import json
import sys
from pathlib import Path

# Must match p2p_connection_class.h's Config default and the controller's bounds.
MIN_D, MAX_D = 4, 20
FRAME_US = 16667
OUTAGE_US = 300000
LAN_RTT_US = 2000
LAN_LATE_US = 2000
MARGIN_FRAMES_ON_LOSS = 2
MIN_SAMPLES = 8
MERGE_S = 0.35  # sampled rows; D increases closer than this belong to one episode


def percentile(sorted_values, pct):
    if not sorted_values:
        return 0
    rank = (len(sorted_values) * pct + 99) // 100
    rank = max(1, min(rank, len(sorted_values)))
    return sorted_values[rank - 1]


def connection_class(rtt_samples, frames_expected=0, frames_missed=0, loss_known=False):
    """Port of P2PConnectionClass::Compute. Returns the same fields the transport exports."""
    out = {
        "valid": False,
        "samples": 0,
        "rtt_p50_us": 0,
        "rtt_p95_us": 0,
        "lateness_p95_us": 0,
        "loss_permille_5s": 0,
        "loss_known": False,
        "lan": False,
        "suggested_frames": MIN_D,
    }
    if len(rtt_samples) < MIN_SAMPLES:
        return out
    rtt = sorted(min(int(v), OUTAGE_US) for v in rtt_samples)
    best = rtt[0]
    late = sorted(min(v - best, OUTAGE_US) for v in rtt)
    out["valid"] = True
    out["samples"] = len(rtt)
    out["rtt_p50_us"] = percentile(rtt, 50)
    out["rtt_p95_us"] = percentile(rtt, 95)
    out["lateness_p95_us"] = percentile(late, 95)
    if loss_known and frames_expected:
        lost = min(frames_missed, frames_expected)
        out["loss_permille_5s"] = lost * 1000 // frames_expected
        out["loss_known"] = True
    out["lan"] = (
        out["rtt_p95_us"] <= LAN_RTT_US
        and out["lateness_p95_us"] <= LAN_LATE_US
        and out["loss_permille_5s"] == 0
    )
    need_us = out["rtt_p95_us"] // 2 + out["lateness_p95_us"]
    frames = (need_us + FRAME_US - 1) // FRAME_US
    if out["loss_known"] and out["loss_permille_5s"] != 0:
        frames += MARGIN_FRAMES_ON_LOSS
    frames = max(MIN_D, min(frames, MAX_D))
    out["suggested_frames"] = MIN_D if out["lan"] else frames
    return out


def read_session(path):
    frames, aggs, peers, starts, ends = [], [], [], [], []
    ts = 0
    for line in path.open(encoding="utf-8", errors="replace"):
        try:
            rec = json.loads(line)
        except json.JSONDecodeError:
            continue
        if "ts_ns" in rec:
            ts = rec["ts_ns"]
        elif "dt" in rec:
            ts += rec["dt"]
        else:
            continue
        t = ts / 1e9
        if rec.get("type") == "p2p_peer":
            if rec.get("rtt_us") is not None:
                peers.append((t, rec["rtt_us"]))
            continue
        if rec.get("cat") == "battle" and rec.get("name") == "start":
            starts.append(t)
        if (rec.get("cat") == "battle" and rec.get("name") == "end") or (
            rec.get("cat") == "input" and rec.get("name") == "battle_end"
        ):
            ends.append(t)
        if rec.get("cat") == "input" and rec.get("name") == "frame":
            a = rec["a"]
            if len(a) >= 15:
                frames.append((t, a[2]))  # D
        if rec.get("cat") == "input" and rec.get("name") == "aggregate":
            p = (rec.get("p") or [[]])[0]
            if len(p) >= 20:
                # player, impl, n, d_first, d_avg, d_last, stalls, longest, ..., recv p50/p99/max
                aggs.append((t, p[5], p[6]))
    return frames, aggs, peers, starts, ends


def window(items, starts, ends, battle):
    if not starts:
        return items
    index = len(starts) - 1 if battle == "last" else min(int(battle) - 1, len(starts) - 1)
    start = starts[index]
    stop = next((e for e in sorted(ends) if e > start), None)
    return [x for x in items if x[0] >= start and (stop is None or x[0] <= stop)]


def episodes(series):
    """series of (t, D): a hold episode is a rise of D; merge sampled-row neighbours."""
    out = []
    prev = None
    for t, d in series:
        if prev is not None and d > prev:
            if out and t - out[-1][0] <= MERGE_S:
                out[-1] = (out[-1][0], out[-1][1] + d - prev)
            else:
                out.append((t, d - prev))
        prev = d
    return out


def scheduled(observed, start):
    """D'(t) = max(start, D(t)): the class applied at the first frame, the gate's own curve after."""
    d = max(MIN_D, start)
    out = []
    for t, need in observed:
        d = max(d, need)
        out.append((t, d))
    return out


def samples_from_rows(rows):
    """The transport ring gets one value per handshake; the diag row repeats it once a second.
    Dedupe neighbours so a constant value is one sample, not one hundred."""
    out = []
    prev = None
    for _, v in rows:
        if v != prev:
            out.append(v)
            prev = v
    return out


def evaluate(name, frames, aggs, peers, starts, ends, battle):
    frames = window(frames, starts, ends, battle)
    aggs = window(aggs, starts, ends, battle)
    peers = window(peers, starts, ends, battle)
    observed = [(t, d) for t, d in frames if d >= 0]
    if len(observed) < 60 and aggs:
        observed = [(t, d_last) for t, d_last, _stalls in aggs]
    if not observed:
        return {"bundle": name, "error": "no input rows"}
    t0 = observed[0][0]
    observed = [(t - t0, d) for t, d in observed]
    peers = [(t - t0, v) for t, v in peers]

    cls = connection_class(samples_from_rows(peers))
    # A not-defensible upper bound, kept only to show the arithmetic cannot reach the gate:
    # credit every repeated row as a sample.
    generous = connection_class([v for _, v in peers], 0, 0, False) if len(peers) >= MIN_SAMPLES else None

    start = cls["suggested_frames"]
    sched = scheduled(observed, start)
    series = [(observed[0][0], observed[0][1])] + sched
    obs_eps = episodes(observed)
    sched_eps = episodes(series)

    gen = None
    if generous is not None and generous["suggested_frames"] != start:
        g = scheduled(observed, generous["suggested_frames"])
        gen = {
            "start": generous["suggested_frames"],
            "episodes": episodes([(observed[0][0], observed[0][1])] + g),
            "d_end": g[-1][1],
        }

    return {
        "bundle": name,
        "span_s": observed[-1][0] - observed[0][0],
        "d_first": observed[0][1],
        "d_settled": observed[-1][1],
        "observed_episodes": obs_eps,
        "class": cls,
        "rtt_rows": len(peers),
        "rtt_values": sorted(set(v for _, v in peers)),
        "scheduled": {"start": start, "episodes": sched_eps, "d_end": sched[-1][1]},
        "generous": gen,
    }


def line_episodes(eps):
    return ", ".join(f"{t:.1f}s/{n}f" for t, n in eps) if eps else "none"


def after(eps, seconds):
    return sum(1 for t, _ in eps if t > seconds)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--logs", required=True)
    ap.add_argument("--out")
    args = ap.parse_args(argv)
    logs = Path(args.logs)
    picks = [
        ("lan", logs / "rc12deck-host-101908/net-diag/20261214-150742.jsonl", "1"),
        ("hotspot-host", logs / "rc12deck-host-101908/net-diag/20261214-150742.jsonl", "2"),
        ("hotspot-deck", logs / "rc12deck-deck-101836/net-diag/20261214-151448.jsonl", "last"),
    ]
    results = []
    for name, path, battle in picks:
        if not path.exists():
            results.append({"bundle": name, "error": f"missing {path}"})
            continue
        results.append(evaluate(name, *read_session(path), battle))

    lines = ["# Smart delay — trace evaluation", ""]
    for r in results:
        lines.append(f"## {r['bundle']}")
        if "error" in r:
            lines.append(f"- {r['error']}")
            lines.append("")
            continue
        c = r["class"]
        lines.append(f"- observed: D {r['d_first']} -> {r['d_settled']} over {r['span_s']:.1f} s, "
                     f"episodes {line_episodes(r['observed_episodes'])} "
                     f"(longest {max((n for _, n in r['observed_episodes']), default=0)} frames)")
        if r["rtt_values"]:
            rtt_note = (f"{len(r['rtt_values'])} distinct RTT value(s) "
                        f"({', '.join(str(v) for v in r['rtt_values'][:3])} us)")
        else:
            rtt_note = "no RTT rows in this battle"
        lines.append(
            f"- class from the trace: {rtt_note}, samples {c['samples']}, valid {int(c['valid'])}, "
            f"p95 {c['rtt_p95_us']} us, lateness p95 {c['lateness_p95_us']} us, "
            f"lan {int(c['lan'])}, loss known {int(c['loss_known'])} -> "
            f"suggested {c['suggested_frames']} frames"
        )
        s = r["scheduled"]
        lines.append(f"- scheduled (class at the first frame): D -> {s['d_end']}, episodes "
                     f"{line_episodes(s['episodes'])} "
                     f"(longest {max((n for _, n in s['episodes']), default=0)} frames)")
        for n in (1, 2, 5, 10, 30):
            lines.append(f"- episodes after {n}s: observed={after(r['observed_episodes'], n)} "
                         f"scheduled={after(s['episodes'], n)}")
        if r["generous"]:
            g = r["generous"]
            lines.append(
                f"- for reference only, crediting every repeated row as a sample: start "
                f"{g['start']}, D -> {g['d_end']}, episodes {line_episodes(g['episodes'])}; "
                f"this is not a valid class"
            )
        lines.append("")

    lines.append("## Verdict")
    for r in results:
        if "error" in r:
            continue
        c, s = r["class"], r["scheduled"]
        if not c["valid"]:
            note = (f"class invalid ({c['samples']} sample(s) < {MIN_SAMPLES}); "
                    f"auto stores nothing")
        elif c["suggested_frames"] == MIN_D:
            note = "class is the floor 4; auto stores nothing"
        else:
            note = f"class {c['suggested_frames']} frames"
        lines.append(
            f"- {r['bundle']}: {note}; episodes observed {len(r['observed_episodes'])} -> "
            f"scheduled {len(s['episodes'])}"
        )
    lines.append(
        "- These traces cannot demonstrate the win. The transport class reads the matching "
        "handshake's RTT, and these sessions expose one constant value per session, so the class "
        "is either invalid (< 8 samples) or far below the delay the gate actually paid (D up to "
        "18). With a class at or below the floor nothing is stored. The feature is unproven: the "
        "default stays OFF, and a live hotspot run must show the class beating the gate before it "
        "can be enabled."
    )
    lines.append(
        "- The 2 s blackouts in the hotspot traces stop the input path entirely; no lookahead "
        "covers them. That is transport work, not delay."
    )
    report = "\n".join(lines) + "\n"
    print(report)
    if args.out:
        Path(args.out).write_text(report, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
