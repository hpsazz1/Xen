#!/usr/bin/env python3
"""grenade_batch_acquire.py 与 grenade_select_candidates.py 的离线单元测试。"""
from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import grenade_batch_acquire as acquire  # noqa: E402
import grenade_select_candidates as select  # noqa: E402


class GrenadeBatchAcquireTests(unittest.TestCase):
    def test_standing_left_throw(self) -> None:
        actions = [{"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000}]
        events, dur = acquire.actions_to_kmbox_events(actions)
        self.assertEqual(events, [
            {"at_ms": 0, "left": True, "right": False, "wasd": 0, "space": False, "ctrl": False, "shift": False},
            {"at_ms": 1000, "left": False, "right": False, "wasd": 0, "space": False, "ctrl": False, "shift": False},
        ])
        self.assertEqual(dur, 1120)

    def test_standing_right_and_both_throw(self) -> None:
        right = [{"type": "button", "button": "right", "start_ms": 0, "duration_ms": 1000}]
        ev_r, _ = acquire.actions_to_kmbox_events(right)
        self.assertTrue(ev_r[0]["right"])
        self.assertFalse(ev_r[0]["left"])

        both = [
            {"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000},
            {"type": "button", "button": "right", "start_ms": 0, "duration_ms": 1000},
        ]
        ev_b, _ = acquire.actions_to_kmbox_events(both)
        self.assertEqual(len(ev_b), 2)
        self.assertTrue(ev_b[0]["left"] and ev_b[0]["right"])
        self.assertFalse(ev_b[1]["left"] or ev_b[1]["right"])

    def test_jump_and_w_jump_throw(self) -> None:
        actions = [
            {"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000},
            {"type": "key", "key": "SPACE", "start_ms": 1000, "duration_ms": 40},
            {"type": "key", "key": "W", "start_ms": 1000, "duration_ms": 100},
        ]
        events, dur = acquire.actions_to_kmbox_events(actions)
        self.assertEqual(len(events), 4)
        self.assertEqual(events[1], {"at_ms": 1000, "left": False, "right": False, "wasd": 1, "space": True, "ctrl": False, "shift": False})
        self.assertEqual(events[2], {"at_ms": 1040, "left": False, "right": False, "wasd": 1, "space": False, "ctrl": False, "shift": False})
        self.assertEqual(events[3], {"at_ms": 1100, "left": False, "right": False, "wasd": 0, "space": False, "ctrl": False, "shift": False})
        self.assertEqual(dur, 1220)

    def test_crouch_and_crouch_jump_throw(self) -> None:
        actions = [
            {"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000},
            {"type": "key", "key": "SPACE", "start_ms": 1000, "duration_ms": 40},
            {"type": "key", "key": "CTRL", "start_ms": 0, "duration_ms": 1040},
        ]
        events, dur = acquire.actions_to_kmbox_events(actions)
        self.assertTrue(events[0]["ctrl"] and events[0]["left"])
        self.assertTrue(events[1]["ctrl"] and events[1]["space"] and not events[1]["left"])
        self.assertFalse(events[2]["ctrl"] or events[2]["space"])
        self.assertEqual(dur, 1160)

    def test_invalid_actions_rejected(self) -> None:
        with self.assertRaises(ValueError):
            acquire.actions_to_kmbox_events([])
        with self.assertRaises(ValueError):
            acquire.actions_to_kmbox_events([{"type": "key", "key": "F1", "start_ms": 0, "duration_ms": 50}])
        with self.assertRaises(ValueError):
            acquire.actions_to_kmbox_events([{"type": "button", "button": "left", "start_ms": -1, "duration_ms": 50}])

    def test_candidate_dedup_and_selection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            g = Path(td) / "grenade"
            (g / "plans").mkdir(parents=True)
            (g / "references").mkdir(parents=True)
            keep_plan = {
                "map": "de_mirage",
                "team": "T",
                "name": "Mirage Stairs Smoke",
                "command": "setpos 100 200 10; setang -30 90 0",
                "destination_name": "Stairs",
                "actions": [{"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000}],
            }
            dup_plan = dict(keep_plan, name="Mirage Stairs Smoke 2", usage_count_3m=200, movement="原地投")
            dup_plan["command"] = "setpos 105 202 10; setang -30.5 90.2 0"
            molo_plan = {
                "map": "de_mirage",
                "team": "CT",
                "name": "Mirage A Default Molotov",
                "command": "setpos -100 500 20; setang -20 -45 0",
                "destination_name": "A Default",
                "usage_count_3m": 80,
                "movement": "原地投",
                "actions": [{"type": "button", "button": "left", "start_ms": 0, "duration_ms": 1000}],
            }
            (g / "plans" / "keep.json").write_text(json.dumps(keep_plan), encoding="utf-8")
            (g / "plans" / "dup.json").write_text(json.dumps(dup_plan), encoding="utf-8")
            (g / "plans" / "molo.json").write_text(json.dumps(molo_plan), encoding="utf-8")
            (g / "review-marks.json").write_text(json.dumps({"marks": {"keep.json": {"mark": "keep"}}}), encoding="utf-8")

            res = select.build_candidates(g, maps=("de_mirage",), quotas={"de_mirage": {"smoke": 2, "molotov": 2, "flash": 2}})
            ids = [x["plan_id"] for x in res["candidates"]]
            self.assertEqual(ids, ["molo.json"])


if __name__ == "__main__":
    unittest.main()
