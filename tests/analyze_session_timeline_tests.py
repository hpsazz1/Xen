#!/usr/bin/env python3
"""scripts/analyze_session_timeline.py 离线单元测试。"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "analyze_session_timeline.py"


def check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="xen-timeline-test-") as td:
        base = Path(td)
        archive_dir = base / "archive"
        recoil_dir = base / "recoil"
        input_dir = base / "input_training"
        out_dir = base / "out"
        archive_dir.mkdir()
        recoil_dir.mkdir()
        input_dir.mkdir()

        # 1. 构造主机 .sync.jsonl（含两个同步锚点）
        sync_log = base / "capture.sync.jsonl"
        sync_records = [
            {"type": "encoded_marker", "marker_id": "m-1", "video_seconds": 10.0},
            {
                "type": "auxiliary_sync",
                "marker_id": "m-1",
                "state": "queued",
                "clock_mapping": {
                    "offset_aux_minus_source_ns": "5000000000",
                    "mapped_paint_begin_aux_steady_ns": "100000000000",
                    "network_round_trip_ns": "1200000",
                    "network_uncertainty_ns": "600000",
                },
            },
            {"type": "encoded_marker", "marker_id": "m-2", "video_seconds": 20.0},
            {
                "type": "auxiliary_sync",
                "marker_id": "m-2",
                "state": "queued",
                "clock_mapping": {
                    "offset_aux_minus_source_ns": "5000000000",
                    "mapped_paint_begin_aux_steady_ns": "110000000000",
                    "network_round_trip_ns": "1000000",
                    "network_uncertainty_ns": "500000",
                },
            },
        ]
        sync_log.write_text("\n".join(json.dumps(r) for r in sync_records) + "\n", encoding="utf-8")

        # 2. 构造辅机 SessionArchive
        (archive_dir / "manifest.json").write_text(
            json.dumps({
                "schema": 1,
                "session_id": "test-run-001",
                "closed": True,
                "complete": True,
                "started_steady_ns": "99000000000",
                "ended_steady_ns": "112000000000",
            }),
            encoding="utf-8",
        )
        (archive_dir / "marker-1.json").write_text(
            json.dumps({
                "schema": 1,
                "label": "video_sync",
                "steady_ns": "100000500000",
                "video_sync": {"marker_id": "m-1", "stage": "receipt"},
            }),
            encoding="utf-8",
        )
        csv_lines = [
            "# session_id=test-run-001",
            "sequence,capture_ms,queue_ms,inference_ms,aim_ms,mouse_ms,total_ms,"
            "capture_to_control_ms,control_to_mouse_protocol_ack_ms,"
            "mouse_sent,aim_lock_active,aim_has_target,aim_track_id,aim_lead_active,"
            "aim_delay_compensation_active,aim_quantization_zero_x,"
            "aim_control_center_x,aim_control_center_y,aim_base_x,aim_base_y,"
            "aim_command_dx_counts,aim_command_dy_counts,control_steady_ns,"
            "aim_background_motion_status_x,aim_background_motion_use_x",
            "1,1.2,0.3,2.5,0.4,0.8,5.2,4.4,1.1,1,1,1,7,1,1,0,160,160,164,163,4,3,105000000000,VALID,CONSUMED",
            "2,1.5,0.4,2.8,0.5,0.0,5.2,4.7,0.0,0,1,1,7,0,0,1,160,160,160,160,0,0,106000000000,FOREGROUND,UNAVAILABLE",
        ]
        (archive_dir / "segment-1.csv").write_text("\n".join(csv_lines) + "\n", encoding="utf-8")

        # 3. 构造 RecoilBatchArchive
        (recoil_dir / "batch-1-1.json").write_text(
            json.dumps({
                "session_id": "test-run-001",
                "recoil": {
                    "schema": 2,
                    "profile_schema_version": 3,
                    "execution": {
                        "batch": {
                            "firing_id": 1,
                            "begin_at_steady_ns": 105000000000,
                            "coverage_complete": True,
                            "end_reason": "RELEASED",
                        },
                        "records": [
                            {"receipt": "ACKNOWLEDGED"},
                            {"receipt": "ACKNOWLEDGED"},
                        ],
                    },
                },
            }),
            encoding="utf-8",
        )

        # 4. 构造 InputTraining
        (input_dir / "session_envelope.json").write_text(
            json.dumps({"schema": 1, "run_id": "input_training", "steady_ns": "105000000000"}),
            encoding="utf-8",
        )
        (input_dir / "summary.csv").write_text(
            "from,to,delta_ns,grade,atomic_ambiguous,uncertainty_crosses_boundary\n"
            "A,D,12000000,0,0,0\n",
            encoding="utf-8",
        )

        res = subprocess.run(
            [
                sys.executable, "-I", "-B", str(SCRIPT),
                "--archive-dir", str(archive_dir),
                "--sync-log", str(sync_log),
                "--recoil-dir", str(recoil_dir),
                "--input-training-dir", str(input_dir),
                "--output-dir", str(out_dir),
            ],
            capture_output=True, text=True, check=False,
        )
        check(res.returncode == 0, f"脚本运行失败: {res.stderr}\n{res.stdout}")

        report = json.loads((out_dir / "timeline_report.json").read_text(encoding="utf-8"))
        md = (out_dir / "timeline_summary.md").read_text(encoding="utf-8")
        check(report["sync"]["valid_anchors"] == 2, "同步锚点数应为 2")
        check(report["archive"]["matched_video_sync_markers"] == 1, "辅机匹配同步标记数应为 1")
        check(report["archive"]["analyzed_frames"] == 2, "分析帧数应为 2")
        check(report["archive"]["aim_metrics"]["lead_active_frames"] == 1, "预测激活帧应为 1")
        check(report["archive"]["aim_metrics"]["background_motion_status"]["VALID"] == 1, "VALID 状态统计错误")
        ev0 = report["archive"]["timeline_sample_events"][0]
        check(abs(ev0["video_seconds"] - 15.0) < 1e-3, f"时间轴插值错误: {ev0['video_seconds']}")
        check(report["recoil"]["acked_commands"] == 2, "压枪 ACK 统计错误")
        check(report["recoil"]["batch_summaries"][0]["video_seconds"] == 15.0, "压枪批次视频时间映射错误")
        check(report["input_training"]["timing_pairs"] == 1, "输入训练统计错误")
        check("主链延迟分布" in md and "自瞄 / 预测 / 移动补偿诊断" in md, "Markdown 摘要缺少关键章节")

    print("analyze_session_timeline_tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
