#!/usr/bin/env python3
"""Summarize a EXMBO_NET_DIAGNOSTICS=1 JSONL session.

Stdlib only. The writer never records payloads, NPIDs, names, raw addresses or room
codes; peers/rooms are salted aliases, so an alias is only comparable inside one file.

Examples:
    tools/net-diag/analyze.py user/net-diag/20261202-013000.jsonl
    tools/net-diag/analyze.py --json user/net-diag/*.jsonl

Sections: session metadata, timeline events, per-peer UDP/RTT/jitter/rate, and the
frame-pacing histogram (a stall is a presented frame over 25 ms by default).
"""

from __future__ import annotations

import argparse
import json
import math
import os
import statistics
import sys
from collections import Counter, defaultdict
from typing import Any, Iterable

STALL_MS_DEFAULT = 25.0
FRAME_EDGES = [4.0, 8.0, 12.0, 16.7, 20.0, 25.0, 33.3, 50.0, 66.7, 100.0]
# A rematch can pause the match-rate peer samples for a few seconds without the writer's 5 s idle
# close firing, which used to merge both battles. A silence longer than this splits them.
BATTLE_GAP_MS_DEFAULT = 3000.0


def _battle_activity(record: dict[str, Any]) -> bool:
    """Whether a record belongs to an open battle (not session/startup chatter)."""
    if record.get("type") in ("p2p_peer", "frame"):
        return True
    return record.get("cat") == "input" and record.get("name") in (
        "frame", "aggregate", "baseline", "battle_end", "stall")


def battle_segments(records: list[dict[str, Any]], t0: int,
                    gap_ms: float = BATTLE_GAP_MS_DEFAULT) -> list[dict[str, Any]]:
    """The separate battles in a session, for the JSON result and the text report.

    The writer emits ``event`` records with ``cat=battle``, ``name=start``/``end``. A start
    while a battle is open (a rematch that never saw an end) closes the previous one at that
    point. A gap longer than ``gap_ms`` between match-rate records is the fallback boundary for a
    rematch the writer merged into one battle; the new battle starts at the record after the
    gap. Records outside any battle (sign-in, menus) are not counted.
    """
    battles: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None
    last_activity: int | None = None
    gap_ns = int(gap_ms * 1_000_000)

    def rel(ts: int | None) -> float | None:
        return None if ts is None else (ts - t0) / 1_000_000.0

    def open_battle(ts: int | None) -> dict[str, Any]:
        return {
            "start_ts": ts,
            "end_ts": None,
            "reason": None,
            "records": 0,
            "peers": set(),
            "p2p_windows": 0,
            "p2p_tx_pkts": 0,
            "p2p_rx_pkts": 0,
            "frame_windows": 0,
            "input_frames": 0,
            "input_samples": 0,
            "stalls": 0,
            "serial_stalls": 0,
        }

    def close(reason: str, ts: int | None) -> None:
        nonlocal current, last_activity
        if current is None:
            return
        end = ts if ts is not None else last_activity
        current["end_ts"] = end
        current["reason"] = reason
        current["peers"] = len(current["peers"])
        current["start_ms"] = rel(current["start_ts"])
        current["end_ms"] = rel(end)
        if current["start_ts"] is not None and end is not None:
            current["duration_ms"] = (end - current["start_ts"]) / 1_000_000.0
        else:
            current["duration_ms"] = None
        current.pop("start_ts", None)
        current.pop("end_ts", None)
        battles.append(current)
        current = None
        last_activity = None

    def count(record: dict[str, Any]) -> None:
        if current is None:
            return
        current["records"] += 1
        kind = record.get("type")
        if kind == "p2p_peer":
            current["p2p_windows"] += 1
            current["peers"].add(str(record.get("peer", "?")))
            current["p2p_tx_pkts"] += int(record.get("tx_pkts") or 0)
            current["p2p_rx_pkts"] += int(record.get("rx_pkts") or 0)
        elif kind == "frame":
            current["frame_windows"] += 1
        elif record.get("cat") == "input":
            name = record.get("name")
            if name == "frame":
                current["input_frames"] += 1
            elif name == "aggregate":
                current["input_samples"] += int(record.get("samples") or 0)
                current["stalls"] += int(record.get("stalls") or 0)
                for player in record.get("players") or []:
                    if isinstance(player, dict):
                        current["serial_stalls"] += int(player.get("serial_stalls") or 0)

    for record in records:
        is_event = record.get("type") == "event" and record.get("cat") == "battle"
        name = record.get("name")
        ts = record.get("ts_ns")
        if ts is not None and not isinstance(ts, int):
            ts = None
        if is_event and name == "start":
            if current is not None:
                close("next_start", ts)
            current = open_battle(ts)
            last_activity = ts
            continue
        if is_event and name == "end":
            close(str(record.get("reason") or "battle_end"), ts)
            continue
        if current is None or not _battle_activity(record) or ts is None:
            continue
        if last_activity is not None and ts - last_activity > gap_ns:
            close("gap", last_activity)
            current = open_battle(ts)
        last_activity = ts
        count(record)
    close("session_end", last_activity)
    return battles



