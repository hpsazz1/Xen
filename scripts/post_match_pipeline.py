#!/usr/bin/env python3
"""实局三档自动化复盘、视频/辅机训练素材归集与分析后自动清理正式复用入口。

遵循 docs/agents/post-match-audit-and-harvest.md：
- --audit        : 一趟快扫辅机 xen.log、cache/runtime/*.csv 与主机 .sync.jsonl（Tier 1 必扫 + Tier 3 零告警快检）
- --harvest      : 同步辅机 cache/datasets 并用现役模型 GPU 抽帧主机 .mkv（正例 + 硬负样本）落盘至 cache/datasets/harvest-<tag>/
- --human-motion : 调用 scripts/fit_human_aim_profile.py 刷新人手轨迹拟合（Tier 2，建议每 5–10 局执行）
- --cleanup      : 清理已分析的主机录像与辅机旧日志/runtime/debug/已同步 datasets（永久保护 harvest-*、human-motion、models、配置）
"""
from __future__ import annotations

import argparse
import collections
import csv
import datetime
import html
import json
import pathlib
import re
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
HOST_REC_DEFAULT = pathlib.Path(r"C:\Users\Administrator\Videos\XenRecorder")
AUX_ROOT_DEFAULT = pathlib.Path(r"\\192.168.3.20\XenLab$\releases\Xen-current")
HARVEST_BASE_DEFAULT = ROOT / "cache" / "datasets"
_CANDIDATE_V9_PT = ROOT / "cache" / "model-training-20261231" / "95K-v11n-0.4.pt"
_CANDIDATE_V8_PT = ROOT / "cache" / "model-training-20261229" / "90K-v11n-0.3.pt"
_LEGACY_V7_PT = ROOT / "cache" / "model-training-20261227" / "runs" / "v7-maxperf-rtx5070ti" / "weights" / "best.pt"
DEFAULT_PT_MODEL = (
    _CANDIDATE_V9_PT
    if _CANDIDATE_V9_PT.is_file()
    else (_CANDIDATE_V8_PT if _CANDIDATE_V8_PT.is_file() else _LEGACY_V7_PT)
)
_CANDIDATE_V9_CS2_TEACHER = ROOT / "cache" / "model-training-20261231" / "95K-v26n-1.1.pt"
_LEGACY_V8_CS2_TEACHER = ROOT / "cache" / "model-training-20261229" / "90K-v26n-1.0.pt"
DEFAULT_CS2_TEACHER = _CANDIDATE_V9_CS2_TEACHER if _CANDIDATE_V9_CS2_TEACHER.is_file() else _LEGACY_V8_CS2_TEACHER
DEFAULT_COCO_TEACHER = ROOT / "cache" / "model-training-20261229" / "yolo26l.pt"


