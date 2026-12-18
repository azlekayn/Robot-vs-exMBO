#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Lobby-to-battle window check for the pre-battle RTT probe.

The probe measures the room phase. This script answers the timing question from the recorded
colour-13 sessions: from the moment the room names a peer to the first battle frame, how many
50 ms round trips fit? It does not measure the class (the logs predate the probe and carry only
the handshake's one RTT); it shows whether the window is long enough for repeated genuine samples.

Usage: python3 tools/smart-delay/prebattle_window.py --logs <rc12 test-logs dir> [--out FILE]
"""
import argparse
import json
from pathlib import Path

INTERVAL_S = 0.05

PICKS = [
    ("host-lan", "rc12deck-host-101908/net-diag/20261214-150742.jsonl", 1),
    ("host-hotspot", "rc12deck-host-101908/net-diag/20261214-150742.jsonl", 2),
    ("deck-hotspot", "rc12deck-deck-101836/net-diag/20261214-151448.jsonl", 1),
]

ROOM_MARKERS = {
    ("matching", "room_create"),
    ("matching", "room_join"),
    ("matching", "room_member_join"),
}
ESTABLISHED = ("signaling", "p2p_established")


def sessions(path):
    """Split the log into battle windows by battle/start and battle/end."""
    events = []
    for line in path.open(encoding="utf-8", errors="replace"):
        try:
            rec = json.loads(line)
        except json.JSONDecodeError:
            continue
        if rec.get("type") != "event":
            continue
        events.append((rec.get("ts_ns", 0) / 1e9, rec.get("cat"), rec.get("name")))
    starts = [t for t, c, n in events if (c, n) == ("battle", "start")]
    ends = [t for t, c, n in events if (c, n) in (("battle", "end"), ("input", "battle_end"))]
    out = []
    for i, start in enumerate(starts):
        stop = next((e for e in ends if e > start), float("inf"))
        before = [(t, c, n) for t, c, n in events if t < start]
        out.append((start, stop, before))
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--logs", required=True)
    ap.add_argument("--out")
    args = ap.parse_args(argv)
    logs = Path(args.logs)
    rows = []
    for name, rel, index in PICKS:
        path = logs / rel
        if not path.exists():
            rows.append((name, "missing", 0.0, 0, 0.0, 0))
            continue
        windows = sessions(path)
        if not windows:
            rows.append((name, "no battle", 0.0, 0, 0.0, 0))
            continue
        start, _stop, before = windows[min(index - 1, len(windows) - 1)]
        room = [t for t, c, n in before if (c, n) in ROOM_MARKERS]
        established = [t for t, c, n in before if (c, n) == ESTABLISHED]
        if not room:
            rows.append((name, "none", 0.0, 0, 0.0, 0))
            continue
        room_window = start - room[-1]
        est_window = start - established[-1] if established else 0.0
        rows.append((name, "room/member join", room_window, int(room_window / INTERVAL_S),
                     est_window, int(est_window / INTERVAL_S) if established else 0))
    lines = ["# Pre-battle probe window (recorded sessions)", ""]
    lines.append("| session | room join to battle | 50 ms samples | p2p_established to battle | 50 ms samples |")
    lines.append("|---|---|---|---|---|")
    for name, _marker, room_window, room_samples, est_window, est_samples in rows:
        lines.append(f"| {name} | {room_window:.2f} s | {room_samples} | "
                     f"{est_window:.2f} s | {est_samples} |")
    lines.append("")
    lines.append(
        "The probe needs 8 samples (400 ms) before the first battle frame. This is a timing "
        "feasibility check from the recorded rc12 sessions, not a measurement of the class: the "
        "logs predate the probe and carry only the handshake's single RTT. A live run is the only "
        "evidence for the samples themselves."
    )
    report = "\n".join(lines) + "\n"
    print(report)
    if args.out:
        Path(args.out).write_text(report, encoding="utf-8")
    return 0


if __name__ == "__main__":
    import sys
    sys.exit(main(sys.argv[1:]))
