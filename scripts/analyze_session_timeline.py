#!/usr/bin/env python3
"""Xen 主辅机录像与全量归档日志统一时间轴联合分析工具。

输入：
  --archive-dir         辅机 SessionArchive 目录（含 manifest.json / marker-*.json / segment-*.csv / segment-*.json）
  --sync-log            主机 XenRecorder 生成的 .sync.jsonl（可选，提供视频 PTS ↔ 辅机 steady_ns 映射）
  --recoil-dir          辅机 RecoilBatchArchive 目录（可选，含 batch-*.json）
  --input-training-dir  辅机 InputTraining 目录（可选，含 session_envelope.json / summary.csv）
  --output-dir          输出目录（生成 timeline_report.json 与 timeline_summary.md）
  --start-sec / --end-sec 可选视频时间窗过滤（秒）

仅使用 Python 标准库，无额外依赖，便于主辅机与 CI 直接运行。
"""
from __future__ import annotations

import argparse
import csv
import json
import math
from collections import Counter
from pathlib import Path
from typing import Any


def _safe_int(value: Any, default: int | None = None) -> int | None:
    if value is None or value == "":
        return default
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


def _safe_float(value: Any, default: float | None = None) -> float | None:
    if value is None or value == "":
        return default
    try:
        v = float(value)
        return v if math.isfinite(v) else default
    except (TypeError, ValueError):
        return default


def _safe_bool(value: Any) -> bool:
    if isinstance(value, bool):
        return value
    s = str(value).strip().lower()
    return s in ("1", "true", "yes")


def percentile(values: list[float], p: float) -> float | None:
    if not values:
        return None
    s = sorted(values)
    idx = (len(s) - 1) * (p / 100.0)
    lo = int(math.floor(idx))
    hi = int(math.ceil(idx))
    if lo == hi:
        return round(s[lo], 4)
    return round(s[lo] + (s[hi] - s[lo]) * (idx - lo), 4)


def summarize_series(values: list[float]) -> dict[str, Any]:
    if not values:
        return {"count": 0, "mean": None, "p50": None, "p95": None, "p99": None, "max": None}
    return {
        "count": len(values),
        "mean": round(sum(values) / len(values), 4),
        "p50": percentile(values, 50.0),
        "p95": percentile(values, 95.0),
        "p99": percentile(values, 99.0),
        "max": round(max(values), 4),
    }


def load_sync_log(path: Path) -> dict[str, Any]:
    """解析主机 XenRecorder .sync.jsonl，建立 video_seconds ↔ aux_steady_ns 映射锚点。"""
    encoded_by_id: dict[str, dict[str, Any]] = {}
    anchors: list[dict[str, Any]] = []
    failed_syncs = 0

    for raw_line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line:
            continue
        rec = json.loads(line)
        rec_type = rec.get("type")
        if rec_type == "encoded_marker" or ("marker_id" in rec and "video_seconds" in rec):
            mid = str(rec.get("marker_id") or rec.get("id") or "")
            if mid:
                encoded_by_id[mid] = rec
        elif rec_type == "auxiliary_sync":
            mid = str(rec.get("marker_id") or "")
            if rec.get("state") != "queued":
                failed_syncs += 1
                continue
            mapping = rec.get("clock_mapping") or {}
            offset_ns = _safe_int(mapping.get("offset_aux_minus_source_ns"))
            mapped_aux_ns = _safe_int(mapping.get("mapped_paint_begin_aux_steady_ns"))
            rtt_ns = _safe_int(mapping.get("network_round_trip_ns"), 0)
            unc_ns = _safe_int(mapping.get("network_uncertainty_ns"), 0)
            enc = encoded_by_id.get(mid, {})
            video_sec = _safe_float(enc.get("video_seconds"))
            if mapped_aux_ns is not None and video_sec is not None:
                anchors.append({
                    "marker_id": mid,
                    "video_seconds": video_sec,
                    "aux_steady_ns": mapped_aux_ns,
                    "offset_aux_minus_source_ns": offset_ns,
                    "network_rtt_ms": round((rtt_ns or 0) / 1e6, 4),
                    "network_uncertainty_ms": round((unc_ns or 0) / 1e6, 4),
                })

    anchors.sort(key=lambda item: item["aux_steady_ns"])
    return {
        "path": str(path),
        "encoded_markers": len(encoded_by_id),
        "valid_anchors": len(anchors),
        "failed_syncs": failed_syncs,
        "anchors": anchors,
    }


