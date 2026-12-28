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
DEFAULT_PT_MODEL = ROOT / "cache" / "model-training-20261227" / "runs" / "v7-maxperf-rtx5070ti" / "weights" / "best.pt"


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

    # 3. Aux latest runtime CSVs (up to 5)
    rt_dir = aux_root / "cache" / "runtime"
    if rt_dir.is_dir():
        for cf in sorted(rt_dir.glob("*.csv"), key=lambda p: p.stat().st_mtime, reverse=True)[:5]:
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
                    if col(row, "recoil_y_owned") in ("1", "true"):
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
    return report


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


def run_harvest(aux_root: pathlib.Path, host_rec: pathlib.Path, out_root: pathlib.Path,
                pt_model: pathlib.Path, step_s: float, dry_run: bool,
                teacher_model: pathlib.Path | None = None, teacher_conf: float = 0.50) -> dict:
    aux_ds = aux_root / "cache" / "datasets"
    videos = sorted(host_rec.glob("recording-*.mkv"), key=lambda p: p.stat().st_mtime) if host_rec.is_dir() else []
    aux_folders = [d for d in sorted(aux_ds.iterdir(), key=lambda p: p.stat().st_mtime) if d.is_dir()] if aux_ds.is_dir() else []

    if dry_run:
        return {
            "dry_run": True,
            "out_root": str(out_root),
            "teacher_model": str(teacher_model) if teacher_model else None,
            "teacher_conf": teacher_conf,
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

    manifest = {
        "created_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "model": str(pt_model),
        "teacher_model": str(teacher_model) if teacher_model else None,
        "teacher_conf": teacher_conf if teacher_model else None,
        "synced_aux_folders": synced_folders,
        "matches": matches_meta,
        "totals": {
            "aux_images": aux_copied,
            "video_scanned": total_scanned,
            "video_positives": pos_count,
            "video_hard_negatives": hn_count,
            "teacher_disagreed_hard_negatives": disagree_hn_count,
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Xen 实局三档复盘、训练素材归集与自动清理工具")
    ap.add_argument("--audit", action="store_true", help="执行 Tier 1 必扫 + Tier 3 零告警快检")
    ap.add_argument("--harvest", action="store_true", help="同步辅机 datasets 并对主机录像 GPU 抽帧归集")
    ap.add_argument("--human-motion", action="store_true", help="执行 Tier 2 人手轨迹运动学拟合")
    ap.add_argument("--cleanup", action="store_true", help="清理已分析的主机录像与辅机旧日志/runtime/debug/已同步 datasets")
    ap.add_argument("--tag", default=time.strftime("%Y%m%d-%H%M"), help="harvest-<tag> 输出目录后缀")
    ap.add_argument("--step-sec", type=float, default=5.0, help="录像抽帧间隔秒数（默认 5.0）")
    ap.add_argument("--model", type=pathlib.Path, default=DEFAULT_PT_MODEL, help="录像抽帧使用的现役轻量 YOLO .pt 权重")
    ap.add_argument("--teacher-model", type=pathlib.Path, default=None, help="可选强教师模型 .pt 权重（如 YOLO26l/x），用于正例二次复核与分歧硬负挖掘")
    ap.add_argument("--teacher-conf", type=float, default=0.50, help="强教师模型二次复核置信度门槛（默认 0.50）")
    ap.add_argument("--aux-root", type=pathlib.Path, default=AUX_ROOT_DEFAULT)
    ap.add_argument("--host-rec", type=pathlib.Path, default=HOST_REC_DEFAULT)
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
        )
    if args.human_motion:
        res = subprocess.run([sys.executable, "-I", "-B", str(ROOT / "scripts" / "fit_human_aim_profile.py")],
                             capture_output=True, text=True, encoding="utf-8", errors="replace", check=False)
        out["human_motion"] = json.loads(res.stdout) if res.returncode == 0 and res.stdout.strip().startswith("{") else {"exit": res.returncode, "stderr": res.stderr.strip()}
    if args.cleanup:
        out["cleanup"] = run_cleanup(
            args.aux_root,
            args.host_rec,
            harvest_dir if (args.harvest or harvest_dir.is_dir()) else None,
            args.dry_run,
            harvest_base=HARVEST_BASE_DEFAULT,
        )

    print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
