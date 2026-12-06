"""net-diag analyzer: rematches must be separate battles, not one merged record."""
import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("net_diag_analyze", ROOT / "tools" / "net-diag" / "analyze.py")
analyze_mod = importlib.util.module_from_spec(spec)
sys.modules["net_diag_analyze"] = analyze_mod
spec.loader.exec_module(analyze_mod)


def event(ts, cat, name, **fields):
    return {"type": "event", "ts_ns": ts, "cat": cat, "name": name, **fields}


def peer(ts, n=1):
    return {"type": "p2p_peer", "ts_ns": ts, "peer": "p1", "window_ms": 1000,
            "tx_pkts": n, "rx_pkts": n, "tx_bytes": 64 * n, "rx_bytes": 64 * n}


def detail(ts, d=4):
    return {"type": "event", "ts_ns": ts, "cat": "input", "name": "frame",
            "player": 0, "impl": 1, "d_frames": d, "tick": 1}


class BattleSegmentTests(unittest.TestCase):
    def test_two_explicit_battles_are_separate(self):
        records = [
            event(0, "battle", "start", basis="match_peer"),
            peer(1_000_000_000),
            peer(2_000_000_000),
            event(3_000_000_000, "battle", "end", reason="idle"),
            event(4_000_000_000, "battle", "start", basis="match_peer"),
            peer(5_000_000_000),
            event(6_000_000_000, "battle", "end", reason="teardown"),
        ]
        battles = analyze_mod.battle_segments(records, 0)
        self.assertEqual(len(battles), 2)
        self.assertEqual(battles[0]["reason"], "idle")
        self.assertEqual(battles[1]["reason"], "teardown")
        self.assertEqual(battles[0]["p2p_windows"], 2)
        self.assertEqual(battles[1]["p2p_windows"], 1)
        self.assertAlmostEqual(battles[0]["duration_ms"], 3000.0)
        self.assertAlmostEqual(battles[1]["duration_ms"], 2000.0)

    def test_a_start_while_open_closes_the_previous_battle(self):
        records = [
            event(0, "battle", "start"),
            peer(1_000_000_000),
            event(2_000_000_000, "battle", "start"),  # the end event was lost
            peer(3_000_000_000),
            event(4_000_000_000, "battle", "end", reason="idle"),
        ]
        battles = analyze_mod.battle_segments(records, 0)
        self.assertEqual([b["reason"] for b in battles], ["next_start", "idle"])
        self.assertEqual([b["p2p_windows"] for b in battles], [1, 1])

    def test_a_gap_splits_a_merged_rematch(self):
        # One start/end pair, but the match-rate samples pause for 4 s in the middle: this is the
        # writer's idle close not firing between two battles.
        records = [
            event(0, "battle", "start"),
            peer(1_000_000_000),
            detail(2_000_000_000),
            peer(6_000_000_000),
            detail(7_000_000_000),
            event(8_000_000_000, "battle", "end", reason="idle"),
        ]
        battles = analyze_mod.battle_segments(records, 0)
        self.assertEqual(len(battles), 2, battles)
        self.assertEqual(battles[0]["reason"], "gap")
        self.assertEqual(battles[0]["p2p_windows"], 1)
        self.assertEqual(battles[0]["input_frames"], 1)
        self.assertEqual(battles[1]["p2p_windows"], 1)
        self.assertEqual(battles[1]["input_frames"], 1)
        self.assertAlmostEqual(battles[1]["start_ms"], 6000.0)

    def test_no_battle_events_means_no_battles(self):
        records = [peer(1_000_000_000), detail(2_000_000_000)]
        self.assertEqual(analyze_mod.battle_segments(records, 0), [])

    def test_records_outside_a_battle_are_not_counted(self):
        records = [
            peer(1_000_000_000),  # menu, before the start
            event(2_000_000_000, "battle", "start"),
            peer(3_000_000_000),
            event(4_000_000_000, "battle", "end", reason="idle"),
            peer(5_000_000_000),  # menu, after the end
        ]
        battles = analyze_mod.battle_segments(records, 0)
        self.assertEqual(len(battles), 1)
        self.assertEqual(battles[0]["p2p_windows"], 1)


class AnalyzeReportTests(unittest.TestCase):
    def test_analyze_json_lists_separate_battles(self):
        records = [
            {"type": "session", "session": "s", "ts_ns": 0, "title": "T"},
            event(0, "battle", "start"),
            peer(1_000_000_000),
            event(2_000_000_000, "battle", "end", reason="idle"),
            event(3_000_000_000, "battle", "start"),
            peer(4_000_000_000),
            event(5_000_000_000, "battle", "end", reason="teardown"),
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "session.jsonl"
            path.write_text("".join(json.dumps(r) + "\n" for r in records), encoding="utf-8")
            result = analyze_mod.analyze(str(path), True, False)
        self.assertEqual(len(result["battles"]), 2)
        self.assertEqual(result["battles"][0]["reason"], "idle")
        self.assertEqual(result["battles"][1]["reason"], "teardown")
        self.assertEqual(result["battles"][1]["p2p_windows"], 1)


if __name__ == "__main__":
    unittest.main()
