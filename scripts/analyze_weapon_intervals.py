#!/usr/bin/env python3
"""离线分析单组射击视频与 KMBOX 命令日志，提取真实发弹时刻、弹着点坐标与间隔统计。

特点：
1. 固定中心墙面 ROI + 累积膨胀去重掩码提取 sv_showimpacts 2 红色方块新弹孔，避免边缘背景误检与静止方块重复计数；
2. 结合 sv_infinite_ammo 2 下右下角弹药数字 ROI 稳态跃迁与准星视角跳变，按 KMBOX 点击相对时间窗对齐，精准判定每一发是否真实击发（防重叠弹孔漏检与连发余震误检）。
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
from pathlib import Path

import cv2
import numpy as np


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def load_sync_pts_ms(video_path: Path) -> list[float] | None:
    """尝试读取 XenRecorder 生成的同名 .sync.jsonl 里的精确 PTS。"""
    sync_path = video_path.with_suffix(".sync.jsonl")
    if not sync_path.exists():
        return None
    pts_list: list[float] = []
    with sync_path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if obj.get("type") == "packet" and "pts_ms" in obj:
                pts_list.append(float(obj["pts_ms"]))
    return pts_list if pts_list else None


def red_impact_mask(bgr: np.ndarray) -> np.ndarray:
    """提取 sv_showimpacts 2 客户端红色方块（收紧饱和度与亮度门限排除暖色墙面/阴影）。"""
    hsv = cv2.cvtColor(bgr, cv2.COLOR_BGR2HSV)
    m1 = cv2.inRange(hsv, np.array([0, 145, 120]), np.array([10, 255, 255]))
    m2 = cv2.inRange(hsv, np.array([170, 145, 120]), np.array([179, 255, 255]))
    return cv2.bitwise_or(m1, m2)


def robust_floor(sig: np.ndarray) -> tuple[float, float]:
    """用前半段静默基线估计噪声中位数与 MAD。"""
    if len(sig) == 0:
        return 0.0, 0.2
    n = max(40, min(len(sig) // 3, 240))
    base = sig[:n]
    med = float(np.median(base))
    mad = float(np.median(np.abs(base - med)))
    return med, max(mad, 0.15)


def yellow_ammo_mask(bgr: np.ndarray) -> np.ndarray:
    """提取右下角当前弹匣数字亮黄色像素，排除暗部背景与路沿干扰。"""
    hsv = cv2.cvtColor(bgr, cv2.COLOR_BGR2HSV)
    return cv2.inRange(hsv, np.array([15, 90, 160]), np.array([35, 255, 255]))


def analyze_video_and_probe(
    video_path: Path,
    probe_path: Path,
    roi_frac: tuple[float, float, float, float] = (0.44, 0.30, 0.12, 0.29),
    ammo_roi_frac: tuple[float, float, float, float] = (0.615, 0.930, 0.036, 0.036),
    min_impact_area: int = 30,
    max_impact_area: int = 2500,
) -> dict:
    probe = json.loads(probe_path.read_text(encoding="utf-8-sig"))
    commands = probe.get("commands", [])
    downs = [c for c in commands if c.get("kind") == "left_button" and c.get("value") == 1]
    ups = [c for c in commands if c.get("kind") == "left_button" and c.get("value") == 0]
    cleanup = probe.get("cleanup") or {}
    if (probe.get("success") is not True or not downs or len(commands) != 2 * len(downs)
            or any(c.get("kind") != "left_button" or c.get("value") != 1 - i % 2
                   or c.get("ack_ok") is not True for i, c in enumerate(commands))
            or any((cleanup.get(k) or {}).get("ack_ok") is not True or cleanup[k].get("value") != 0
                   for k in ("left", "wasd"))):
        raise ValueError("按键顺序、应答或清理记录不完整")
    t0_ns = downs[0]["submit_ns"]
    rel_cmd_ms = [(d["submit_ns"] - t0_ns) / 1e6 for d in downs]
    cmd_dts = [round((downs[i]["submit_ns"] - downs[i - 1]["submit_ns"]) / 1e6, 3) for i in range(1, len(downs))]

    cap = cv2.VideoCapture(str(video_path))
    if not cap.isOpened():
        raise RuntimeError(f"无法打开视频: {video_path}")
    fps = float(cap.get(cv2.CAP_PROP_FPS) or 120.0)
    if fps <= 1.0:
        fps = 120.0
    width = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH))
    height = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT))
    total_frames = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))

    rx, ry = int(width * roi_frac[0]), int(height * roi_frac[1])
    rw, rh = int(width * roi_frac[2]), int(height * roi_frac[3])
    ax, ay = int(width * ammo_roi_frac[0]), int(height * ammo_roi_frac[1])
    aw, ah = int(width * ammo_roi_frac[2]), int(height * ammo_roi_frac[3])
    cx_abs, cy_abs = width // 2, height // 2

    sync_pts = load_sync_pts_ms(video_path)
    impacts: list[dict] = []
    seen_mask: np.ndarray | None = None
    seen_centers: list[tuple[float, float]] = []

    dc_list: list[float] = []
    da_list: list[float] = []
    ammo_frames: list[np.ndarray] = []
    frame_times: list[float] = []

    prev_c: np.ndarray | None = None
    prev_a: np.ndarray | None = None
    frame_idx = 0
    close_kernel = np.ones((7, 7), np.uint8)
    dilate_kernel = np.ones((9, 9), np.uint8)

    while True:
        ok, frame = cap.read()
        if not ok:
            break
        t_ms = sync_pts[frame_idx] if (sync_pts and frame_idx < len(sync_pts)) else (frame_idx * 1000.0 / fps)
        frame_times.append(t_ms)

        # 1) 中心墙面红色弹孔首次出现检测（闭运算合并同孔碎片 + 累积膨胀掩码去重）
        roi = frame[ry : ry + rh, rx : rx + rw]
        mask = cv2.morphologyEx(red_impact_mask(roi), cv2.MORPH_CLOSE, close_kernel)
        if seen_mask is None:
            seen_mask = cv2.dilate(mask, dilate_kernel)
        else:
            diff_mask = cv2.bitwise_and(mask, cv2.bitwise_not(seen_mask))
            num, _, stats, centroids = cv2.connectedComponentsWithStats(diff_mask)
            added_any = False
            for lbl in range(1, num):
                area = int(stats[lbl, cv2.CC_STAT_AREA])
                if area < min_impact_area or area > max_impact_area:
                    continue
                px = float(centroids[lbl][0]) + rx
                py = float(centroids[lbl][1]) + ry
                if any(math.hypot(px - sx, py - sy) < 10.0 for sx, sy in seen_centers):
                    continue
                seen_centers.append((px, py))
                impacts.append({
                    "frame_idx": frame_idx,
                    "t_ms": round(t_ms, 3),
                    "x": round(px, 2),
                    "y": round(py, 2),
                    "dx_from_crosshair": round(px - cx_abs, 2),
                    "dy_from_crosshair": round(py - cy_abs, 2),
                    "area": area,
                })
                added_any = True
            if added_any:
                seen_mask = cv2.bitwise_or(seen_mask, cv2.dilate(mask, dilate_kernel))

        # 2) 准星中心区与右下角弹匣黄色数字二值掩码帧差序列
        gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
        c_patch = gray[cy_abs - 110 : cy_abs + 110, cx_abs - 110 : cx_abs + 110].astype(np.float32)
        a_patch = yellow_ammo_mask(frame[ay : ay + ah, ax : ax + aw]).astype(np.float32)
        ammo_frames.append(a_patch)
        if prev_c is not None and prev_a is not None:
            dc_list.append(float(np.mean(np.abs(c_patch - prev_c))))
            da_list.append(float(np.mean(np.abs(a_patch - prev_a))))
        prev_c, prev_a = c_patch, a_patch
        frame_idx += 1

    cap.release()
    n_frames = frame_idx
    dc = np.asarray(dc_list, dtype=np.float32)
    da = np.asarray(da_list, dtype=np.float32)

    da_med, da_mad = robust_floor(da)
    dc_med, dc_mad = robust_floor(dc)
    da_norm = np.maximum(0.0, (da - da_med) / da_mad)
    dc_norm = np.maximum(0.0, (dc - dc_med) / dc_mad)

    # 3) 按 KMBOX 点击时间偏移序列搜索最匹配的视频首枪击发帧 f0（对称半宽以消除起止偏置）
    offsets = [int(round(ms * fps / 1000.0)) for ms in rel_cmd_ms]
    win_half = max(3, int(round(0.025 * fps)))
    span = offsets[-1] + win_half if offsets else 0
    search_start = max(5, int(round(0.4 * fps)))
    search_end = max(search_start + 1, len(da) - span - 1)

    comb = np.minimum(da_norm, 25.0) + 0.7 * np.minimum(dc_norm, 25.0)
    best_f0 = search_start
    best_score = -1.0
    for f0 in range(search_start, search_end, 2):
        s = 0.0
        for off in offsets:
            lo = max(0, f0 + off - win_half)
            hi = min(len(comb), f0 + off + win_half + 1)
            if lo < hi:
                s += float(np.max(comb[lo:hi]))
        if s > best_score:
            best_score = s
            best_f0 = f0
    for f0 in range(max(search_start, best_f0 - 3), min(search_end, best_f0 + 4)):
        s = 0.0
        for off in offsets:
            lo = max(0, f0 + off - win_half)
            hi = min(len(comb), f0 + off + win_half + 1)
            if lo < hi:
                s += float(np.max(comb[lo:hi]))
        if s > best_score:
            best_score = s
            best_f0 = f0

    # 4) 逐发核验：弹药数字稳态变化 + 峰值对齐（防止余震/枪口火光误算与同孔重叠漏算）
    # 计算基线静止数字噪声作为对照
    quiet_end = max(10, best_f0 - 5)
    quiet_diffs = []
    for q in range(4, min(quiet_end, len(ammo_frames) - 4), 3):
        quiet_diffs.append(float(np.mean(np.abs(ammo_frames[q] - ammo_frames[q - 3]))))
    ammo_steady_floor = float(np.percentile(quiet_diffs, 95)) if quiet_diffs else 0.5
    ammo_steady_thresh = max(1.35, ammo_steady_floor * 2.8)

    ammo_events: list[dict] = []
    per_shot_alignment: list[dict] = []
    min_shot_gap_frames = max(4, int(round(0.050 * fps)))

    for k, off in enumerate(offsets):
        lo = max(0, best_f0 + off - win_half - 1)
        next_off = offsets[k + 1] if (k + 1 < len(offsets)) else (off + win_half + 8)
        next_bound = best_f0 + next_off - win_half - 1
        hi = min(len(da), best_f0 + off + win_half + 2, max(lo + 3, next_bound))
        if lo >= hi:
            per_shot_alignment.append({"shot_idx": k + 1, "fired": False, "reason": "window_oob"})
            continue

        seg_a = da[lo:hi]
        seg_c = dc[lo:hi]
        idx_a = int(np.argmax(seg_a))
        idx_c = int(np.argmax(seg_c))
        peak_a = float(seg_a[idx_a])
        peak_c = float(seg_c[idx_c])

        # 严格限制 post 窗口不越过下一枪起点，杜绝吞枪借用下一枪数字变化
        pre_lo = max(0, lo - 3)
        pre_hi = max(pre_lo + 1, lo)
        post_lo = min(n_frames - 1, lo + idx_a + 1)
        post_cap = min(n_frames, max(post_lo + 1, next_bound + 1))
        post_hi = min(post_cap, max(post_lo + 1, post_lo + 3))
        if post_lo >= post_hi:
            post_hi = min(n_frames, post_lo + 1)
        pre_med = np.median(np.stack(ammo_frames[pre_lo:pre_hi], axis=0), axis=0)
        post_med = np.median(np.stack(ammo_frames[post_lo:post_hi], axis=0), axis=0)
        steady_ammo_diff = float(np.mean(np.abs(post_med - pre_med)))

        fired_steady = steady_ammo_diff >= max(2.0, ammo_steady_thresh)
        fired_a = peak_a >= max(3.5, da_med + 6.0 * da_mad)
        fired_c = peak_c >= max(3.5, dc_med + 8.0 * dc_mad)
        fired = fired_steady and (fired_a or fired_c)

        peak_frame_idx = (lo + idx_a + 1) if (fired_steady or fired_a) else (lo + idx_c + 1)
        if fired and ammo_events and (peak_frame_idx - ammo_events[-1]["frame_idx"]) < min_shot_gap_frames:
            fired = False

        t_ev = frame_times[peak_frame_idx] if peak_frame_idx < len(frame_times) else (peak_frame_idx * 1000.0 / fps)
        row_info = {
            "shot_idx": k + 1,
            "fired": fired,
            "frame_idx": peak_frame_idx,
            "t_ms": round(t_ev, 3),
            "steady_ammo_diff": round(steady_ammo_diff, 3),
            "peak_ammo_diff": round(peak_a, 3),
            "peak_center_diff": round(peak_c, 3),
        }
        per_shot_alignment.append(row_info)
        if fired:
            ammo_events.append(row_info)

    return {
        "fps": round(fps, 3),
        "width": width,
        "height": height,
        "frames_decoded": n_frames,
        "frames_reported": total_frames,
        "aligned_start_frame": best_f0,
        "ammo_steady_thresh": round(ammo_steady_thresh, 3),
        "downs": downs,
        "ups": ups,
        "cmd_dts": cmd_dts,
        "impacts": impacts,
        "ammo_events": ammo_events,
        "per_shot_alignment": per_shot_alignment,
    }


def summarize_intervals(events: list[dict]) -> dict:
    if len(events) < 2:
        return {"count": len(events), "intervals_ms": [], "min_ms": None, "p50_ms": None, "p95_ms": None, "max_ms": None}
    dts = [round(events[i]["t_ms"] - events[i - 1]["t_ms"], 3) for i in range(1, len(events))]
    arr = np.array(dts, dtype=np.float64)
    return {
        "count": len(events),
        "intervals_ms": dts,
        "min_ms": round(float(arr.min()), 3),
        "p50_ms": round(float(np.percentile(arr, 50)), 3),
        "p95_ms": round(float(np.percentile(arr, 95)), 3),
        "max_ms": round(float(arr.max()), 3),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--video", type=Path, required=True)
    ap.add_argument("--probe-report", type=Path, required=True)
    ap.add_argument("--weapon", required=True)
    ap.add_argument("--interval-ms", type=int, required=True)
    ap.add_argument("--out-json", type=Path, required=True)
    ap.add_argument("--out-csv", type=Path, required=True)
    ap.add_argument("--roi-frac", type=float, nargs=4, default=(0.44, 0.30, 0.12, 0.29))
    args = ap.parse_args()

    vid_sha = sha256_file(args.video)
    det = analyze_video_and_probe(args.video, args.probe_report, roi_frac=tuple(args.roi_frac))
    downs = det["downs"]
    ups = det["ups"]
    cmd_dts = det["cmd_dts"]
    impacts = det["impacts"]
    ammo_events = det["ammo_events"]

    effective_count = len(ammo_events)
    shots_cmd = len(downs)
    swallowed = max(0, shots_cmd - effective_count)
    swallow_rate = round(swallowed / shots_cmd, 4) if shots_cmd > 0 else 1.0

    impact_stats = summarize_intervals(impacts)
    ammo_stats = summarize_intervals(ammo_events)

    spread_y_px = None
    spread_total_px = None
    if len(impacts) >= 2:
        xs = np.array([p["x"] for p in impacts])
        ys = np.array([p["y"] for p in impacts])
        spread_y_px = round(float(np.ptp(ys)), 2)
        spread_total_px = round(float(np.hypot(np.ptp(xs), np.ptp(ys))), 2)

    out = {
        "weapon": args.weapon,
        "commanded_interval_ms": args.interval_ms,
        "video_path": str(args.video),
        "video_sha256": vid_sha,
        "probe_report_path": str(args.probe_report),
        "shots_commanded": shots_cmd,
        "shots_up_count": len(ups),
        "command_intervals_ms": cmd_dts,
        "aligned_start_frame": det["aligned_start_frame"],
        "ammo_steady_thresh": det["ammo_steady_thresh"],
        "impacts_detected": len(impacts),
        "ammo_events_detected": len(ammo_events),
        "effective_shots_detected": effective_count,
        "swallowed_shots": swallowed,
        "swallow_rate": swallow_rate,
        "impact_interval_stats": impact_stats,
        "ammo_interval_stats": ammo_stats,
        "spread_y_px": spread_y_px,
        "spread_total_px": spread_total_px,
        "video_meta": {
            "fps": det["fps"],
            "width": det["width"],
            "height": det["height"],
            "frames_decoded": det["frames_decoded"],
        },
        "impacts": impacts,
        "ammo_events": ammo_events,
        "per_shot_alignment": det["per_shot_alignment"],
    }
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(out, ensure_ascii=False, indent=2), encoding="utf-8")

    args.out_csv.parent.mkdir(parents=True, exist_ok=True)
    with args.out_csv.open("w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow([
            "shot_idx", "cmd_submit_ns", "cmd_ack_ns", "cmd_dt_ms",
            "fired", "ammo_frame", "ammo_t_ms", "steady_ammo_diff", "peak_ammo_diff", "peak_center_diff",
            "impact_frame", "impact_t_ms", "impact_x", "impact_y",
        ])
        # 弹孔可能重叠，按相邻发弹时刻配对，缺失时保留空栏。
        rows_n = len(downs)
        by_shot = {}
        for impact in impacts:
            if not ammo_events:
                break
            event = min(ammo_events, key=lambda e: abs(e["t_ms"] - impact["t_ms"]))
            delta = abs(event["t_ms"] - impact["t_ms"])
            if delta <= min(40, args.interval_ms * .45):
                idx = event["shot_idx"] - 1
                if idx not in by_shot or delta < by_shot[idx][0]:
                    by_shot[idx] = (delta, impact)
        for i in range(rows_n):
            d = downs[i] if i < len(downs) else {}
            align = det["per_shot_alignment"][i] if i < len(det["per_shot_alignment"]) else {}
            imp = by_shot.get(i, (None, {}))[1]
            cmd_dt = cmd_dts[i - 1] if (i > 0 and i - 1 < len(cmd_dts)) else ""
            w.writerow([
                i + 1,
                d.get("submit_ns", ""),
                d.get("ack_received_ns", ""),
                cmd_dt,
                align.get("fired", ""),
                align.get("frame_idx", "") if align.get("fired") else "",
                align.get("t_ms", "") if align.get("fired") else "",
                align.get("steady_ammo_diff", ""),
                align.get("peak_ammo_diff", ""),
                align.get("peak_center_diff", ""),
                imp.get("frame_idx", ""),
                imp.get("t_ms", ""),
                imp.get("x", ""),
                imp.get("y", ""),
            ])

    print(json.dumps({
        "weapon": args.weapon,
        "interval_ms": args.interval_ms,
        "cmd": shots_cmd,
        "impacts": len(impacts),
        "ammo_events": len(ammo_events),
        "swallow_rate": swallow_rate,
        "ammo_p50_ms": ammo_stats["p50_ms"],
        "ammo_p95_ms": ammo_stats["p95_ms"],
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