def read_records(path: str) -> tuple[list[dict[str, Any]], int]:
    records: list[dict[str, Any]] = []
    bad = 0
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                bad += 1
                continue
            if isinstance(obj, dict):
                records.append(obj)
            else:
                bad += 1
    return records, bad


def pct(values: Iterable[float], q: float) -> float | None:
    ordered = sorted(values)
    if not ordered:
        return None
    if len(ordered) == 1:
        return ordered[0]
    index = max(0, min(len(ordered) - 1, int(math.ceil(q * len(ordered))) - 1))
    return ordered[index]


def fmt(value: float | int | None, digits: int = 2) -> str:
    if value is None:
        return "n/a"
    if isinstance(value, int):
        return str(value)
    return f"{value:.{digits}f}"


def histogram(values: list[float], edges: list[float]) -> list[tuple[str, int]]:
    bounds = [0.0] + edges + [float("inf")]
    counts = [0] * (len(bounds) - 1)
    for value in values:
        for i in range(len(bounds) - 1):
            if bounds[i] <= value < bounds[i + 1]:
                counts[i] += 1
                break
    rows: list[tuple[str, int]] = []
    for i, count in enumerate(counts):
        if i == 0:
            label = f"< {bounds[1]:g} ms"
        elif i == len(counts) - 1:
            label = f">= {bounds[i]:g} ms"
        else:
            label = f"{bounds[i]:g}..{bounds[i + 1]:g} ms"
        rows.append((label, count))
    return rows


INPUT_FRAME_KEYS = (
    "player", "impl", "d_frames", "tick", "serial_gen", "serial_recv", "serial_con",
    "players", "pad_us", "gen_us", "send_age_us", "recv_age_us", "consume_us",
    "recv_delta", "recv_stall", "slot_mask", "state_hash",
)
INPUT_FRAME_NULLABLE = set(INPUT_FRAME_KEYS) - {"tick"}
INPUT_AGG_PLAYER_KEYS = (
    "player", "impl", "n", "d_min", "d_avg", "d_max", "stalls", "longest_stall",
    "pad_p50", "pad_p99", "pad_max", "gen_p50", "gen_p99", "gen_max",
    "send_p50", "send_p99", "send_max", "recv_p50", "recv_p99", "recv_max",
    "consume_p50", "consume_p99", "consume_max",
    "serial_stalls", "longest_serial_stall",
)
INPUT_AGG_TOP = {"w": "window_ms", "n": "samples", "tg": "triggers", "cp": "captures",
                 "sp": "suppressed", "dt": "detail", "rd": "ring_drops",
                 "cd": "cap_drops", "lt": "late", "db": "d_base"}


