#!/usr/bin/env python3
"""压枪黄金回归评分卡单元测试。"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import recoil_scorecard as scorecard  # noqa: E402


def _make_run(scale: float, n: int = 30) -> dict:
    return {
        "video_sha256": "a" * 64,
        "impacts": [[i * 100.0, 100.0 + i * 2.0 * scale, 200.0 - i * 4.0 * scale] for i in range(n)],
    }


def _make_profile(substeps: int = 10, total_x: float = 10.0, total_y: float = 50.0) -> dict:
    events = []
    dt = 100.0 / substeps
    for i in range(1, substeps + 1):
        events.append([round(i * dt, 3), round(total_x / substeps, 4), round(total_y / substeps, 4)])
    return {"schema_version": 3, "events": events}


class RecoilScorecardTests(unittest.TestCase):
    def test_pass_when_better_than_baseline_and_incumbent(self):
        report = {
            "weapon_id": "weapon_ak47",
            "candidate_sha256": "1" * 64,
            "runs": [_make_run(1.0)],
            "rounded_cumulative_counts": [[0, 0], [10, 50]],
        }
        cand = _make_profile(10, 10.0, 50.0)
        card = scorecard.evaluate_candidate(
            cand, report, [_make_run(0.2)],
            incumbent_runs=[_make_run(0.35)],
            incumbent_profile=_make_profile(1, 10.0, 50.0),
        )
        self.assertEqual(card["verdict"], "PASS")
        self.assertGreater(card["reduction_1_10"], 0.7)
        self.assertLess(card["vs_incumbent"]["delta_rms_1_10_px"], 0.0)

    def test_reject_on_core_regression_against_incumbent(self):
        report = {
            "weapon_id": "weapon_ak47",
            "candidate_sha256": "2" * 64,
            "runs": [_make_run(1.0)],
            "rounded_cumulative_counts": [[0, 0], [10, 50]],
        }
        cand = _make_profile(10, 10.0, 50.0)
        card = scorecard.evaluate_candidate(
            cand, report, [_make_run(0.55)],
            incumbent_runs=[_make_run(0.25)],
            incumbent_profile=_make_profile(10, 10.0, 50.0),
        )
        self.assertEqual(card["verdict"], "REJECT")
        self.assertTrue(any("前10发较现役回退" in r for r in card["reasons"]))

    def test_reject_on_conservation_violation(self):
        report = {
            "weapon_id": "weapon_ak47",
            "candidate_sha256": "3" * 64,
            "runs": [_make_run(1.0)],
            "rounded_cumulative_counts": [[0, 0], [10, 50]],
        }
        cand = _make_profile(10, 10.0, 42.0)  # 故意少 8 counts
        card = scorecard.evaluate_candidate(cand, report, [_make_run(0.2)])
        self.assertEqual(card["verdict"], "REJECT")
        self.assertTrue(any("位移守恒" in r for r in card["reasons"]))


if __name__ == "__main__":
    unittest.main()