def map_aux_ns_to_video_seconds(aux_steady_ns: int | None, anchors: list[dict[str, Any]]) -> float | None:
    if aux_steady_ns is None or not anchors:
        return None
    if len(anchors) == 1:
        a = anchors[0]
        return a["video_seconds"] + (aux_steady_ns - a["aux_steady_ns"]) / 1e9
    # 选取包围或最近的相邻两个锚点进行线性插值，自然吸收时钟微漂移
    if aux_steady_ns <= anchors[0]["aux_steady_ns"]:
        a0, a1 = anchors[0], anchors[1]
    elif aux_steady_ns >= anchors[-1]["aux_steady_ns"]:
        a0, a1 = anchors[-2], anchors[-1]
    else:
        a0, a1 = anchors[0], anchors[1]
        for i in range(len(anchors) - 1):
            if anchors[i]["aux_steady_ns"] <= aux_steady_ns <= anchors[i + 1]["aux_steady_ns"]:
                a0, a1 = anchors[i], anchors[i + 1]
                break
    dt_ns = a1["aux_steady_ns"] - a0["aux_steady_ns"]
    if dt_ns <= 0:
        return a0["video_seconds"] + (aux_steady_ns - a0["aux_steady_ns"]) / 1e9
    rate = (a1["video_seconds"] - a0["video_seconds"]) / (dt_ns / 1e9)
    return a0["video_seconds"] + ((aux_steady_ns - a0["aux_steady_ns"]) / 1e9) * rate


def parse_segment_csv(csv_path: Path) -> list[dict[str, str]]:
    rows: list[dict[str, str]] = []
    with csv_path.open("r", encoding="utf-8", errors="replace", newline="") as f:
        header: list[str] | None = None
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            header = next(csv.reader([line]))
            break
        if not header:
            return rows
        reader = csv.DictReader(f, fieldnames=header)
        for row in reader:
            if not row or not row.get("sequence"):
                continue
            rows.append(row)
    return rows