def expand_compact_input(records: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Normalise v3 compact input rows to the long-key shape the analyzer already uses.

    v3 frame rows are {"a":[...]} with an optional "dt" relative to the previous frame row;
    aggregate rows use short top-level keys and {"p":[[...]]}. v2 long-key rows are passed
    through unchanged, so old traces keep working.
    """
    out: list[dict[str, Any]] = []
    last_frame_ts: int | None = None
    for record in records:
        if record.get("cat") == "input" and record.get("name") == "frame" and isinstance(
                record.get("a"), list):
            values = record["a"]
            row = dict(record)
            for index, key in enumerate(INPUT_FRAME_KEYS):
                row[key] = values[index] if index < len(values) else -1
            code = values[15] if len(values) > 15 else 0
            row["status"] = "unknown" if code < 0 else ("ok" if code == 0 else "partial")
            if "dt" in record and last_frame_ts is not None:
                row["ts_ns"] = last_frame_ts + int(record["dt"])
            elif isinstance(record.get("ts_ns"), int):
                row["ts_ns"] = record["ts_ns"]
            else:
                row["ts_ns"] = last_frame_ts
            last_frame_ts = row.get("ts_ns")
            for key in INPUT_FRAME_NULLABLE:
                if row.get(key) == -1:
                    row[key] = None
            out.append(row)
        elif (record.get("cat") == "input" and record.get("name") == "aggregate"
              and isinstance(record.get("p"), list) and "players" not in record):
            row = dict(record)
            for short, long in INPUT_AGG_TOP.items():
                if short in record:
                    row[long] = record[short]
            players = []
            for values in record["p"]:
                if not isinstance(values, list):
                    continue
                player = {}
                for index, key in enumerate(INPUT_AGG_PLAYER_KEYS):
                    value = values[index] if index < len(values) else -1
                    if key not in ("player", "impl", "n", "stalls") and value == -1:
                        value = None
                    player[key] = value
                players.append(player)
            row["players"] = players
            out.append(row)
        else:
            out.append(record)
    return out


def analyze(path: str, as_json: bool, print_timeline: bool,
            print_input_timeline: bool = False) -> dict[str, Any]:
    records, bad = read_records(path)
    records = expand_compact_input(records)
    result: dict[str, Any] = {
        "file": path,
        "records": len(records),
        "malformed": bad,
        "session": None,
        "session_end": None,
        "events": {},
        "peers": {},
        "frames": {},
        "input": {},
        "battles": [],
    }
    if not records:
        return result

    session = next((r for r in records if r.get("type") == "session"), None)
    result["session"] = session
    session_end = next((r for r in records if r.get("type") == "session_end"), None)
    result["session_end"] = session_end

    t0 = next((r.get("ts_ns") for r in records if isinstance(r.get("ts_ns"), int)), 0)
    result["battles"] = battle_segments(records, t0)

    def rel_ms(record: dict[str, Any]) -> float | None:
        ts = record.get("ts_ns")
        if not isinstance(ts, int):
            return None
        return (ts - t0) / 1_000_000.0

    # ---- events -------------------------------------------------------------------------
    events: list[dict[str, Any]] = [r for r in records if r.get("type") == "event"]
    counts = Counter((str(r.get("cat", "")), str(r.get("name", ""))) for r in events)
    by_key: dict[str, dict[str, Any]] = {}
    for (cat, name), count in sorted(counts.items()):
        matching = [r for r in events if str(r.get("cat", "")) == cat and str(r.get("name", "")) == name]
        first = rel_ms(matching[0]) if matching else None
        last = rel_ms(matching[-1]) if matching else None
        by_key[f"{cat}/{name}"] = {"count": count, "first_ms": first, "last_ms": last}
    result["events"] = by_key

    # ---- per-peer P2P stats --------------------------------------------------------------
    peers: dict[str, dict[str, Any]] = defaultdict(
        lambda: {
            "windows": 0,
            "window_ms": 0,
            "tx_pkts": 0,
            "tx_bytes": 0,
            "rx_pkts": 0,
            "rx_bytes": 0,
            "gaps": 0,
            "jitter_ms": [],
            "rtt_us": [],
            "first_ms": None,
            "last_ms": None,
        }
    )
    for record in records:
        if record.get("type") != "p2p_peer":
            continue
        peer = str(record.get("peer", "?"))
        entry = peers[peer]
        entry["windows"] += 1
        entry["window_ms"] += int(record.get("window_ms") or 0)
        entry["tx_pkts"] += int(record.get("tx_pkts") or 0)
        entry["tx_bytes"] += int(record.get("tx_bytes") or 0)
        entry["rx_pkts"] += int(record.get("rx_pkts") or 0)
        entry["rx_bytes"] += int(record.get("rx_bytes") or 0)
        entry["gaps"] += int(record.get("gaps") or 0)
        jitter = record.get("jitter_ms")
        if isinstance(jitter, (int, float)):
            entry["jitter_ms"].append(float(jitter))
        rtt = record.get("rtt_us")
        if isinstance(rtt, (int, float)) and rtt >= 0:
            entry["rtt_us"].append(float(rtt))
        when = rel_ms(record)
        if when is not None:
            if entry["first_ms"] is None:
                entry["first_ms"] = when
            entry["last_ms"] = when
    for peer, entry in peers.items():
        seconds = entry["window_ms"] / 1000.0
        result["peers"][peer] = {
            "windows": entry["windows"],
            "tx_pkts": entry["tx_pkts"],
            "tx_bytes": entry["tx_bytes"],
            "rx_pkts": entry["rx_pkts"],
            "rx_bytes": entry["rx_bytes"],
            "tx_pps": entry["tx_pkts"] / seconds if seconds else None,
            "rx_pps": entry["rx_pkts"] / seconds if seconds else None,
            "gaps": entry["gaps"],
            "jitter_ms_avg": statistics.fmean(entry["jitter_ms"]) if entry["jitter_ms"] else None,
            "jitter_ms_p95": pct(entry["jitter_ms"], 0.95),
            "jitter_ms_max": max(entry["jitter_ms"]) if entry["jitter_ms"] else None,
            "rtt_ms_avg": statistics.fmean(entry["rtt_us"]) / 1000.0 if entry["rtt_us"] else None,
            "rtt_ms_min": min(entry["rtt_us"]) / 1000.0 if entry["rtt_us"] else None,
            "rtt_ms_p95": pct(entry["rtt_us"], 0.95) / 1000.0 if entry["rtt_us"] else None,
            "rtt_ms_max": max(entry["rtt_us"]) / 1000.0 if entry["rtt_us"] else None,
            "first_ms": entry["first_ms"],
            "last_ms": entry["last_ms"],
        }

    # ---- frame pacing --------------------------------------------------------------------
    frame_records = [r for r in records if r.get("type") == "frame"]
    samples: list[float] = []
    stalls = 0
    stall_ms = STALL_MS_DEFAULT
    windows = 0
    for record in frame_records:
        windows += 1
        if isinstance(record.get("stall_ms"), (int, float)) and float(record["stall_ms"]) > 0:
            stall_ms = float(record["stall_ms"])
        raw = record.get("samples_ms")
        if isinstance(raw, list) and raw:
            samples.extend(float(v) for v in raw if isinstance(v, (int, float)))
        else:
            count = int(record.get("frames") or 0)
            if count:
                # Aggregated records have no samples; approximate the window by its mean.
                mean = record.get("avg_ms")
                if isinstance(mean, (int, float)):
                    samples.extend([float(mean)] * count)
        stalls += int(record.get("stalls") or 0)

    hist = histogram(samples, FRAME_EDGES)
    result["frames"] = {
        "windows": windows,
        "frames": len(samples),
        "stall_ms": stall_ms,
        "stalls": stalls,
        "stall_fraction": (stalls / len(samples)) if samples else None,
        "min_ms": min(samples) if samples else None,
        "avg_ms": statistics.fmean(samples) if samples else None,
        "max_ms": max(samples) if samples else None,
        "p50_ms": pct(samples, 0.50),
        "p95_ms": pct(samples, 0.95),
        "p99_ms": pct(samples, 0.99),
        "histogram": hist,
        "samples_ms": samples,
    }

    # ---- input timing --------------------------------------------------------------------
    input_frames = [r for r in records if r.get("cat") == "input" and r.get("name") == "frame"]
    aggregates = [r for r in records if r.get("cat") == "input" and r.get("name") == "aggregate"]
    baselines = [r for r in records if r.get("cat") == "input" and r.get("name") == "baseline"]
    ends = [r for r in records if r.get("cat") == "input" and r.get("name") == "battle_end"]
    stalls = [r for r in records if r.get("cat") == "input" and r.get("name") == "stall"]
    input_legs = ("pad_us", "gen_us", "send_age_us", "recv_age_us", "consume_us")
    # D stalls use the writer's settled baseline (the median of the first ~5 s), not a fixed
    # absolute threshold: constant D=4 is normal and must not count as a stall. A new writer
    # publishes that baseline as d_base and the exact per-player count over every frame, so the
    # analyzer reports the writer's count. An older aggregate's stalls field used the old
    # absolute D>2 rule and is not reused; the sampled median supplies a baseline for the
    # detail-frame fallback.
    d_base: int | None = None
    for aggregate in aggregates:
        base = aggregate.get("d_base")
        if isinstance(base, int) and base >= 0:
            d_base = base
    writer_baseline = d_base is not None
    if d_base is None:
        # Old trace without a writer baseline: use the median of the sampled D values as a
        # stand-in for the detail-frame fallback.
        sampled_d = [r.get("d_frames") for r in input_frames
                     if isinstance(r.get("d_frames"), int) and r["d_frames"] >= 0]
        if sampled_d:
            d_base = int(statistics.median(sampled_d))
    per_player: dict[tuple[int, int], dict[str, Any]] = defaultdict(
        lambda: {"n": 0, "d": [], "frame_stalls": 0, "frame_longest": None,
                 "agg_stalls": 0, "agg_longest": None, "has_agg": False,
                 "serial_stalls": 0, "longest_serial_stall": None,
                 **{k: [] for k in input_legs}}
    )
    for record in input_frames:
        player = record.get("player")
        impl = record.get("impl")
        key = (player if isinstance(player, int) else -1,
               impl if isinstance(impl, int) else -1)
        entry = per_player[key]
        entry["n"] += 1
        d = record.get("d_frames")
        if isinstance(d, int) and d >= 0:
            entry["d"].append(d)
            if d_base is not None and d > d_base + 1:
                entry["frame_stalls"] += 1
                if entry["frame_longest"] is None or d > entry["frame_longest"]:
                    entry["frame_longest"] = d
        for leg in input_legs:
            value = record.get(leg)
            if isinstance(value, (int, float)) and value >= 0:
                entry[leg].append(float(value))
    # Consumed-serial repeat counts live in the aggregate, not in the sparse frame rows.
    for aggregate in aggregates:
        for pl in aggregate.get("players", []):
            if not isinstance(pl, dict):
                continue
            key = (pl.get("player") if isinstance(pl.get("player"), int) else -1,
                   pl.get("impl") if isinstance(pl.get("impl"), int) else -1)
            entry = per_player[key]
            # Only a writer that published d_base used the calibrated stall rule. An old
            # aggregate's stalls field is the old absolute D>2 count, so do not reuse it.
            entry["has_agg"] = writer_baseline
            entry["agg_stalls"] += int(pl.get("stalls") or 0)
            longest_stall = pl.get("longest_stall")
            if isinstance(longest_stall, int) and longest_stall >= 0:
                if entry["agg_longest"] is None or longest_stall > entry["agg_longest"]:
                    entry["agg_longest"] = longest_stall
            entry["serial_stalls"] += int(pl.get("serial_stalls") or 0)
            longest = pl.get("longest_serial_stall")
            if isinstance(longest, int) and longest >= 0:
                if entry["longest_serial_stall"] is None or longest > entry["longest_serial_stall"]:
                    entry["longest_serial_stall"] = longest

    def input_stats(entry: dict[str, Any]) -> dict[str, Any]:
        stats: dict[str, Any] = {
            "n": entry["n"],
            "d_min": min(entry["d"]) if entry["d"] else None,
            "d_avg": statistics.fmean(entry["d"]) if entry["d"] else None,
            "d_max": max(entry["d"]) if entry["d"] else None,
            "stalls": entry["agg_stalls"] if entry["has_agg"] else entry["frame_stalls"],
            "longest_stall": entry["agg_longest"] if entry["has_agg"]
            else entry["frame_longest"],
            "serial_stalls": entry["serial_stalls"],
            "longest_serial_stall": entry["longest_serial_stall"],
        }
        for leg in input_legs:
            stem = {"pad_us": "pad", "gen_us": "gen", "send_age_us": "send",
                    "recv_age_us": "recv", "consume_us": "consume"}[leg]
            stats[f"{stem}_p50"] = pct(entry[leg], 0.50)
            stats[f"{stem}_p95"] = pct(entry[leg], 0.95)
            stats[f"{stem}_p99"] = pct(entry[leg], 0.99)
        return stats

    agg_samples = sum(int(a.get("samples") or 0) for a in aggregates)
    result["input"] = {
        "detail_frames": len(input_frames),
        "aggregates": len(aggregates),
        "samples": agg_samples,
        "startup_windows": sum(1 for b in baselines if b.get("startup")),
        "snippets": sum(1 for b in baselines if not b.get("startup")),
        "end_captures": len(ends),
        "end_reasons": dict(Counter(str(e.get("reason")) for e in ends)),
        "stall_captures": len(stalls),
        "stall_reasons": dict(Counter(str(e.get("reason")) for e in stalls)),
        "triggers": sum(int(a.get("triggers") or 0) for a in aggregates),
        "captures": sum(int(a.get("captures") or 0) for a in aggregates),
        "suppressed": sum(int(a.get("suppressed") or 0) for a in aggregates),
        "ring_drops": sum(int(a.get("ring_drops") or 0) for a in aggregates),
        "cap_drops": sum(int(a.get("cap_drops") or 0) for a in aggregates),
        "late": sum(int(a.get("late") or 0) for a in aggregates),
        "players": {f"{player}/{impl}": input_stats(entry)
                    for (player, impl), entry in sorted(per_player.items())},
    }

    if as_json:
        result["frames"].pop("samples_ms", None)
        return result

    # ---- text report ---------------------------------------------------------------------
    print(f"file: {path}")
    print(f"records: {len(records)} (malformed lines: {bad})")
    if session:
        build = session.get("build") or {}
        print(
            "session: "
            f"{session.get('session', '?')} pid={session.get('pid', '?')} "
            f"title={session.get('title', '?')!r} serial={session.get('serial', '?')} "
            f"mode={session.get('mode', '?')} platform={session.get('platform', '?')}/"
            f"{session.get('arch', '?')} wall={session.get('ts_wall', '?')}"
        )
        print(
            "build:   "
            f"probe={(build.get('probe_sha256') or 'n/a')[:12]} "
            f"gpu={(build.get('gpu_sha256') or 'n/a')[:12]} "
            f"net={(build.get('net_sha256') or 'n/a')[:12]} "
            f"hash_ms={fmt(build.get('hash_ms'), 1)}"
        )
    if session_end:
        print(
            "session_end: "
            f"records_written={session_end.get('records_written', '?')} "
            f"lines_written={session_end.get('lines_written', '?')} "
            f"lines_dropped={session_end.get('lines_dropped', '?')} "
            f"(overflow={session_end.get('queue_overflow_dropped', '?')} "
            f"late={session_end.get('late_rejected', '?')}) "
            f"queue_high_water={session_end.get('queue_high_water', '?')} "
            f"limits={session_end.get('queue_limit_lines', '?')}/"
            f"{session_end.get('queue_limit_bytes', '?')} "
            f"final_record_included={session_end.get('final_record_included', '?')}"
        )
        written = session_end.get("lines_written")
        if isinstance(written, int) and written + 1 != len(records):
            print(
                f"warning: session_end.lines_written={written} but file has {len(records)} records; "
                "the file may have been truncated after session_end or the accounting is stale"
            )

    print("\nbattles:")
    if not result["battles"]:
        print("  (none; no battle/start event in this trace)")
    for index, battle in enumerate(result["battles"], 1):
        print(
            f"  #{index} {fmt(battle['start_ms'], 1)}..{fmt(battle['end_ms'], 1)} ms "
            f"({fmt(battle['duration_ms'], 1)} ms) end={battle['reason']} "
            f"peers={battle['peers']} p2p={battle['p2p_windows']}w "
            f"input_frames={battle['input_frames']} stalls={battle['stalls']}"
        )

    print("\ntimeline:")
    if not by_key:
        print("  (none)")
    for key, entry in by_key.items():
        print(
            f"  {key:<34} count={entry['count']:<4} "
            f"first={fmt(entry['first_ms'], 1)} ms last={fmt(entry['last_ms'], 1)} ms"
        )
        if print_timeline:
            for event in events:
                if f"{event.get('cat', '')}/{event.get('name', '')}" != key:
                    continue
                if (not print_input_timeline and event.get("cat") == "input" and
                        event.get("name") in ("frame", "aggregate")):
                    continue
                extra = {
                    k: v
                    for k, v in event.items()
                    if k not in {"schema", "type", "ts_ns", "seq", "cat", "name"}
                }
                print(f"    +{fmt(rel_ms(event), 1):>10} ms {extra}")

    print("\npeers (UDP, per-second samples; RTT is the matching2 signaling ping):")
    if not result["peers"]:
        print("  (none)")
    for peer, entry in sorted(result["peers"].items()):
        print(f"  {peer}:")
        print(
            f"    tx {entry['tx_pkts']} pkts / {entry['tx_bytes']} B "
            f"({fmt(entry['tx_pps'], 2)} pkt/s); "
            f"rx {entry['rx_pkts']} pkts / {entry['rx_bytes']} B "
            f"({fmt(entry['rx_pps'], 2)} pkt/s); gaps {entry['gaps']}"
        )
        print(
            f"    jitter ms avg/p95/max "
            f"{fmt(entry['jitter_ms_avg'], 3)}/{fmt(entry['jitter_ms_p95'], 3)}/"
            f"{fmt(entry['jitter_ms_max'], 3)}; "
            f"rtt ms avg/min/p95/max "
            f"{fmt(entry['rtt_ms_avg'], 3)}/{fmt(entry['rtt_ms_min'], 3)}/"
            f"{fmt(entry['rtt_ms_p95'], 3)}/{fmt(entry['rtt_ms_max'], 3)}"
        )
        print(
            f"    active {fmt(entry['first_ms'], 1)}..{fmt(entry['last_ms'], 1)} ms "
            f"({entry['windows']} windows)"
        )

    frames = result["frames"]
    print("\nframe pacing:")
    print(
        f"  windows={frames['windows']} frames={frames['frames']} "
        f"min/avg/p50/p95/p99/max ms "
        f"{fmt(frames['min_ms'])}/{fmt(frames['avg_ms'])}/{fmt(frames['p50_ms'])}/"
        f"{fmt(frames['p95_ms'])}/{fmt(frames['p99_ms'])}/{fmt(frames['max_ms'])}"
    )
    print(
        f"  stalls > {fmt(frames['stall_ms'], 1)} ms: {frames['stalls']} "
        f"({fmt((frames['stall_fraction'] or 0) * 100.0, 2)}%)"
    )
    total = frames["frames"] or 1
    for label, count in frames["histogram"]:
        bar = "#" * max(0, int(round(40.0 * count / total)))
        print(f"  {label:<14} {count:>7} {100.0 * count / total:6.2f}% {bar}")

    inp = result["input"]
    print("\ninput timing (no input/button bytes are ever recorded):")
    if not inp["detail_frames"] and not inp["aggregates"]:
        print("  (none)")
    else:
        print(
            f"  detail frames={inp['detail_frames']} aggregates={inp['aggregates']} "
            f"samples={inp['samples']} startup={inp['startup_windows']} "
            f"snippets={inp['snippets']}"
        )
        print(
            f"  triggers={inp['triggers']} captures={inp['captures']} "
            f"suppressed={inp['suppressed']} ring_drops={inp['ring_drops']} "
            f"cap_drops={inp['cap_drops']} late={inp['late']}"
        )
        print(
            f"  end captures={inp['end_captures']} reasons={inp['end_reasons']} "
            f"stalls={inp['stall_captures']} stall_reasons={inp['stall_reasons']}"
        )
        for key, entry in inp["players"].items():
            print(
                f"  player {key}: n={entry['n']} "
                f"D min/avg/max {fmt(entry['d_min'])}/{fmt(entry['d_avg'])}/"
                f"{fmt(entry['d_max'])} stalls={entry['stalls']} "
                f"longest={entry['longest_stall']} "
                f"serial_repeats={entry['serial_stalls']} "
                f"longest_repeat={entry['longest_serial_stall']}"
            )
            for leg in ("pad", "gen", "send", "recv", "consume"):
                print(
                    f"    {leg:<7} p50/p95/p99 "
                    f"{fmt(entry[f'{leg}_p50'])}/{fmt(entry[f'{leg}_p95'])}/"
                    f"{fmt(entry[f'{leg}_p99'])}"
                )

    rtt_avgs = [
        entry["rtt_ms_avg"]
        for entry in result["peers"].values()
        if entry["rtt_ms_avg"] is not None
    ]
    print("\nrollback context (heuristic, not a latency measurement):")
    if frames["frames"]:
        print(f"  median present interval {fmt(frames['p50_ms'], 2)} ms.")
    else:
        print("  no frame windows were recorded.")
    if rtt_avgs:
        low = min(rtt_avgs) / 2.0
        high = max(rtt_avgs) / 2.0
        print(
            "  handshake RTT/2 is "
            f"{fmt(low, 3)}..{fmt(high, 3)} ms (see peers); a later rollback estimator may use "
            "this as a heuristic bound, not as measured one-way latency."
        )
    else:
        print("  no handshake RTT was recorded; this file does not bound network one-way delay.")
    print(
        "  Present-frame stalls are not a proven network wait and not a measured input delay; "
        "rollback delay D still needs a real battle trace."
    )
    return result


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("files", nargs="+", help="JSONL session file(s)")
    parser.add_argument("--json", action="store_true", help="print machine-readable JSON")
    parser.add_argument("--timeline", action="store_true", help="list every timeline event with its fields")
    parser.add_argument("--timeline-input", action="store_true",
                        help="include input/frame and input/aggregate rows in --timeline")
    args = parser.parse_args(argv)

    missing = [path for path in args.files if not os.path.isfile(path)]
    if missing:
        for path in missing:
            print(f"analyze: no such file: {path}", file=sys.stderr)
        return 2

    results = [analyze(path, args.json, args.timeline, args.timeline_input)
               for path in args.files]
    if args.json:
        json.dump(results if len(results) > 1 else results[0], sys.stdout, indent=2, sort_keys=True)
        print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
