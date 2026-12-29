import sys
import unittest
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import golden_regression_scorecard as grs


class GoldenRegressionScorecardTests(unittest.TestCase):
    def test_decode_end_to_end_contract(self) -> None:
        raw = np.zeros((1, 4, 6), dtype=np.float32)
        raw[0, 0] = [10.0, 20.0, 50.0, 80.0, 0.92, 1.0]
        raw[0, 1] = [100.0, 100.0, 140.0, 180.0, 0.40, 2.0]
        raw[0, 2] = [10.0, 10.0, 5.0, 5.0, 0.99, 0.0]  # invalid box
        raw[0, 3] = [0.0, 0.0, 10.0, 10.0, 0.05, 0.0]  # below conf
        contract, dets = grs.decode_onnx_output(raw, conf_threshold=0.20)
        self.assertEqual(contract, "END_TO_END")
        self.assertEqual(len(dets), 2)
        self.assertEqual(dets[0]["cls"], 1)
        self.assertAlmostEqual(dets[0]["conf"], 0.92, places=4)

    def test_decode_channel_first_with_nms(self) -> None:
        raw = np.zeros((1, 8, 3), dtype=np.float32)
        # Anchor 0 & 1 overlap heavily on class 1 -> NMS should keep higher score
        raw[0, :4, 0] = [50.0, 50.0, 20.0, 20.0]
        raw[0, 5, 0] = 0.88
        raw[0, :4, 1] = [51.0, 51.0, 20.0, 20.0]
        raw[0, 5, 1] = 0.72
        # Anchor 2 distinct on class 2
        raw[0, :4, 2] = [200.0, 200.0, 30.0, 40.0]
        raw[0, 6, 2] = 0.65
        contract, dets = grs.decode_onnx_output(raw, conf_threshold=0.25, nms_threshold=0.45)
        self.assertEqual(contract, "CHANNEL_FIRST")
        self.assertEqual(len(dets), 2)
        self.assertEqual(dets[0]["cls"], 1)
        self.assertEqual(dets[1]["cls"], 2)

    def test_compute_metrics_and_baseline_gate(self) -> None:
        all_gts = {
            "img1": [{"x1": 10.0, "y1": 10.0, "x2": 50.0, "y2": 50.0, "cls": 1}],
            "hn1": [],
        }
        good_preds = [
            ("img1", [{"x1": 11.0, "y1": 11.0, "x2": 49.0, "y2": 49.0, "conf": 0.90, "cls": 1}]),
            ("hn1", []),
        ]
        m = grs.compute_detection_metrics(good_preds, all_gts, iou_thresh=0.50, op_conf=0.45)
        self.assertAlmostEqual(m["mAP50"], 1.0, places=3)
        self.assertAlmostEqual(m["head_at_conf_045"]["recall"], 1.0, places=3)

        base = {
            "detector": {
                "metrics": m,
                "hard_negatives": {
                    "at_045": {"fp_rate_pct": 3.76},
                    "giant_phantom_heads_at_025": 0,
                },
            }
        }
        pass_gate = grs.compare_against_baseline(base, base)
        self.assertEqual(pass_gate["verdict"], "PASS")

        regressed = {
            "detector": {
                "metrics": {
                    "mAP50": 0.92,
                    "head_at_conf_045": {"recall": 0.80},
                },
                "hard_negatives": {
                    "at_045": {"fp_rate_pct": 8.0},
                    "giant_phantom_heads_at_025": 1,
                },
            }
        }
        fail_gate = grs.compare_against_baseline(regressed, base)
        self.assertEqual(fail_gate["verdict"], "REGRESSION")


if __name__ == "__main__":
    unittest.main()
