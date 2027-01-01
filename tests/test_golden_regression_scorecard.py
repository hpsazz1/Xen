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

    def test_compute_ap_zero_and_partial_recall_no_phantom_area(self) -> None:
        # 0 检出类别 AP 必须严格为 0.0（修复旧实现 1.0+1e-6 哨兵算出 0.50 的问题）
        self.assertEqual(grs.compute_ap(np.array([], dtype=np.float32), np.array([], dtype=np.float32)), 0.0)
        # 2 个 GT 仅检出 1 个（R_max = 0.50，P = 1.0）：AP50 应在 ~0.50，绝不能虚增到 ~0.75
        ap_half = grs.compute_ap(np.array([0.50], dtype=np.float32), np.array([1.0], dtype=np.float32))
        self.assertGreaterEqual(ap_half, 0.49)
        self.assertLessEqual(ap_half, 0.52)

    def test_onnx_metadata_contract_alignment_with_cpp_detector(self) -> None:
        # 1) 原生 end2end=True
        native = grs.inspect_onnx_contract_metadata(
            {"end2end": "True", "names": "{0: 'CT-body', 1: 'CT-head', 2: 'T-body', 3: 'T-head'}"},
            [1, 300, 6],
        )
        self.assertEqual(native["resolved_format"], "END_TO_END")
        self.assertEqual(native["contract_variant"], "END_TO_END_NATIVE")
        self.assertTrue(native["cpp_detector_compatible"])

        # 2) end2end=False 但 args 中开启 nms=True（图内附加 NMS）
        graph_nms = grs.inspect_onnx_contract_metadata(
            {
                "end2end": "False",
                "args": "{'agnostic_nms': False, 'nms': True, 'opset': 17}",
                "names": "{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}",
            },
            [1, 1000, 6],
        )
        self.assertEqual(graph_nms["resolved_format"], "END_TO_END")
        self.assertEqual(graph_nms["contract_variant"], "END_TO_END_GRAPH_NMS")
        self.assertTrue(graph_nms["cpp_detector_compatible"])

        # 3) end2end=False、无 nms=True、但声明 4 类却输出 6 列 -> 歧义不兼容，禁止误判为单类 objectness
        bad_6col = grs.inspect_onnx_contract_metadata(
            {
                "end2end": "False",
                "args": "{'agnostic_nms': True, 'nms': False}",
                "names": "{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}",
            },
            [1, 1000, 6],
        )
        self.assertFalse(bad_6col["cpp_detector_compatible"])

    def test_small_head_and_head_only_metrics_and_gates(self) -> None:
        all_gts = {
            "full_body_small_head": [
                {"x1": 100.0, "y1": 100.0, "x2": 140.0, "y2": 200.0, "cls": 0},
                {"x1": 110.0, "y1": 100.0, "x2": 128.0, "y2": 120.0, "cls": 1},  # <=28px
                {"x1": 200.0, "y1": 50.0, "x2": 260.0, "y2": 110.0, "cls": 1},   # 60x60 正常/大头
            ],
            "head_peek_only": [
                {"x1": 50.0, "y1": 50.0, "x2": 72.0, "y2": 74.0, "cls": 3},  # <=28px & head-only image
            ],
        }
        good_preds = [
            ("full_body_small_head", [
                {"x1": 100.0, "y1": 100.0, "x2": 140.0, "y2": 200.0, "conf": 0.90, "cls": 0},
                {"x1": 110.0, "y1": 100.0, "x2": 128.0, "y2": 120.0, "conf": 0.85, "cls": 1},
                {"x1": 200.0, "y1": 50.0, "x2": 260.0, "y2": 110.0, "conf": 0.92, "cls": 1},
            ]),
            ("head_peek_only", [
                {"x1": 50.0, "y1": 50.0, "x2": 72.0, "y2": 74.0, "conf": 0.80, "cls": 3},
            ]),
        ]
        missed_peek_preds = [
            good_preds[0],
            ("head_peek_only", []),
        ]
        m_good = grs.compute_detection_metrics(good_preds, all_gts, iou_thresh=0.50, op_conf=0.45)
        m_bad = grs.compute_detection_metrics(missed_peek_preds, all_gts, iou_thresh=0.50, op_conf=0.45)
        self.assertEqual(m_good["small_head_le28px_at_045"]["gt"], 2)
        self.assertEqual(m_good["small_head_le28px_at_045"]["fp"], 0)
        self.assertAlmostEqual(m_good["small_head_le28px_at_045"]["precision"], 1.0, places=3)
        self.assertAlmostEqual(m_good["small_head_le28px_at_045"]["recall"], 1.0, places=3)
        self.assertAlmostEqual(m_good["small_head_le28px_at_045"]["f1"], 1.0, places=3)
        self.assertEqual(m_good["head_only_at_045"]["images"], 1)
        self.assertAlmostEqual(m_good["head_only_at_045"]["recall"], 1.0, places=3)
        self.assertAlmostEqual(m_bad["small_head_le28px_at_045"]["recall"], 0.5, places=3)

        base = {
            "generated_at_utc": "2027-01-01T00:00:00+00:00",
            "detector": {
                "model_name": "base.onnx",
                "model_sha256": "0" * 64,
                "output_contract": "CHANNEL_FIRST",
                "output_shape": [1, 8, 2100],
                "total_images": 2,
                "positive_images": 2,
                "hard_negative_images": 0,
                "metrics": m_good,
                "hard_negatives": {
                    "at_025": {"fp_images": 0, "hard_neg_images": 0, "fp_rate_pct": 0.0, "total_fp_boxes": 0},
                    "at_045": {"fp_images": 0, "hard_neg_images": 0, "fp_rate_pct": 0.0, "total_fp_boxes": 0},
                    "at_055": {"fp_images": 0, "hard_neg_images": 0, "fp_rate_pct": 0.0, "total_fp_boxes": 0},
                    "giant_phantom_heads_at_025": 0,
                },
                "ort_latency_ms": {"inference_p50": 3.0, "inference_p95": 3.5, "postprocess_p50": 0.1, "postprocess_p95": 0.2},
            },
            "head_only_subset": {
                "dataset_dir": "head_only_test",
                "total_images": 1,
                "metrics": {"head_at_conf_045": {"precision": 1.0, "recall": 1.0, "f1": 1.0, "gt": 1}},
            },
        }
        cand = {
            **base,
            "detector": {**base["detector"], "metrics": m_bad},
            "head_only_subset": {
                "dataset_dir": "head_only_test",
                "total_images": 1,
                "metrics": {"head_at_conf_045": {"precision": 0.0, "recall": 0.0, "f1": 0.0, "gt": 1}},
            },
        }
        gate = grs.compare_against_baseline(cand, base)
        self.assertEqual(gate["verdict"], "REGRESSION")
        failed_metrics = {c["metric"] for c in gate["checks"] if not c["passed"]}
        self.assertIn("small_head_le28px_recall@0.45", failed_metrics)
        self.assertIn("head_only_recall@0.45", failed_metrics)
        self.assertIn("head_only_subset_recall@0.45", failed_metrics)

        md = grs.render_markdown_scorecard(base)
        self.assertIn("小头框 (<=28px)", md)
        self.assertIn("纯头框样本 (head-only)", md)
        self.assertIn("独立半墙探头 (head-only) 专项子集", md)

    def test_missing_head_only_dir_raises(self) -> None:
        from unittest import mock
        missing_dir = Path("nonexistent_head_only_subset_dir_20270101")
        with mock.patch("sys.argv", ["golden_regression_scorecard.py", "--model", "dummy.onnx", "--head-only-dir", str(missing_dir)]):
            with mock.patch.object(grs, "evaluate_onnx_on_golden_set", return_value={}):
                with self.assertRaises(FileNotFoundError):
                    grs.main()


if __name__ == "__main__":
    unittest.main()
