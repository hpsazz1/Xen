#!/usr/bin/env python3
"""实局压枪自监督漂移复盘单元测试。"""
from __future__ import annotations

import csv
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import post_match_pipeline as pmp  # noqa: E402


class PostMatchRecoilFlywheelTests(unittest.TestCase):
    def test_detects_actionable_systemic_drift(self):
        with tempfile.TemporaryDirectory() as td:
            csv_path = Path(td) / "rt.csv"
            with csv_path.open("w", encoding="utf-8", newline="") as f:
                w = csv.writer(f)
                w.writerow(["total_ms", "aim_recoil_y_owned", "aim_command_dx_counts", "aim_command_dy_counts"])
                # 合成 32 轮连发，每轮 10 帧 (前 5 发区间) 且 Aim Y 持续下压 +0.8 counts/帧
                for _ in range(32):
                    for _ in range(10):
                        w.writerow(["10.0", "true", "0.1", "0.8"])
                    w.writerow(["10.0", "false", "0.0", "0.0"])
            res = pmp.audit_recoil_flywheel([csv_path], min_actionable_bursts=30, drift_threshold_counts=0.45)
            self.assertEqual(res["effective_bursts"], 32)
            self.assertTrue(res["ilc_retrain_recommended"])
            self.assertTrue(any("压枪偏弱" in s for s in res["actionable_drifts"]))

    def test_no_false_alarm_below_burst_threshold(self):
        with tempfile.TemporaryDirectory() as td:
            csv_path = Path(td) / "rt.csv"
            with csv_path.open("w", encoding="utf-8", newline="") as f:
                w = csv.writer(f)
                w.writerow(["total_ms", "aim_recoil_y_owned", "aim_command_dx_counts", "aim_command_dy_counts"])
                for _ in range(5):
                    for _ in range(10):
                        w.writerow(["10.0", "true", "0.0", "1.0"])
                    w.writerow(["10.0", "false", "0.0", "0.0"])
            res = pmp.audit_recoil_flywheel([csv_path], min_actionable_bursts=30, drift_threshold_counts=0.45)
            self.assertEqual(res["effective_bursts"], 5)
            self.assertFalse(res["ilc_retrain_recommended"])


if __name__ == "__main__":
    unittest.main()
