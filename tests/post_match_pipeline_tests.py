#!/usr/bin/env python3
"""post_match_pipeline.py 强教师交叉复核与 CLI 预演单元测试。"""
from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import post_match_pipeline as pmp


class PostMatchPipelineTests(unittest.TestCase):
    def test_student_only_positive_and_hard_negative(self) -> None:
        # 正常高置信人体 + 头部 -> positive，保留学生框
        decision, boxes, clss = pmp.classify_harvest_frame(
            [(100, 80, 150, 200), (115, 82, 135, 102)],
            [0.86, 0.78],
            [0, 1],
        )
        self.assertEqual(decision, "positive")
        self.assertEqual(clss, [0, 1])
        self.assertEqual(len(boxes), 2)

        # 巨型幻影头框（宽 > 144）-> hard_negative
        decision, boxes, clss = pmp.classify_harvest_frame(
            [(10, 10, 180, 180)],
            [0.91],
            [1],
        )
        self.assertEqual(decision, "hard_negative")
        self.assertEqual(boxes, [])

    def test_teacher_confirms_and_replaces_labels(self) -> None:
        decision, boxes, clss = pmp.classify_harvest_frame(
            student_xyxy=[(100, 80, 150, 200), (115, 82, 135, 102)],
            student_confs=[0.80, 0.75],
            student_clss=[0, 1],
            teacher_xyxy=[(102, 79, 148, 201), (116, 81, 134, 100), (10, 10, 20, 20)],
            teacher_confs=[0.93, 0.88, 0.30],
            teacher_clss=[0, 1, 0],
            teacher_conf=0.50,
        )
        self.assertEqual(decision, "positive")
        self.assertEqual(clss, [0, 1])
        self.assertEqual(boxes[0], (102.0, 79.0, 148.0, 201.0))

    def test_teacher_disagrees_routes_to_hard_negative(self) -> None:
        # 学生高置信误报人体，但强教师未检出有效人体 -> teacher_disagree_hn
        decision, boxes, clss = pmp.classify_harvest_frame(
            student_xyxy=[(100, 80, 150, 200), (115, 82, 135, 102)],
            student_confs=[0.85, 0.74],
            student_clss=[0, 1],
            teacher_xyxy=[(100, 80, 150, 200)],
            teacher_confs=[0.22],
            teacher_clss=[0],
            teacher_conf=0.50,
        )
        self.assertEqual(decision, "teacher_disagree_hn")
        self.assertEqual(boxes, [])
        self.assertEqual(clss, [])

    def test_cli_harvest_dry_run_with_teacher(self) -> None:
        res = subprocess.run(
            [
                sys.executable,
                "-I",
                "-B",
                str(ROOT / "scripts" / "post_match_pipeline.py"),
                "--harvest",
                "--dry-run",
                "--tag",
                "unit-check",
                "--teacher-model",
                "yolo26l.pt",
                "--teacher-conf",
                "0.55",
                "--aux-root",
                str(ROOT / "temp" / "__nonexistent_aux__"),
                "--host-rec",
                str(ROOT / "temp" / "__nonexistent_rec__"),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        payload = json.loads(res.stdout)
        self.assertTrue(payload["harvest"]["dry_run"])
        self.assertEqual(payload["harvest"]["teacher_model"], "yolo26l.pt")
        self.assertAlmostEqual(payload["harvest"]["teacher_conf"], 0.55)

    def test_cleanup_removes_already_synced_aux_datasets_without_harvest(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            base = pathlib.Path(tmp)
            aux_root = base / "aux_root"
            host_rec = base / "rec"
            harvest_base = base / "harvests"
            (aux_root / "cache" / "datasets" / "sess-synced").mkdir(parents=True)
            (aux_root / "cache" / "datasets" / "sess-synced" / "a.jpg").write_bytes(b"1234")
            (aux_root / "cache" / "datasets" / "sess-unsynced").mkdir(parents=True)
            (aux_root / "cache" / "datasets" / "sess-unsynced" / "b.jpg").write_bytes(b"5678")
            (harvest_base / "harvest-20261228" / "aux_collected" / "sess-synced").mkdir(parents=True)
            (harvest_base / "harvest-20261228" / "aux_collected" / "sess-synced" / "a.jpg").write_bytes(b"1234")

            res = pmp.run_cleanup(aux_root, host_rec, harvest_root=None, dry_run=False, harvest_base=harvest_base)
            self.assertEqual(res["removed_synced_aux_datasets"], 1)
            self.assertFalse((aux_root / "cache" / "datasets" / "sess-synced").exists())
            self.assertTrue((aux_root / "cache" / "datasets" / "sess-unsynced").exists())

    def test_dual_teacher_sample_classification(self) -> None:
        # 双教师均确认同框人体与头 -> clean_positive
        verdict = pmp.classify_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.82), (1, 115, 82, 135, 102, 0.76)],
            cs2_teacher_boxes=[(0, 101, 79, 149, 201, 0.78), (1, 114, 81, 136, 103, 0.72)],
            coco_person_boxes=[(98, 78, 152, 202, 0.85)],
        )
        self.assertEqual(verdict, "clean_positive")

        # 学生触发但双教师均判无人 -> teacher_disagree_hn
        verdict = pmp.classify_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.68)],
            cs2_teacher_boxes=[(0, 100, 80, 150, 200, 0.12)],
            coco_person_boxes=[],
        )
        self.assertEqual(verdict, "teacher_disagree_hn")

        # 仅单边教师认可（如 COCO 判非人体壁灯） -> drop_ambiguous
        verdict = pmp.classify_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.72)],
            cs2_teacher_boxes=[(0, 100, 80, 150, 200, 0.60)],
            coco_person_boxes=[],
        )
        self.assertEqual(verdict, "drop_ambiguous")

        # CS2 教师发现未经 COCO 确认的孤立第 2 目标 -> drop_ambiguous
        verdict = pmp.classify_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.82)],
            cs2_teacher_boxes=[(0, 100, 80, 150, 200, 0.80), (2, 10, 20, 60, 120, 0.75)],
            coco_person_boxes=[(100, 80, 150, 200, 0.88)],
        )
        self.assertEqual(verdict, "drop_ambiguous")

        # 低置信学生边界难例（<0.58 半间隔采集）经双强教师一致确认 -> 必须保留并以强教师框落盘
        verdict_low, boxes_low = pmp.arbitrate_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.44), (1, 115, 82, 135, 102, 0.39)],
            cs2_teacher_boxes=[(0, 101, 79, 149, 201, 0.84), (1, 114, 81, 136, 103, 0.79)],
            coco_person_boxes=[(99, 78, 151, 202, 0.90)],
        )
        self.assertEqual(verdict_low, "clean_positive")
        self.assertEqual(len(boxes_low), 2)

        # 学生仅检出身体但漏检头框（或 0 框探索漏检帧），双强教师完整确认身体+头 -> 补盲收入 clean_positive
        verdict_miss_head, boxes_full = pmp.arbitrate_dual_teacher_sample(
            student_boxes=[(0, 100, 80, 150, 200, 0.78)],
            cs2_teacher_boxes=[(0, 101, 79, 149, 201, 0.86), (1, 114, 81, 136, 103, 0.74)],
            coco_person_boxes=[(99, 78, 151, 202, 0.91)],
        )
        self.assertEqual(verdict_miss_head, "clean_positive")
        self.assertEqual([b[0] for b in boxes_full], [0, 1])

    def test_report_markdown_and_html_rendering_and_escaping(self) -> None:
        summary = {
            "audit": {
                "alert": "<script>alert(1)</script>",
                "recoil_flywheel": {"ak47": {"drift_px": 1.2, "note": "a|b`c"}},
            },
            "harvest": {"clean_positives": 42, "teacher_disagreed_hn": 11, "batches": {"b1": 10}},
            "human_motion": {"valid_strokes": 1000},
            "cleanup": {
                "freed_host_gb": 12.5,
                "freed_aux_gb": 3.2,
                "removed_synced_aux_datasets": 2,
                "dry_run": True,
                "extra_key": "ok",
            },
        }
        md = pmp.render_markdown_report(summary, tag="20270101-test")
        self.assertIn("20270101-test", md)
        self.assertIn("ak47", md)
        self.assertIn("a\\|b`c", md)
        self.assertIn('``{"drift_px": 1.2, "note": "a\\|b`c"}``', md)
        self.assertIn('{"b1": 10}', md)
        self.assertIn("extra_key", md)
        self.assertIn("12.5", md)

        html_out = pmp.render_html_report(summary, tag="<tag>")
        self.assertIn("&lt;tag&gt;", html_out)
        self.assertNotIn("<script>alert(1)</script>", html_out)
        self.assertIn("&lt;script&gt;alert(1)&lt;/script&gt;", html_out)
        self.assertIn("双强教师素材归集", html_out)

        empty_md = pmp.render_markdown_report({})
        empty_html = pmp.render_html_report({})
        self.assertIn("Xen 实局综合战报", empty_md)
        self.assertIn("暂无模块数据", empty_html)


if __name__ == "__main__":
    unittest.main()