def pct(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    return s[min(len(s) - 1, int(len(s) * q))]


def run_audit(aux_root: pathlib.Path, host_rec: pathlib.Path) -> dict:
    report: dict = {"sessions": [], "runtime_csvs": [], "recorder_sync": [], "warnings_errors": []}

    # 1. Host XenRecorder .sync.jsonl (Tier 3 drop/marker check)
    if host_rec.is_dir():
        for sf in sorted(host_rec.glob("recording-*.sync.jsonl"), key=lambda p: p.stat().st_mtime):
            closed = None
            for line in sf.read_text(encoding="utf-8", errors="replace").splitlines():
                try:
                    d = json.loads(line)
                    if d.get("type") == "closed":
                        closed = d
                except Exception:
                    pass
            if closed:
                report["recorder_sync"].append({
                    "file": sf.name,
                    "markers_matched": closed.get("markers_matched"),
                    "markers_requested": closed.get("markers_requested"),
                    "render_lagged_frames": closed.get("render_lagged_frames"),
                    "encoder_skipped_frames": closed.get("encoder_skipped_frames"),
                    "output_dropped_frames": closed.get("output_dropped_frames"),
                })

    # 2. Aux xen.log single-pass audit
    log_path = aux_root / "logs" / "xen.log"
    if log_path.is_file():
        lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        sessions: list[list[str]] = []
        cur: list[str] = []
        for l in lines:
            if "崩溃诊断已安装" in l and cur:
                sessions.append(cur)
                cur = []
            cur.append(l)
        if cur:
            sessions.append(cur)

        for idx, slines in enumerate(sessions, 1):
            maps: list[str] = []
            ft_rounds = spawns = phase_unk = color_unlocks = giant_heads = 0
            trig_shots = auto_stop_lines = release_hotkey = 0
            g_starts = g_ok = g_fail = g_walk = mov_total = mov_ok = 0
            last_ft_ts = 0.0
            trig_rtts: list[int] = []
            trig_abn = collections.Counter()
            g_starts_ts: dict[tuple[str, str], tuple[float, bool]] = {}
            g_durs: list[float] = []
            g_errs: list[str] = []
            for l in slines:
                m = re.match(r"^\[(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\]\s+\[([^\]]+)\]\s+\[([^\]]+)\]\s+(.*)$", l)
                if not m:
                    continue
                ts_s, lvl, cat, msg = m.groups()
                if lvl in ("warn", "error", "critical"):
                    report["warnings_errors"].append(l)
                if cat == "radar":
                    mm = re.search(r"map=[^ ]*->(de_[a-z0-9_]+)", msg)
                    if mm and (not maps or maps[-1] != mm.group(1)):
                        maps.append(mm.group(1))
                    if "->freezetime" in msg:
                        ts = datetime.datetime.strptime(ts_s, "%Y-%m-%d %H:%M:%S.%f").timestamp()
                        if ts - last_ft_ts > 20:
                            ft_rounds += 1
                            last_ft_ts = ts
                    if "出生号位已确认" in msg:
                        spawns += 1
                    if "phase=live->unknown alive=true" in msg or "phase=freezetime->unknown alive=true" in msg:
                        phase_unk += 1
                    if "自动解除旧自身颜色锁" in msg:
                        color_unlocks += 1
                elif cat == "runtime" and "巨型幻影头框已过滤" in msg:
                    giant_heads += 1
                elif cat == "trigger":
                    if "开火DOWN确认" in msg:
                        trig_shots += 1
                        rm = re.search(r"rtt=(\d+)us", msg)
                        if rm:
                            trig_rtts.append(int(rm.group(1)))
                    elif "共享武器资料" not in msg:
                        rm = re.search(r"扳机原因=([^，]+)", msg)
                        trig_abn[rm.group(1) if rm else msg[:24]] += 1
                elif cat == "auto_stop":
                    auto_stop_lines += 1
                    if "原因=release_hotkey" in msg:
                        release_hotkey += 1
                elif cat == "debug_session":
                    gm = re.search(r"道具手动精对(开始|结束) path=([^ ]+) epoch=(\d+)", msg)
                    if gm:
                        ts = datetime.datetime.strptime(ts_s, "%Y-%m-%d %H:%M:%S.%f").timestamp()
                        kind, path, ep = gm.groups()
                        if kind == "开始":
                            g_starts += 1
                            aw = "auto_walk=true" in msg
                            if aw:
                                g_walk += 1
                            g_starts_ts[(path, ep)] = (ts, aw)
                        else:
                            if "aligned=true" in msg:
                                g_ok += 1
                                if (path, ep) in g_starts_ts:
                                    t0, aw = g_starts_ts.pop((path, ep))
                                    if not aw:
                                        g_durs.append(ts - t0)
                            elif "canceled=false" in msg:
                                g_fail += 1
                                g_errs.append(msg)
                elif cat == "movement" and "身法触发" in msg:
                    mov_total += 1
                    if "accepted=true" in msg:
                        mov_ok += 1

            if maps or trig_shots or g_starts:
                report["sessions"].append({
                    "session": idx,
                    "time_range": f"{slines[0][1:20]}..{slines[-1][1:20]}",
                    "maps": maps,
                    "lines": len(slines),
                    "radar": {"rounds": ft_rounds, "spawns": spawns, "phase_unk": phase_unk, "color_unlocks": color_unlocks},
                    "grenade": {
                        "starts": g_starts, "aligned": g_ok, "failed": g_fail, "auto_walk": g_walk,
                        "no_walk_p50_s": round(pct(g_durs, 0.5), 2), "no_walk_p90_s": round(pct(g_durs, 0.9), 2),
                        "errors": g_errs[:3],
                    },
                    "trigger": {"shots": trig_shots, "rtt_p95_us": int(pct([float(x) for x in trig_rtts], 0.95)), "abnormal": dict(trig_abn)},
                    "auto_stop": {"lines": auto_stop_lines, "release_hotkey": release_hotkey},
                    "movement": {"total": mov_total, "accepted": mov_ok},
                    "giant_phantom_heads": giant_heads,
                })

    # 3. Aux latest runtime CSVs (up to 5, including *-archive/segment-*.csv)
    rt_dir = aux_root / "cache" / "runtime"
    if rt_dir.is_dir():
        rt_candidates = list(rt_dir.glob("*.csv")) + list(rt_dir.glob("*-archive/segment-*.csv"))
        for cf in sorted(rt_candidates, key=lambda p: p.stat().st_mtime, reverse=True)[:5]:
            with cf.open("r", encoding="utf-8", errors="replace", newline="") as f:
                header = None
                for line in f:
                    if not line.startswith("#") and line.strip():
                        header = next(csv.reader([line]))
                        break
                if not header:
                    continue
                idx = {c: i for i, c in enumerate(header)}
                col = lambda r, k: r[idx[k]] if k in idx and idx[k] < len(r) else ""
                total_ms, infer_ms, c2m_ms, dx_vals = [], [], [], []
                rows = recoil_y = recoil_y_nz = 0
                for row in csv.reader(f):
                    if not row or row[0].startswith("#"):
                        continue
                    rows += 1
                    for arr, k in ((total_ms, "total_ms"), (infer_ms, "inference_ms"), (c2m_ms, "capture_to_mouse_protocol_ack_ms")):
                        s = col(row, k)
                        if s:
                            v = float(s)
                            if v > 0:
                                arr.append(v)
                    dx_s = col(row, "aim_command_dx_counts")
                    if dx_s and abs(float(dx_s)) > 0:
                        dx_vals.append(abs(float(dx_s)))
                    owned_s = col(row, "aim_recoil_y_owned") or col(row, "recoil_y_owned")
                    if owned_s.strip().lower() in ("1", "true", "yes"):
                        recoil_y += 1
                        dy_s = col(row, "aim_command_dy_counts")
                        if dy_s and abs(float(dy_s)) > 0:
                            recoil_y_nz += 1
                report["runtime_csvs"].append({
                    "file": cf.name, "rows": rows,
                    "total_p50_ms": round(pct(total_ms, 0.5), 2), "total_p95_ms": round(pct(total_ms, 0.95), 2),
                    "infer_p50_ms": round(pct(infer_ms, 0.5), 2),
                    "c2m_p50_ms": round(pct(c2m_ms, 0.5), 2), "c2m_p95_ms": round(pct(c2m_ms, 0.95), 2),
                    "dx_p95": round(pct(dx_vals, 0.95), 1), "dx_max": round(max(dx_vals) if dx_vals else 0.0, 1),
                    "recoil_y_frames": recoil_y, "recoil_y_nonzero_aim_dy": recoil_y_nz,
                })
        report["recoil_flywheel"] = audit_recoil_flywheel(
            sorted(rt_candidates, key=lambda p: p.stat().st_mtime, reverse=True)[:10],
            aux_root / "logs" / "recoil",
        )
    return report


def audit_recoil_flywheel(
    csv_paths: list[pathlib.Path],
    archive_dir: pathlib.Path | None = None,
    *,
    min_actionable_bursts: int = 30,
    drift_threshold_counts: float = 0.45,
) -> dict:
    """聚合实局压枪期的 Aim 视觉/纠偏残差与压枪批次归档，产出逐发段漂移诊断与 ILC 触发建议。"""
    buckets: dict[str, dict[str, list[float]]] = {
        "shots_1_5": {"dx": [], "dy": [], "err_x": [], "err_y": []},
        "shots_6_10": {"dx": [], "dy": [], "err_x": [], "err_y": []},
        "shots_11_20": {"dx": [], "dy": [], "err_x": [], "err_y": []},
        "shots_21_plus": {"dx": [], "dy": [], "err_x": [], "err_y": []},
    }
    burst_lengths_ms: list[float] = []
    burst_count = 0

    for cf in csv_paths:
        if not cf.is_file():
            continue
        with cf.open("r", encoding="utf-8", errors="replace", newline="") as f:
            header = None
            for line in f:
                if not line.startswith("#") and line.strip():
                    header = next(csv.reader([line]))
                    break
            if not header:
                continue
            idx = {c: i for i, c in enumerate(header)}
            col = lambda r, k: r[idx[k]] if k in idx and idx[k] < len(r) else ""
            in_burst = False
            burst_frames = 0
            burst_ms = 0.0
            for row in csv.reader(f):
                if not row or row[0].startswith("#"):
                    continue
                owned_s = col(row, "aim_recoil_y_owned") or col(row, "recoil_y_owned")
                owned = owned_s.strip().lower() in ("1", "true", "yes")
                if owned:
                    if not in_burst:
                        in_burst = True
                        burst_frames = 0
                        burst_ms = 0.0
                    burst_frames += 1
                    dt_s = col(row, "total_ms")
                    dt = float(dt_s) if dt_s else 4.17
                    if not (0.5 <= dt <= 100.0):
                        dt = 4.17
                    burst_ms += dt
                    approx_shot = int(burst_ms / 100.0) + 1
                    bkey = (
                        "shots_1_5" if approx_shot <= 5 else
                        "shots_6_10" if approx_shot <= 10 else
                        "shots_11_20" if approx_shot <= 20 else
                        "shots_21_plus"
                    )
                    for src_col, dst_key in (
                        ("aim_command_dx_counts", "dx"),
                        ("aim_command_dy_counts", "dy"),
                        ("aim_error_x_px", "err_x"),
                        ("aim_error_y_px", "err_y"),
                    ):
                        sv = col(row, src_col)
                        if sv:
                            try:
                                buckets[bkey][dst_key].append(float(sv))
                            except ValueError:
                                pass
                else:
                    if in_burst and burst_frames >= 8:
                        burst_count += 1
                        burst_lengths_ms.append(round(burst_ms, 1))
                    in_burst = False
            if in_burst and burst_frames >= 8:
                burst_count += 1
                burst_lengths_ms.append(round(burst_ms, 1))

    archive_summary: dict[str, int] = {"files": 0, "late_count": 0, "arbiter_busy": 0}
    weapon_batches: collections.Counter[str] = collections.Counter()
    if archive_dir is not None and archive_dir.is_dir():
        for jf in sorted(archive_dir.glob("*.json"), key=lambda p: p.stat().st_mtime, reverse=True)[:100]:
            archive_summary["files"] += 1
            try:
                doc = json.loads(jf.read_text(encoding="utf-8", errors="replace"))
            except Exception:
                continue
            wid = str((doc.get("weapon_id") or (doc.get("recoil") or {}).get("weapon_id") or "unknown"))
            weapon_batches[wid] += 1
            text = json.dumps(doc)
            archive_summary["late_count"] += text.count('"LATE"')
            archive_summary["arbiter_busy"] += text.count('"ARBITER_LOCK_BUSY"')

    bucket_stats: dict[str, dict] = {}
    actionable: list[str] = []
    for bkey, vals in buckets.items():
        n_dx = len(vals["dx"])
        mean_dx = round(sum(vals["dx"]) / n_dx, 4) if n_dx else 0.0
        mean_dy = round(sum(vals["dy"]) / len(vals["dy"]), 4) if vals["dy"] else 0.0
        mean_ex = round(sum(vals["err_x"]) / len(vals["err_x"]), 3) if vals["err_x"] else 0.0
        mean_ey = round(sum(vals["err_y"]) / len(vals["err_y"]), 3) if vals["err_y"] else 0.0
        bucket_stats[bkey] = {
            "samples": n_dx,
            "mean_aim_dx_counts": mean_dx,
            "mean_aim_dy_counts": mean_dy,
            "mean_aim_err_x_px": mean_ex,
            "mean_aim_err_y_px": mean_ey,
        }
        if burst_count >= min_actionable_bursts and n_dx >= 30:
            if abs(mean_dx) >= drift_threshold_counts:
                direction = "偏左(Aim持续右拉)" if mean_dx > 0 else "偏右(Aim持续左拉)"
                actionable.append(f"{bkey}: X存在持续系统漂移 {mean_dx:+.2f} counts/帧 ({direction})")
            if abs(mean_dy) >= drift_threshold_counts:
                direction = "压枪偏弱(Aim持续下拉)" if mean_dy > 0 else "压枪偏强(Aim持续上抬)"
                actionable.append(f"{bkey}: Y存在持续系统漂移 {mean_dy:+.2f} counts/帧 ({direction})")

    return {
        "effective_bursts": burst_count,
        "burst_duration_p50_ms": round(pct(burst_lengths_ms, 0.5), 1),
        "burst_duration_p90_ms": round(pct(burst_lengths_ms, 0.9), 1),
        "buckets": bucket_stats,
        "archive_summary": archive_summary,
        "archive_weapons": dict(weapon_batches),
        "actionable_drifts": actionable,
        "ilc_retrain_recommended": bool(actionable),
    }


def classify_harvest_frame(
    student_xyxy,
    student_confs,
    student_clss,
    teacher_xyxy=None,
    teacher_confs=None,
    teacher_clss=None,
    teacher_conf: float = 0.50,
) -> tuple[str, list[tuple[float, float, float, float]], list[int]]:
    """根据现役小模型与可选强教师模型（如 YOLO26l/x）的预测结果决定样本归类。

    返回 (decision, boxes_xyxy, classes)：
    - "hard_negative"      : 现役小模型命中几何/单组件硬负特征
    - "teacher_disagree_hn": 小模型高置信判正但强教师未检出人体，分流为高价值分歧硬负
    - "positive"           : 确认正例（有教师时采用教师精确框生成 YOLO 预标注）
    - "skip"               : 忽略
    """
    if len(student_confs) == 0:
        return "skip", [], []

    has_body = any(int(c) in (0, 2) for c in student_clss)
    has_head = any(int(c) in (1, 3) for c in student_clss)
    is_hn = any(
        (int(cl) in (1, 3) and ((x2 - x1) > 144 or (y2 - y1) > 144 or (x2 - x1) * (y2 - y1) > 20480))
        or (int(cl) in (0, 2) and not has_head and float(cf) < 0.70 and ((x2 - x1) > 1.15 * (y2 - y1) or ((y2 - y1) > 134 and (y2 - y1) > 5.0 * (x2 - x1))))
        or (0.28 <= float(cf) <= 0.62 and (not has_body or not has_head))
        for (x1, y1, x2, y2), cf, cl in zip(student_xyxy, student_confs, student_clss)
    )
    if is_hn:
        return "hard_negative", [], []

    if float(max(student_confs)) < 0.72 or not has_body:
        return "skip", [], []

    if teacher_xyxy is not None and teacher_confs is not None and teacher_clss is not None:
        t_boxes: list[tuple[float, float, float, float]] = []
        t_clss: list[int] = []
        for box, cf, cl in zip(teacher_xyxy, teacher_confs, teacher_clss):
            if float(cf) >= teacher_conf:
                t_boxes.append((float(box[0]), float(box[1]), float(box[2]), float(box[3])))
                t_clss.append(int(cl))
        if any(cl in (0, 2) for cl in t_clss):
            return "positive", t_boxes, t_clss
        return "teacher_disagree_hn", [], []

    s_boxes = [(float(b[0]), float(b[1]), float(b[2]), float(b[3])) for b in student_xyxy]
    s_clss = [int(c) for c in student_clss]
    return "positive", s_boxes, s_clss


def _box_iou(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> float:
    ix1, iy1 = max(a[0], b[0]), max(a[1], b[1])
    ix2, iy2 = min(a[2], b[2]), min(a[3], b[3])
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0.0:
        return 0.0
    aa = max(0.0, a[2] - a[0]) * max(0.0, a[3] - a[1])
    ab = max(0.0, b[2] - b[0]) * max(0.0, b[3] - b[1])
    return inter / max(1e-9, aa + ab - inter)


def arbitrate_dual_teacher_sample(
    student_boxes: list[tuple[int, float, float, float, float, float]],
    cs2_teacher_boxes: list[tuple[int, float, float, float, float, float]],
    coco_person_boxes: list[tuple[float, float, float, float, float]],
    min_student_conf: float = 0.25,
    min_cs2_conf: float = 0.45,
    min_coco_conf: float = 0.35,
    disagree_max_conf: float = 0.25,
) -> tuple[str, list[tuple[int, float, float, float, float, float]]]:
    """双强教师交叉仲裁辅机采集帧（含低置信/头皮位边界难例与漏检补盲）：
    返回 (verdict, verified_boxes)：
    - "teacher_disagree_hn": 学生有框但双强教师均判无人 -> 硬负样本（空标签）
    - "clean_positive"     : 双强教师一致背书且全图无悬空弱框/未覆盖人物，输出高精度教师框作为真值标签
    - "drop_ambiguous"     : 单边认可、存在悬空弱框或未覆盖漏标冲突 -> 丢弃
    """
    max_cs2 = max((b[5] for b in cs2_teacher_boxes), default=0.0)
    max_coco = max((b[4] for b in coco_person_boxes), default=0.0)
    if student_boxes and max_cs2 < disagree_max_conf and max_coco < disagree_max_conf:
        return "teacher_disagree_hn", []

    # 存在介于 [disagree_max_conf, min_cs2_conf) 的半信半疑 CS2 教师弱框时保守丢弃，避免漏标污染
    if any(disagree_max_conf <= b[5] < min_cs2_conf for b in cs2_teacher_boxes):
        return "drop_ambiguous", []

    cs2_strong = [b for b in cs2_teacher_boxes if b[5] >= min_cs2_conf]
    if not cs2_strong:
        return "drop_ambiguous", []

    # 1) 验证每个 CS2 强教师框均得到跨模型交叉确认
    cs2_bodies = [b for b in cs2_strong if b[0] in (0, 2)]
    for tcid, tx1, ty1, tx2, ty2, tcf in cs2_strong:
        if tcid in (0, 2):
            coco_ok = any(
                cf >= min_coco_conf and _box_iou((tx1, ty1, tx2, ty2), (cx1, cy1, cx2, cy2)) >= 0.30
                for cx1, cy1, cx2, cy2, cf in coco_person_boxes
            )
            if not coco_ok:
                return "drop_ambiguous", []
        elif tcid in (1, 3):
            want_body_cid = 0 if tcid == 1 else 2
            hx, hy = (tx1 + tx2) * 0.5, (ty1 + ty2) * 0.5
            assoc_body = any(
                bcid == want_body_cid
                and bx1 <= hx <= bx2
                and (by1 - 0.10 * (by2 - by1)) <= hy <= (by1 + 0.50 * (by2 - by1))
                for bcid, bx1, by1, bx2, by2, _ in cs2_bodies
            )
            coco_head_ok = any(
                cf >= min_coco_conf
                and (
                    _box_iou((tx1, ty1, tx2, ty2), (cx1, cy1, cx2, cy2)) >= 0.15
                    or (cx1 <= hx <= cx2 and cy1 <= hy <= cy2)
                )
                for cx1, cy1, cx2, cy2, cf in coco_person_boxes
            )
            student_head_ok = tcf >= 0.52 and any(
                scid == tcid and scf >= min_student_conf and _box_iou((sx1, sy1, sx2, sy2), (tx1, ty1, tx2, ty2)) >= 0.40
                for scid, sx1, sy1, sx2, sy2, scf in student_boxes
            )
            if not (assoc_body or coco_head_ok or student_head_ok):
                return "drop_ambiguous", []
        else:
            return "drop_ambiguous", []

    # 2) 防止画面中存在 COCO 高置信人物但 CS2 强教师完全漏检（避免把漏标图带入训练集）
    for cx1, cy1, cx2, cy2, cf in coco_person_boxes:
        if cf < 0.55:
            continue
        covered = any(
            _box_iou((tx1, ty1, tx2, ty2), (cx1, cy1, cx2, cy2)) >= 0.25
            or (cx1 <= (tx1 + tx2) * 0.5 <= cx2 and cy1 <= (ty1 + ty2) * 0.5 <= cy2)
            for _, tx1, ty1, tx2, ty2, _ in cs2_strong
        )
        if not covered:
            return "drop_ambiguous", []

    # 3) 学生预测框核对：允许学生低置信（如 <0.58 半间隔难例）、漏检头框或 0 框探索漏检，
    #    但若学生报出了与 CS2 强教师冲突的异类框或未匹配背景误报框，则作为歧义帧丢弃。
    for scid, sx1, sy1, sx2, sy2, scf in student_boxes:
        if scf < min_student_conf:
            continue
        matched = any(
            tcid == scid and _box_iou((sx1, sy1, sx2, sy2), (tx1, ty1, tx2, ty2)) >= 0.40
            for tcid, tx1, ty1, tx2, ty2, _ in cs2_strong
        )
        if not matched:
            return "drop_ambiguous", []

    return "clean_positive", cs2_strong


def classify_dual_teacher_sample(
    student_boxes: list[tuple[int, float, float, float, float, float]],
    cs2_teacher_boxes: list[tuple[int, float, float, float, float, float]],
    coco_person_boxes: list[tuple[float, float, float, float, float]],
    min_student_conf: float = 0.25,
    min_cs2_conf: float = 0.45,
    min_coco_conf: float = 0.35,
    disagree_max_conf: float = 0.25,
) -> str:
    verdict, _ = arbitrate_dual_teacher_sample(
        student_boxes,
        cs2_teacher_boxes,
        coco_person_boxes,
        min_student_conf=min_student_conf,
        min_cs2_conf=min_cs2_conf,
        min_coco_conf=min_coco_conf,
        disagree_max_conf=disagree_max_conf,
    )
    return verdict


def run_harvest(aux_root: pathlib.Path, host_rec: pathlib.Path, out_root: pathlib.Path,
                pt_model: pathlib.Path, step_s: float, dry_run: bool,
                teacher_model: pathlib.Path | None = None, teacher_conf: float = 0.50,
                cs2_teacher_model: pathlib.Path | None = None,
                coco_teacher_model: pathlib.Path | None = None) -> dict:
    aux_ds = aux_root / "cache" / "datasets"
    videos = sorted(host_rec.glob("recording-*.mkv"), key=lambda p: p.stat().st_mtime) if host_rec.is_dir() else []
    aux_folders = [d for d in sorted(aux_ds.iterdir(), key=lambda p: p.stat().st_mtime) if d.is_dir()] if aux_ds.is_dir() else []
    dual_enabled = bool(
        cs2_teacher_model and coco_teacher_model
        and cs2_teacher_model.is_file() and coco_teacher_model.is_file()
    )

    if dry_run:
        return {
            "dry_run": True,
            "out_root": str(out_root),
            "teacher_model": str(teacher_model) if teacher_model else None,
            "teacher_conf": teacher_conf,
            "dual_teacher_enabled": dual_enabled,
            "cs2_teacher_model": str(cs2_teacher_model) if cs2_teacher_model else None,
            "coco_teacher_model": str(coco_teacher_model) if coco_teacher_model else None,
            "aux_folders": [d.name for d in aux_folders],
            "videos": [v.name for v in videos],
        }

    import cv2
    import torch
    from ultralytics import YOLO

    pos_dir = out_root / "video_positives"
    hn_dir = out_root / "video_hard_negatives"
    aux_dir = out_root / "aux_collected"
    for d in (pos_dir, hn_dir, aux_dir):
        d.mkdir(parents=True, exist_ok=True)

    aux_copied = 0
    synced_folders: list[str] = []
    for src in aux_folders:
        imgs = [f for f in src.rglob("*") if f.is_file() and f.suffix.lower() in (".jpg", ".png", ".jpeg", ".json", ".txt")]
        if not imgs:
            continue
        dst = aux_dir / src.name
        dst.mkdir(parents=True, exist_ok=True)
        for f in imgs:
            target = dst / f.name
            if not target.exists():
                shutil.copy2(f, target)
            if f.suffix.lower() in (".jpg", ".png", ".jpeg"):
                aux_copied += 1
        synced_folders.append(src.name)

    device = "cuda:0" if torch.cuda.is_available() else "cpu"
    model = YOLO(str(pt_model))
    teacher = YOLO(str(teacher_model)) if teacher_model is not None else None
    pos_count = hn_count = disagree_hn_count = total_scanned = 0
    matches_meta: dict = {}

    for idx, mkv in enumerate(videos, 1):
        tag = f"M{idx}_{mkv.stem[-12:]}"
        cap = cv2.VideoCapture(str(mkv))
        fps = cap.get(cv2.CAP_PROP_FPS) or 240.0
        dur_s = (cap.get(cv2.CAP_PROP_FRAME_COUNT) or 0) / fps
        m_pos = m_hn = m_disagree = m_scan = 0
        t = 30.0
        crops, times = [], []
        while t < dur_s - 10.0:
            cap.set(cv2.CAP_PROP_POS_MSEC, t * 1000.0)
            ok, frame = cap.read()
            if not ok:
                t += step_s
                continue
            H, W = frame.shape[:2]
            crops.append(frame[H // 2 - 160 : H // 2 + 160, W // 2 - 160 : W // 2 + 160])
            times.append(t)
            m_scan += 1
            if len(crops) >= 32:
                results = model.predict(crops, imgsz=320, conf=0.25, iou=0.45, device=device, verbose=False)
                pending_pos: list[tuple[int, object, float, list, list, list]] = []
                for bi, (crop_i, ts_i, res) in enumerate(zip(crops, times, results)):
                    if res.boxes is None or len(res.boxes) == 0:
                        continue
                    xyxy = res.boxes.xyxy.cpu().numpy()
                    confs = res.boxes.conf.cpu().numpy()
                    clss = res.boxes.cls.cpu().numpy().astype(int)
                    decision, boxes, out_clss = classify_harvest_frame(xyxy, confs, clss)
                    if decision == "hard_negative" and m_hn < 120:
                        cv2.imwrite(str(hn_dir / f"{tag}_{int(ts_i):04d}s_hn.jpg"), crop_i, [int(cv2.IMWRITE_JPEG_QUALITY), 95])
                        m_hn += 1
                        hn_count += 1
                    elif decision == "positive" and m_pos < 120:
                        if teacher is not None:
                            pending_pos.append((bi, crop_i, ts_i, xyxy, confs, clss))
                        else:
                            fn = f"{tag}_{int(ts_i):04d}s_pos.jpg"
                            cv2.imwrite(str(pos_dir / fn), crop_i, [int(cv2.IMWRITE_JPEG_QUALITY), 95])
                            lbl = [f"{cl} {(x1+x2)/640.0:.6f} {(y1+y2)/640.0:.6f} {(x2-x1)/320.0:.6f} {(y2-y1)/320.0:.6f}" for (x1, y1, x2, y2), cl in zip(boxes, out_clss)]
                            (pos_dir / fn.replace(".jpg", ".txt")).write_text("\n".join(lbl) + "\n", encoding="utf-8")
                            m_pos += 1
                            pos_count += 1
                if teacher is not None and pending_pos:
                    t_crops = [item[1] for item in pending_pos]
                    t_results = teacher.predict(t_crops, imgsz=320, conf=teacher_conf, iou=0.45, device=device, verbose=False)
                    for (_, crop_i, ts_i, s_xyxy, s_confs, s_clss), t_res in zip(pending_pos, t_results):
                        if t_res.boxes is not None and len(t_res.boxes) > 0:
                            t_xyxy = t_res.boxes.xyxy.cpu().numpy()
                            t_confs = t_res.boxes.conf.cpu().numpy()
                            t_clss = t_res.boxes.cls.cpu().numpy().astype(int)
                        else:
                            t_xyxy, t_confs, t_clss = [], [], []
                        decision, boxes, out_clss = classify_harvest_frame(
                            s_xyxy, s_confs, s_clss, t_xyxy, t_confs, t_clss, teacher_conf=teacher_conf
                        )
                        if decision == "positive" and m_pos < 120:
                            fn = f"{tag}_{int(ts_i):04d}s_pos.jpg"
                            cv2.imwrite(str(pos_dir / fn), crop_i, [int(cv2.IMWRITE_JPEG_QUALITY), 95])
                            lbl = [f"{cl} {(x1+x2)/640.0:.6f} {(y1+y2)/640.0:.6f} {(x2-x1)/320.0:.6f} {(y2-y1)/320.0:.6f}" for (x1, y1, x2, y2), cl in zip(boxes, out_clss)]
                            (pos_dir / fn.replace(".jpg", ".txt")).write_text("\n".join(lbl) + "\n", encoding="utf-8")
                            m_pos += 1
                            pos_count += 1
                        elif decision == "teacher_disagree_hn" and m_hn < 120:
                            cv2.imwrite(str(hn_dir / f"{tag}_{int(ts_i):04d}s_disagree_hn.jpg"), crop_i, [int(cv2.IMWRITE_JPEG_QUALITY), 95])
                            m_hn += 1
                            m_disagree += 1
                            hn_count += 1
                            disagree_hn_count += 1
                crops.clear()
                times.clear()
            t += step_s
        cap.release()
        total_scanned += m_scan
        matches_meta[mkv.name] = {
            "duration_s": round(dur_s, 1),
            "scanned": m_scan,
            "positives": m_pos,
            "hard_negatives": m_hn,
            "teacher_disagreed_hard_negatives": m_disagree,
        }

    # 辅机实时采集样本自动双强教师交叉清洗分流（主机 RTX GPU 批量执行，零影响辅机 240Hz 热路径）
    dual_stats = {"clean_positives": 0, "teacher_disagreed_hn": 0, "dropped_ambiguous": 0}
    if dual_enabled and synced_folders:
        clean_pos_dir = out_root / "clean_positives"
        disagree_dir = out_root / "teacher_disagreed_hn"
        clean_pos_dir.mkdir(parents=True, exist_ok=True)
        disagree_dir.mkdir(parents=True, exist_ok=True)
        t_cs2 = YOLO(str(cs2_teacher_model))
        t_coco = YOLO(str(coco_teacher_model))
        aux_cands: list[dict] = []
        for sname in synced_folders:
            sdir = aux_dir / sname
            for jf in sorted(sdir.glob("*.json")):
                if jf.name == "session.json":
                    continue
                try:
                    obj = json.loads(jf.read_text(encoding="utf-8", errors="replace"))
                except Exception:
                    continue
                dets = obj.get("detections", [])
                if not isinstance(dets, list):
                    continue
                img_path = None
                for ext in (".png", ".jpg", ".jpeg"):
                    cand = sdir / f"{jf.stem}{ext}"
                    if cand.is_file():
                        img_path = cand
                        break
                if img_path is None:
                    continue
                w_img = float(obj.get("width", 320) or 320)
                h_img = float(obj.get("height", 320) or 320)
                s_boxes = [
                    (int(d["class_id"]), float(d["x1"]), float(d["y1"]), float(d["x2"]), float(d["y2"]), float(d.get("confidence", 0)))
                    for d in dets
                    if isinstance(d, dict) and 0 <= int(d.get("class_id", -1)) <= 3 and float(d["x2"]) > float(d["x1"]) and float(d["y2"]) > float(d["y1"])
                ]
                # 同时纳入有框样本与 0 框探索/新颖帧，由双强教师统一捞回学生完全漏检真敌
                aux_cands.append({"path": img_path, "stem": f"{sname}_{jf.stem}", "w": w_img, "h": h_img, "s_boxes": s_boxes})
        for bi in range(0, len(aux_cands), 64):
            batch = aux_cands[bi:bi + 64]
            paths = [str(c["path"]) for c in batch]
            r_cs2_list = t_cs2.predict(paths, imgsz=320, conf=0.20, iou=0.45, device=device, verbose=False)
            r_coco_list = t_coco.predict(paths, imgsz=320, conf=0.20, iou=0.45, classes=[0], device=device, verbose=False)
            for cand, r_cs2, r_coco in zip(batch, r_cs2_list, r_coco_list):
                cs2_b = [
                    (int(cl), float(x1), float(y1), float(x2), float(y2), float(cf))
                    for (x1, y1, x2, y2), cf, cl in zip(
                        r_cs2.boxes.xyxy.cpu().numpy(),
                        r_cs2.boxes.conf.cpu().numpy(),
                        r_cs2.boxes.cls.cpu().numpy().astype(int),
                    )
                ] if (r_cs2.boxes is not None and len(r_cs2.boxes) > 0) else []
                coco_b = [
                    (float(x1), float(y1), float(x2), float(y2), float(cf))
                    for (x1, y1, x2, y2), cf in zip(
                        r_coco.boxes.xyxy.cpu().numpy(),
                        r_coco.boxes.conf.cpu().numpy(),
                    )
                ] if (r_coco.boxes is not None and len(r_coco.boxes) > 0) else []
                verdict, verified_boxes = arbitrate_dual_teacher_sample(cand["s_boxes"], cs2_b, coco_b)
                if verdict == "clean_positive" and verified_boxes:
                    dst_img = clean_pos_dir / f"{cand['stem']}{cand['path'].suffix}"
                    shutil.copy2(cand["path"], dst_img)
                    w_img, h_img = cand["w"], cand["h"]
                    lbl = [
                        f"{cid} {max(0.0, min(1.0, (x1+x2)*0.5/w_img)):.6f} {max(0.0, min(1.0, (y1+y2)*0.5/h_img)):.6f} "
                        f"{max(1e-4, min(1.0, (x2-x1)/w_img)):.6f} {max(1e-4, min(1.0, (y2-y1)/h_img)):.6f}"
                        for cid, x1, y1, x2, y2, _ in verified_boxes
                    ]
                    (clean_pos_dir / f"{cand['stem']}.txt").write_text("\n".join(lbl) + "\n", encoding="utf-8")
                    dual_stats["clean_positives"] += 1
                elif verdict == "teacher_disagree_hn":
                    shutil.copy2(cand["path"], disagree_dir / f"{cand['stem']}{cand['path'].suffix}")
                    (disagree_dir / f"{cand['stem']}.txt").write_text("", encoding="utf-8")
                    dual_stats["teacher_disagreed_hn"] += 1
                else:
                    dual_stats["dropped_ambiguous"] += 1

    manifest = {
        "created_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "model": str(pt_model),
        "teacher_model": str(teacher_model) if teacher_model else None,
        "teacher_conf": teacher_conf if teacher_model else None,
        "dual_teacher_enabled": dual_enabled,
        "cs2_teacher_model": str(cs2_teacher_model) if dual_enabled else None,
        "coco_teacher_model": str(coco_teacher_model) if dual_enabled else None,
        "synced_aux_folders": synced_folders,
        "matches": matches_meta,
        "totals": {
            "aux_images": aux_copied,
            "video_scanned": total_scanned,
            "video_positives": pos_count,
            "video_hard_negatives": hn_count,
            "teacher_disagreed_hard_negatives": disagree_hn_count,
            "dual_teacher_clean_positives": dual_stats["clean_positives"],
            "dual_teacher_disagreed_hn": dual_stats["teacher_disagreed_hn"],
            "dual_teacher_dropped_ambiguous": dual_stats["dropped_ambiguous"],
        },
    }
    (out_root / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return manifest


def run_cleanup(
    aux_root: pathlib.Path,
    host_rec: pathlib.Path,
    harvest_root: pathlib.Path | None,
    dry_run: bool,
    harvest_base: pathlib.Path | None = HARVEST_BASE_DEFAULT,
) -> dict:
    freed_host = freed_aux = 0
    if host_rec.is_dir():
        for f in host_rec.iterdir():
            if f.is_file() and re.match(r"^(recording-.*\.(mkv|sync\.jsonl)|recorder-.*\.log)$", f.name):
                freed_host += f.stat().st_size
                if not dry_run:
                    f.unlink(missing_ok=True)

    def remove_path(p: pathlib.Path) -> int:
        if not p.exists():
            return 0
        sz = sum(f.stat().st_size for f in p.rglob("*") if f.is_file()) if p.is_dir() else p.stat().st_size
        if dry_run:
            return sz
        try:
            if p.is_dir():
                shutil.rmtree(p, ignore_errors=True)
            else:
                p.unlink(missing_ok=True)
        except Exception:
            pass
        return sz if not p.exists() else 0

    for sub in ("cache/runtime", "cache/debug"):
        d = aux_root / sub
        if d.is_dir():
            for item in list(d.iterdir()):
                freed_aux += remove_path(item)
    for f in (aux_root / "logs").glob("xen.*.log") if (aux_root / "logs").is_dir() else []:
        freed_aux += remove_path(f)

    # 汇总本轮及历史 harvest-*/aux_collected/ 中已完整落盘（非空）的会话目录，
    # 即使 --cleanup 与 --harvest 分开执行也会清理辅机对应已同步目录，避免下次归集重复拷贝历史目录。
    synced_names: set[str] = set()
    aux_collected_roots: list[pathlib.Path] = []
    if harvest_root and (harvest_root / "aux_collected").is_dir():
        aux_collected_roots.append(harvest_root / "aux_collected")
    if harvest_base and harvest_base.is_dir():
        for hdir in sorted(harvest_base.glob("harvest-*")):
            ac = hdir / "aux_collected"
            if ac.is_dir() and ac not in aux_collected_roots:
                aux_collected_roots.append(ac)
    for ac_root in aux_collected_roots:
        for synced in ac_root.iterdir():
            if synced.is_dir() and any(synced.iterdir()):
                synced_names.add(synced.name)

    removed_synced = 0
    aux_ds_root = aux_root / "cache" / "datasets"
    if aux_ds_root.is_dir():
        for name in sorted(synced_names):
            target = aux_ds_root / name
            if target.is_dir():
                before_exists = target.exists()
                freed_aux += remove_path(target)
                if before_exists and (dry_run or not target.exists()):
                    removed_synced += 1

    return {
        "dry_run": dry_run,
        "freed_host_gb": round(freed_host / (1 << 30), 2),
        "freed_aux_gb": round(freed_aux / (1 << 30), 2),
        "removed_synced_aux_datasets": removed_synced,
    }


def _md_inline_code(val: object, escape_pipe: bool = False) -> str:
    if isinstance(val, (dict, list)):
        text = json.dumps(val, ensure_ascii=False)
    else:
        text = str(val)
    text = text.replace("\r", " ").replace("\n", " ")
    if escape_pipe:
        text = text.replace("|", "\\|")
    max_ticks = max((len(m.group(0)) for m in re.finditer(r"`+", text)), default=0)
    fence = "`" * (max_ticks + 1)
    if text.startswith("`") or text.endswith("`"):
        text = f" {text} "
    return f"{fence}{text}{fence}"


def render_markdown_report(summary: dict, tag: str = "") -> str:
    title = f"Xen 实局综合战报{f' · {tag}' if tag else ''}"
    lines = [f"# {title}", ""]
    audit = summary.get("audit")
    if isinstance(audit, dict):
        lines.extend(["## 1. 审计总览与告警", ""])
        for k in sorted(audit.keys()):
            if k == "recoil_flywheel":
                continue
            lines.append(f"- **{k}**：{_md_inline_code(audit[k])}")
        rf = audit.get("recoil_flywheel")
        if isinstance(rf, dict) and rf:
            lines.extend(["", "### 压枪漂移飞轮", "", "| 武器 | 统计摘要 |", "|---|---|"])
            for wk, wv in sorted(rf.items()):
                lines.append(f"| {_md_inline_code(wk, escape_pipe=True)} | {_md_inline_code(wv, escape_pipe=True)} |")
        lines.append("")
    harvest = summary.get("harvest")
    if isinstance(harvest, dict):
        lines.extend(["## 2. 双强教师素材归集", ""])
        for k, v in sorted(harvest.items()):
            lines.append(f"- **{k}**：{_md_inline_code(v)}")
        lines.append("")
    hm = summary.get("human_motion")
    if isinstance(hm, dict):
        lines.extend(["## 3. 人手运动学画像摘要", ""])
        for k, v in sorted(hm.items()):
            lines.append(f"- **{k}**：{_md_inline_code(v)}")
        lines.append("")
    cleanup = summary.get("cleanup")
    if isinstance(cleanup, dict):
        cleanup_labels = {
            "freed_host_gb": "主机释放 (GB)",
            "freed_aux_gb": "辅机释放 (GB)",
            "removed_synced_aux_datasets": "移除已同步辅机数据集",
            "dry_run": "预演模式",
        }
        lines.extend(["## 4. 清理与空间释放", ""])
        for k in ("freed_host_gb", "freed_aux_gb", "removed_synced_aux_datasets", "dry_run"):
            lines.append(f"- **{cleanup_labels[k]}**：{_md_inline_code(cleanup.get(k, False if k == 'dry_run' else 0))}")
        for k in sorted(cleanup.keys()):
            if k not in cleanup_labels:
                lines.append(f"- **{k}**：{_md_inline_code(cleanup[k])}")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def render_html_report(summary: dict, tag: str = "") -> str:
    esc = html.escape
    title = f"Xen 实局综合战报{f' · {tag}' if tag else ''}"
    sections: list[str] = []

    def kv_table(mapping: dict) -> str:
        rows = []
        for k, v in sorted(mapping.items()):
            vs = json.dumps(v, ensure_ascii=False) if isinstance(v, (dict, list)) else str(v)
            rows.append(f"<tr><th>{esc(str(k))}</th><td><code>{esc(vs)}</code></td></tr>")
        return "<table>" + "".join(rows) + "</table>"

    audit = summary.get("audit")
    if isinstance(audit, dict):
        flat = {k: v for k, v in audit.items() if k != "recoil_flywheel"}
        body = kv_table(flat)
        rf = audit.get("recoil_flywheel")
        if isinstance(rf, dict) and rf:
            body += "<h3>压枪漂移飞轮</h3>" + kv_table(rf)
        sections.append(f"<section><h2>1. 审计总览与告警</h2>{body}</section>")
    harvest = summary.get("harvest")
    if isinstance(harvest, dict):
        sections.append(f"<section><h2>2. 双强教师素材归集</h2>{kv_table(harvest)}</section>")
    hm = summary.get("human_motion")
    if isinstance(hm, dict):
        sections.append(f"<section><h2>3. 人手运动学画像摘要</h2>{kv_table(hm)}</section>")
    cleanup = summary.get("cleanup")
    if isinstance(cleanup, dict):
        sections.append(f"<section><h2>4. 清理与空间释放</h2>{kv_table(cleanup)}</section>")

    content = "\n".join(sections) if sections else "<section><p>暂无模块数据。</p></section>"
    return (
        "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        f"<title>{esc(title)}</title>"
        "<style>body{font-family:'Segoe UI','Microsoft YaHei UI',sans-serif;background:#14171c;color:#e6edf3;margin:24px;line-height:1.5}"
        "h1{font-size:20px;margin:0 0 16px}h2{font-size:15px;color:#8cc8ff;margin:0 0 10px}h3{font-size:13px;color:#c9d1d9;margin:12px 0 6px}"
        "section{background:#1c2129;border:1px solid #2e3642;border-radius:8px;padding:14px 16px;margin-bottom:14px}"
        "table{width:100%;border-collapse:collapse;font-size:12px}th,td{border-top:1px solid #2b323d;padding:6px 8px;text-align:left;vertical-align:top}"
        "th{width:260px;color:#9fb0c3}code{color:#e6edf3;word-break:break-all}</style></head><body>"
        f"<h1>{esc(title)}</h1>{content}</body></html>\n"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Xen 实局三档复盘、训练素材归集与自动清理工具")
    ap.add_argument("--audit", action="store_true", help="执行 Tier 1 必扫 + Tier 3 零告警快检")
    ap.add_argument("--harvest", action="store_true", help="同步辅机 datasets 并对主机录像 GPU 抽帧归集")
    ap.add_argument("--human-motion", action="store_true", help="执行 Tier 2 人手轨迹运动学拟合")
    ap.add_argument("--cleanup", action="store_true", help="清理已分析的主机录像与辅机旧日志/runtime/debug/已同步 datasets")
    ap.add_argument("--tag", default=time.strftime("%Y%m%d-%H%M"), help="harvest-<tag> 输出目录后缀")
    ap.add_argument("--step-sec", type=float, default=5.0, help="录像抽帧间隔秒数（默认 5.0）")
    ap.add_argument("--model", type=pathlib.Path, default=DEFAULT_PT_MODEL, help="录像抽帧使用的现役轻量 YOLO .pt 权重")
    ap.add_argument("--teacher-model", type=pathlib.Path, default=None, help="可选强教师模型 .pt 权重（如 YOLO26l/x），用于视频正例二次复核")
    ap.add_argument("--teacher-conf", type=float, default=0.50, help="强教师模型二次复核置信度门槛（默认 0.50）")
    ap.add_argument("--cs2-teacher", type=pathlib.Path, default=DEFAULT_CS2_TEACHER, help="双强教师之跨架构 CS2 4 类模型 .pt（默认 95K-v26n-1.1.pt）")
    ap.add_argument("--coco-teacher", type=pathlib.Path, default=DEFAULT_COCO_TEACHER, help="双强教师之通用大视觉 COCO 模型 .pt（默认 yolo26l.pt）")
    ap.add_argument("--no-dual-teacher", action="store_true", help="显式关闭辅机素材双强教师自动清洗分流")
    ap.add_argument("--aux-root", type=pathlib.Path, default=AUX_ROOT_DEFAULT)
    ap.add_argument("--host-rec", type=pathlib.Path, default=HOST_REC_DEFAULT)
    ap.add_argument("--report-md", type=pathlib.Path, default=None, help="可选：输出综合战报 Markdown 路径")
    ap.add_argument("--report-html", type=pathlib.Path, default=None, help="可选：输出单文件综合战报 HTML 路径")
    ap.add_argument("--dry-run", action="store_true", help="仅预演，不写盘不删除")
    args = ap.parse_args()

    if not any((args.audit, args.harvest, args.human_motion, args.cleanup)):
        ap.print_help()
        return 0

    out: dict = {}
    harvest_dir = HARVEST_BASE_DEFAULT / f"harvest-{args.tag}"
    if args.audit:
        out["audit"] = run_audit(args.aux_root, args.host_rec)
    if args.harvest:
        out["harvest"] = run_harvest(
            args.aux_root,
            args.host_rec,
            harvest_dir,
            args.model,
            args.step_sec,
            args.dry_run,
            teacher_model=args.teacher_model,
            teacher_conf=args.teacher_conf,
            cs2_teacher_model=None if args.no_dual_teacher else args.cs2_teacher,
            coco_teacher_model=None if args.no_dual_teacher else args.coco_teacher,
        )
    if args.human_motion:
        hm_cmd = [
            sys.executable,
            "-I",
            "-B",
            str(ROOT / "scripts" / "fit_human_aim_profile.py"),
            "--input-dir",
            str(args.aux_root / "cache" / "human-motion"),
            "--config",
            str(args.aux_root / "config.ini"),
        ]
        rt_dir = args.aux_root / "cache" / "runtime"
        if rt_dir.exists():
            hm_cmd.extend(["--telemetry-csv", str(rt_dir)])
        if args.dry_run:
            hm_cmd.append("--dry-run")
        res = subprocess.run(hm_cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", check=False)
        out["human_motion"] = json.loads(res.stdout) if res.returncode == 0 and res.stdout.strip().startswith("{") else {"exit": res.returncode, "stderr": res.stderr.strip()}
    if args.cleanup:
        out["cleanup"] = run_cleanup(
            args.aux_root,
            args.host_rec,
            harvest_dir if (args.harvest or harvest_dir.is_dir()) else None,
            args.dry_run,
            harvest_base=HARVEST_BASE_DEFAULT,
        )

    if args.report_md:
        args.report_md.parent.mkdir(parents=True, exist_ok=True)
        args.report_md.write_text(render_markdown_report(out, tag=args.tag), encoding="utf-8")
    if args.report_html:
        args.report_html.parent.mkdir(parents=True, exist_ok=True)
        args.report_html.write_text(render_html_report(out, tag=args.tag), encoding="utf-8")

    print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