def analyze_archive(
    archive_dir: Path,
    anchors: list[dict[str, Any]],
    start_sec: float | None = None,
    end_sec: float | None = None,
) -> dict[str, Any]:
    manifest_path = archive_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8-sig")) if manifest_path.is_file() else {}
    started_steady_ns = _safe_int(manifest.get("started_steady_ns"))

    # 读取辅机落盘的 marker-*.json 核对同步锚点交付率
    aux_markers: list[dict[str, Any]] = []
    aux_video_sync_ids: set[str] = set()
    for mp in sorted(archive_dir.glob("marker-*.json")):
        m = json.loads(mp.read_text(encoding="utf-8-sig"))
        aux_markers.append(m)
        vs = m.get("video_sync")
        if isinstance(vs, dict) and vs.get("marker_id"):
            aux_video_sync_ids.add(str(vs["marker_id"]))

    latency_keys = [
        "capture_ms", "queue_ms", "inference_ms", "aim_ms", "mouse_ms",
        "total_ms", "capture_to_control_ms", "control_to_mouse_protocol_ack_ms",
    ]
    latencies: dict[str, list[float]] = {k: [] for k in latency_keys}
    bg_status_counts: Counter[str] = Counter()
    bg_use_counts: Counter[str] = Counter()

    total_frames = 0
    filtered_frames = 0
    target_frames = 0
    lock_frames = 0
    lead_active_frames = 0
    delay_comp_active_frames = 0
    quantization_zero_frames = 0
    mouse_sent_frames = 0
    lock_errors_px: list[float] = []
    timeline_events: list[dict[str, Any]] = []

    def _segment_order(p: Path) -> tuple[int, str]:
        stem = p.stem
        parts = stem.split("-")
        return (int(parts[1]) if len(parts) > 1 and parts[1].isdigit() else 0, stem)

    segment_csvs = sorted(archive_dir.glob("segment-*.csv"), key=_segment_order)
    for csv_path in segment_csvs:
        for row in parse_segment_csv(csv_path):
            total_frames += 1
            ctrl_ns = _safe_int(row.get("control_steady_ns")) or _safe_int(row.get("capture_steady_ns"))
            video_sec = map_aux_ns_to_video_seconds(ctrl_ns, anchors)
            if start_sec is not None and video_sec is not None and video_sec < start_sec:
                continue
            if end_sec is not None and video_sec is not None and video_sec > end_sec:
                continue
            filtered_frames += 1

            for k in latency_keys:
                val = _safe_float(row.get(k))
                if val is not None and val >= 0.0:
                    latencies[k].append(val)

            bg_status = row.get("aim_background_motion_status_x") or "UNKNOWN"
            bg_use = row.get("aim_background_motion_use_x") or "UNKNOWN"
            bg_status_counts[bg_status] += 1
            bg_use_counts[bg_use] += 1

            has_target = _safe_bool(row.get("aim_has_target"))
            lock_active = _safe_bool(row.get("aim_lock_active"))
            lead_active = _safe_bool(row.get("aim_lead_active"))
            delay_active = _safe_bool(row.get("aim_delay_compensation_active"))
            qzero = _safe_bool(row.get("aim_quantization_zero_x"))
            msent = _safe_bool(row.get("mouse_sent"))

            if has_target:
                target_frames += 1
            if lock_active:
                lock_frames += 1
            if lead_active:
                lead_active_frames += 1
            if delay_active:
                delay_comp_active_frames += 1
            if qzero:
                quantization_zero_frames += 1
            if msent:
                mouse_sent_frames += 1

            if lock_active and has_target:
                cx = _safe_float(row.get("aim_control_center_x"))
                cy = _safe_float(row.get("aim_control_center_y"))
                bx = _safe_float(row.get("aim_base_x"))
                by = _safe_float(row.get("aim_base_y"))
                if None not in (cx, cy, bx, by):
                    err = math.hypot(bx - cx, by - cy)
                    lock_errors_px.append(err)

            # 仅把关键样本点写入轻量时间线（最多采样 2000 条防止报告膨胀）
            if len(timeline_events) < 2000 and (msent or lead_active):
                elapsed_ms = (
                    round((ctrl_ns - started_steady_ns) / 1e6, 3)
                    if (ctrl_ns is not None and started_steady_ns is not None)
                    else None
                )
                timeline_events.append({
                    "kind": "aim_frame",
                    "sequence": _safe_int(row.get("sequence")),
                    "aux_steady_ns": ctrl_ns,
                    "session_elapsed_ms": elapsed_ms,
                    "video_seconds": round(video_sec, 4) if video_sec is not None else None,
                    "track_id": _safe_int(row.get("aim_track_id")),
                    "dx": _safe_int(row.get("aim_command_dx_counts"), 0),
                    "dy": _safe_int(row.get("aim_command_dy_counts"), 0),
                    "lead_active": lead_active,
                    "bg_status": bg_status,
                })

    # 统计 segment-*.json 中的 Trigger / AutoStop 摘要
    trigger_events = 0
    auto_stop_events = 0
    for jp in sorted(archive_dir.glob("segment-*.json")):
        if jp.name.endswith(".meta.json"):
            continue
        doc = json.loads(jp.read_text(encoding="utf-8-sig"))
        aux_sec = doc.get("auxiliary") or {}
        trig = aux_sec.get("trigger") or doc.get("trigger") or {}
        stop = aux_sec.get("auto_stop") or doc.get("auto_stop") or {}
        if isinstance(trig.get("events"), list):
            trigger_events += len(trig["events"])
        if isinstance(stop.get("events"), list):
            auto_stop_events += len(stop["events"])

    matched_anchor_ids = [a["marker_id"] for a in anchors if a["marker_id"] in aux_video_sync_ids]
    denom = max(1, filtered_frames)
    lock_denom = max(1, lock_frames)

    return {
        "archive_dir": str(archive_dir),
        "session_id": manifest.get("session_id"),
        "complete": manifest.get("complete"),
        "segments_scanned": len(segment_csvs),
        "total_frames": total_frames,
        "analyzed_frames": filtered_frames,
        "aux_markers_count": len(aux_markers),
        "matched_video_sync_markers": len(matched_anchor_ids),
        "latencies_ms": {k: summarize_series(v) for k, v in latencies.items()},
        "aim_metrics": {
            "target_frames": target_frames,
            "lock_frames": lock_frames,
            "mouse_sent_frames": mouse_sent_frames,
            "lead_active_frames": lead_active_frames,
            "lead_active_rate_on_lock": round(lead_active_frames / lock_denom, 4) if lock_frames else 0.0,
            "delay_comp_active_frames": delay_comp_active_frames,
            "quantization_zero_frames": quantization_zero_frames,
            "quantization_zero_rate": round(quantization_zero_frames / denom, 4),
            "lock_base_error_roi_px": summarize_series(lock_errors_px),
            "background_motion_status": dict(bg_status_counts),
            "background_motion_use": dict(bg_use_counts),
        },
        "auxiliary_events": {
            "trigger_events": trigger_events,
            "auto_stop_events": auto_stop_events,
        },
        "timeline_sample_events": timeline_events,
    }


def analyze_recoil_batches(recoil_dir: Path, anchors: list[dict[str, Any]]) -> dict[str, Any]:
    batches = 0
    complete_batches = 0
    total_commands = 0
    acked_commands = 0
    profile_schemas: Counter[str] = Counter()
    batch_summaries: list[dict[str, Any]] = []

    for bp in sorted(recoil_dir.glob("batch-*.json")):
        doc = json.loads(bp.read_text(encoding="utf-8-sig"))
        batches += 1
        rec = doc.get("recoil") or {}
        ps = rec.get("profile_schema_version")
        profile_schemas[str(ps if ps is not None else "unknown")] += 1
        exe = rec.get("execution") or {}
        batch = exe.get("batch") or {}
        records = exe.get("records") or []
        if batch.get("coverage_complete"):
            complete_batches += 1
        total_commands += len(records)
        acked = sum(1 for r in records if r.get("receipt") == "ACKNOWLEDGED")
        acked_commands += acked
        begin_ns = _safe_int(batch.get("begin_at_steady_ns"))
        batch_summaries.append({
            "file": bp.name,
            "firing_id": batch.get("firing_id"),
            "begin_steady_ns": begin_ns,
            "video_seconds": round(v, 4) if (v := map_aux_ns_to_video_seconds(begin_ns, anchors)) is not None else None,
            "records": len(records),
            "acked": acked,
            "end_reason": batch.get("end_reason"),
            "complete": bool(batch.get("coverage_complete")),
        })

    return {
        "recoil_dir": str(recoil_dir),
        "batches": batches,
        "complete_batches": complete_batches,
        "total_commands": total_commands,
        "acked_commands": acked_commands,
        "profile_schema_versions": dict(profile_schemas),
        "batch_summaries": batch_summaries[:100],
    }


def analyze_input_training(input_dir: Path) -> dict[str, Any]:
    env_path = input_dir / "session_envelope.json"
    envelope = json.loads(env_path.read_text(encoding="utf-8-sig")) if env_path.is_file() else {}
    summary_path = input_dir / "summary.csv"
    deltas_ms: list[float] = []
    if summary_path.is_file():
        with summary_path.open("r", encoding="utf-8", errors="replace", newline="") as f:
            for row in csv.DictReader(f):
                dns = _safe_float(row.get("delta_ns"))
                if dns is not None:
                    deltas_ms.append(dns / 1e6)
    return {
        "input_training_dir": str(input_dir),
        "session_envelope": envelope,
        "timing_pairs": len(deltas_ms),
        "delta_ms": summarize_series(deltas_ms),
    }


def render_markdown(report: dict[str, Any]) -> str:
    lines: list[str] = [
        "# Xen 主辅机视频与日志联合分析报告",
        "",
        f"- **会话 ID**: `{report['archive'].get('session_id') or 'N/A'}`",
        f"- **分析帧数**: {report['archive']['analyzed_frames']} / {report['archive']['total_frames']}",
    ]
    sync = report.get("sync")
    if sync:
        lines.append(
            f"- **视频同步锚点**: 有效 {sync['valid_anchors']} / 编码 {sync['encoded_markers']} "
            f"(辅机落盘核对匹配 {report['archive']['matched_video_sync_markers']})"
        )
    lines.extend(["", "## 1. 主链延迟分布 (ms)", "", "| 阶段 | 样本数 | Mean | P50 | P95 | P99 | Max |", "|---|---:|---:|---:|---:|---:|---:|"])
    for key, stats in report["archive"]["latencies_ms"].items():
        if stats["count"] == 0:
            continue
        lines.append(
            f"| `{key}` | {stats['count']} | {stats['mean']} | {stats['p50']} | "
            f"{stats['p95']} | {stats['p99']} | {stats['max']} |"
        )

    aim = report["archive"]["aim_metrics"]
    err = aim["lock_base_error_roi_px"]
    lines.extend([
        "",
        "## 2. 自瞄 / 预测 / 移动补偿诊断",
        "",
        f"- 锁敌帧: {aim['lock_frames']} | 发送鼠标帧: {aim['mouse_sent_frames']}",
        f"- 预测提前量激活帧: {aim['lead_active_frames']}（锁敌占比 `{aim['lead_active_rate_on_lock']*100:.1f}%`）",
        f"- 延迟补偿激活帧: {aim['delay_comp_active_frames']} | 量化归零率: `{aim['quantization_zero_rate']*100:.1f}%`",
        f"- 锁敌基础误差 (ROI px): mean={err['mean']}, p50={err['p50']}, p95={err['p95']}, max={err['max']}",
        f"- 背景运动状态分布: `{json.dumps(aim['background_motion_status'], ensure_ascii=False)}`",
        f"- 背景运动消费分布: `{json.dumps(aim['background_motion_use'], ensure_ascii=False)}`",
    ])

    if report.get("recoil"):
        r = report["recoil"]
        lines.extend([
            "",
            "## 3. 压枪归档摘要",
            "",
            f"- 批次数: {r['batches']}（完整 {r['complete_batches']}）| 命令数: {r['total_commands']}（ACK {r['acked_commands']}）",
            f"- 曲线 schema 版本分布: `{json.dumps(r['profile_schema_versions'], ensure_ascii=False)}`",
        ])

    if report.get("input_training"):
        it = report["input_training"]
        lines.extend([
            "",
            "## 4. 输入训练归档摘要",
            "",
            f"- 换向配对数: {it['timing_pairs']} | 间隔(ms): p50={it['delta_ms']['p50']}, p95={it['delta_ms']['p95']}",
        ])

    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Xen 主辅机视频与日志统一时间轴联合分析工具")
    parser.add_argument("--archive-dir", type=Path, required=True, help="辅机 SessionArchive 目录")
    parser.add_argument("--sync-log", type=Path, default=None, help="主机 XenRecorder .sync.jsonl")
    parser.add_argument("--recoil-dir", type=Path, default=None, help="辅机 RecoilBatchArchive 目录")
    parser.add_argument("--input-training-dir", type=Path, default=None, help="辅机 InputTraining 目录")
    parser.add_argument("--output-dir", type=Path, required=True, help="分析报告输出目录")
    parser.add_argument("--start-sec", type=float, default=None, help="可选视频起始时间（秒）")
    parser.add_argument("--end-sec", type=float, default=None, help="可选视频结束时间（秒）")
    args = parser.parse_args()

    sync_info = load_sync_log(args.sync_log) if args.sync_log and args.sync_log.is_file() else None
    anchors = sync_info["anchors"] if sync_info else []
    archive_info = analyze_archive(args.archive_dir, anchors, args.start_sec, args.end_sec)
    recoil_info = analyze_recoil_batches(args.recoil_dir, anchors) if args.recoil_dir and args.recoil_dir.is_dir() else None
    input_info = analyze_input_training(args.input_training_dir) if args.input_training_dir and args.input_training_dir.is_dir() else None

    report = {
        "schema": 1,
        "sync": sync_info,
        "archive": archive_info,
        "recoil": recoil_info,
        "input_training": input_info,
    }

    args.output_dir.mkdir(parents=True, exist_ok=True)
    json_path = args.output_dir / "timeline_report.json"
    md_path = args.output_dir / "timeline_summary.md"
    json_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    md_path.write_text(render_markdown(report), encoding="utf-8")
    print(f"联合分析报告已生成: {json_path} & {md_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
