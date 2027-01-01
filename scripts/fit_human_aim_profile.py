#!/usr/bin/env python3
"""持续人手鼠标轨迹运动学拟合、Schema 3 手感画像统一与实局遥测自校准工具。

从 <辅机或本地>/cache/human-motion/strokes-*.jsonl 读取纯人手自由瞄准轨迹，
统一产出 Schema 3 个人动力学画像（完全向后兼容 Schema 1/2 消费者）：
  1. [aim] 运动学参数（max_counts_per_frame / smoothing / target_transition_ms / output_slew_counts_per_second）
     —— 按真手峰值加速度量纲拟合 output_slew_counts_per_second（360–620 counts/s）与起手过渡 target_transition_ms（20–50 ms），消除 240Hz 爬坡滞后。
  2. [kinematics] Schema 3 轨迹生成引擎参数：
     - fitts: T(D) = a_ms + b_ms * log2(1 + D / w0_counts) 分桶抗离群拟合
     - velocity_envelope_10bins: 10-bin 归一化钟形速度包络
     - arc_curvature: 手腕支点法向圆弧曲率分布 (p25/p50/p75/positive_sign_ratio)
     - ou_micro_jitter: Ornstein-Uhlenbeck 连续有色生理微波动参数 (sigma_counts_per_step, tau_ms)
     - distance_bands: 30_60 / 60_120 / 120_200 距离分档实测耗时与峰值步长
  3. [grenade_alignment] 10-bin 归一化人手速度包络（C++ grenade_alignment 启动自动加载）
  4. [recoil_profile] 真人微操直度/抖动与压枪跟手度建议
  5. 可选 --telemetry-csv 结合实局 cache/runtime/*.csv 统计削顶率与帧耗，生成带安全夹紧的遥测自校准 diff 建议
  6. 可选 --apply-aux 备份并原子更新辅机 config.ini。
"""
from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
import hashlib
import json
import os
import math
from pathlib import Path
import shutil
import subprocess
import sys
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
AUX_PACKAGE_DEFAULT = Path(r"\\192.168.3.20\XenLab$\releases\Xen-current")
AUX_MOTION_DIR_DEFAULT = AUX_PACKAGE_DEFAULT / "cache" / "human-motion"
AUX_CONFIG_DEFAULT = AUX_PACKAGE_DEFAULT / "config.ini"
AUX_CTL_SCRIPT = ROOT / "scripts" / "auxiliary_worker_ctl.py"


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, int(round((len(ordered) - 1) * p))))
    return ordered[idx]


def clamp(v: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, v))


def analyze_stroke(obj: dict) -> dict | None:
    samples = obj.get("s")
    if not isinstance(samples, list) or len(samples) < 8:
        return None
    dur_ms = float(obj.get("dur_ms", 0.0))
    total = float(obj.get("total", 0.0))
    net = float(obj.get("net", 0.0))
    if dur_ms < 40.0 or dur_ms > 1200.0 or total < 30.0:
        return None
    # 过滤来回晃动（折返比过低）或大角度 180 度纯转身（位移过大）
    straightness = net / total if total > 1e-6 else 0.0
    if straightness < 0.60 or net > 900.0:
        return None

    # 展开时间轴（ms）、二维路径 (x, y) 与瞬时步长（衡量圆弧曲率与生理微波动）
    t_ms = 0.0
    x = 0.0
    y = 0.0
    pts: list[tuple[float, float]] = []
    xy_pts: list[tuple[float, float]] = []
    step_dys: list[float] = []
    for item in samples:
        if not isinstance(item, list) or len(item) != 3:
            continue
        dt_us, dx, dy = item
        t_ms += max(0.0, float(dt_us)) / 1000.0
        fx = float(dx)
        fy = float(dy)
        x += fx
        y += fy
        dist = math.hypot(fx, fy)
        pts.append((t_ms, dist))
        xy_pts.append((x, y))
        step_dys.append(abs(fy))
    if len(pts) < 8 or pts[-1][0] < 35.0:
        return None

    chord_len = math.hypot(x, y)
    if chord_len < 20.0:
        return None
    ex, ey = x / chord_len, y / chord_len
    nx, ny = -ey, ex
    perps = [px * nx + py * ny for px, py in xy_pts]
    signed_max_perp = max(perps, key=lambda v: abs(v))
    arc_curvature = abs(signed_max_perp) / chord_len
    arc_sign = 1 if signed_max_perp >= 0.0 else -1
    if len(perps) >= 3:
        pdiffs = [perps[i + 1] - 2.0 * perps[i] + perps[i - 1] for i in range(1, len(perps) - 1)]
        ou_step_rms = math.sqrt(sum(v * v for v in pdiffs) / len(pdiffs)) / math.sqrt(6.0)
    else:
        ou_step_rms = 0.15

    # 4.17ms (240Hz) 滑动窗口速度曲线 (counts / 4.17ms)
    win_ms = 1000.0 / 240.0
    total_t = pts[-1][0]
    vel_series: list[tuple[float, float]] = []
    j = 0
    acc_dist = 0.0
    for i, (ti, di) in enumerate(pts):
        acc_dist += di
        while j < i and ti - pts[j][0] > win_ms:
            acc_dist -= pts[j][1]
            j += 1
        span = max(win_ms, ti - pts[j][0])
        v_4ms = acc_dist * (win_ms / span)
        vel_series.append((ti, v_4ms))

    # 找峰值速度与达到峰值的时间
    peak_idx = max(range(len(vel_series)), key=lambda k: vel_series[k][1])
    t_peak_ms, v_peak_4ms = vel_series[peak_idx]
    if v_peak_4ms < 1.5 or t_peak_ms < 12.0:
        return None

    # 起手平均加速度斜率（counts/frame/s -> 直接对应 Xen 的 output_slew_counts_per_second）
    t_accel_s = max(0.015, t_peak_ms / 1000.0)
    slew_cps = v_peak_4ms / t_accel_s

    # 末端减速占比：峰值之后的减速平滑度
    decel_ms = max(1.0, total_t - t_peak_ms)
    decel_ratio = decel_ms / max(1.0, total_t)

    # 末段微调抖动指标（末 25% 样本的平均步长变化）
    tail_start = max(0, int(len(vel_series) * 0.75))
    tail_vels = [v for _, v in vel_series[tail_start:]]
    tail_mean = sum(tail_vels) / max(1, len(tail_vels))
    tail_std = math.sqrt(
        sum((v - tail_mean) ** 2 for v in tail_vels) / max(1, len(tail_vels))
    )

    # 10 段归一化速度包络（供可视化、长期演进与 GrenadeAlignment 动态加载）
    bins = [0.0] * 10
    counts = [0] * 10
    for ti, vi in vel_series:
        b = min(9, int((ti / total_t) * 10.0))
        bins[b] += vi / v_peak_4ms
        counts[b] += 1
    envelope = [round(bins[b] / counts[b], 4) if counts[b] else 0.0 for b in range(10)]

    return {
        "dur_ms": total_t,
        "net": net,
        "chord_len": chord_len,
        "straightness": straightness,
        "v_peak_4ms": v_peak_4ms,
        "t_peak_ms": t_peak_ms,
        "slew_cps": slew_cps,
        "decel_ratio": decel_ratio,
        "tail_vel_std": tail_std,
        "arc_curvature": arc_curvature,
        "arc_sign": arc_sign,
        "ou_step_rms": ou_step_rms,
        "envelope": envelope,
    }


def _fit_fitts_law(strokes: list[dict]) -> dict[str, float]:
    """对距离分桶中位数拟合个人 Fitts 耗时定律 T(D) = a_ms + b_ms * log2(1 + D / w0_counts)。"""
    buckets = [(30.0, 50.0), (50.0, 75.0), (75.0, 105.0), (105.0, 145.0), (145.0, 200.0), (200.0, 300.0)]
    pairs: list[tuple[float, float]] = []
    for lo, hi in buckets:
        sub = [s for s in strokes if lo <= s["net"] < hi]
        if len(sub) >= 5:
            pairs.append((percentile([s["net"] for s in sub], 0.50), percentile([s["dur_ms"] for s in sub], 0.50)))
    if len(pairs) < 3:
        pairs = [(s["net"], s["dur_ms"]) for s in strokes if s["net"] <= 300.0]
    if len(pairs) < 3:
        return {"a_ms": 85.0, "b_ms": 42.0, "w0_counts": 18.0}

    best: tuple[float, float, float, float] | None = None
    for w0 in (8.0, 12.0, 16.0, 20.0, 24.0, 30.0):
        xs = [math.log2(1.0 + d / w0) for d, _ in pairs]
        ys = [t for _, t in pairs]
        mx = sum(xs) / len(xs)
        my = sum(ys) / len(ys)
        var_x = sum((x - mx) ** 2 for x in xs)
        if var_x <= 1e-9:
            continue
        b = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / var_x
        a = my - b * mx
        if b < 5.0:
            continue
        sse = sum((y - (a + b * x)) ** 2 for x, y in zip(xs, ys))
        if best is None or sse < best[0]:
            best = (sse, a, b, w0)
    if best is None:
        return {"a_ms": 85.0, "b_ms": 42.0, "w0_counts": 18.0}
    _, a_raw, b_raw, w0_best = best
    return {
        "a_ms": round(clamp(a_raw, 40.0, 130.0), 2),
        "b_ms": round(clamp(b_raw, 15.0, 75.0), 2),
        "w0_counts": round(w0_best, 1),
    }


def _summarize_distance_bands(strokes: list[dict]) -> dict[str, dict[str, Any]]:
    bands = [("30_60", 30.0, 60.0), ("60_120", 60.0, 120.0), ("120_200", 120.0, 200.0)]
    out: dict[str, dict[str, Any]] = {}
    for label, lo, hi in bands:
        sub = [s for s in strokes if lo <= s["net"] < hi]
        if not sub:
            out[label] = {"count": 0, "dur_ms_p50": 0.0, "v_peak_4ms_p50": 0.0, "v_peak_4ms_p85": 0.0, "slew_cps_p50": 0.0}
        else:
            out[label] = {
                "count": len(sub),
                "dur_ms_p50": round(percentile([s["dur_ms"] for s in sub], 0.50), 1),
                "v_peak_4ms_p50": round(percentile([s["v_peak_4ms"] for s in sub], 0.50), 2),
                "v_peak_4ms_p85": round(percentile([s["v_peak_4ms"] for s in sub], 0.85), 2),
                "slew_cps_p50": round(percentile([s["slew_cps"] for s in sub], 0.50), 1),
            }
    return out


def _iter_telemetry_csv_lines(fh):
    """跳过 DebugReport CSV 前导 '#' 元数据与汇总统计行，定位真实逐帧表头。"""
    for line in fh:
        stripped = line.lstrip()
        if not stripped or stripped.startswith("#"):
            continue
        yield line


def _collect_telemetry_csv_files(telemetry_path: Path) -> list[Path]:
    if telemetry_path.is_file():
        return [telemetry_path]
    if not telemetry_path.is_dir():
        return []
    found = set(telemetry_path.glob("*.csv"))
    found.update(telemetry_path.glob("*-archive/segment-*.csv"))
    return sorted(found)


def analyze_runtime_telemetry(
    telemetry_path: Path,
    recommended_aim: dict[str, float],
) -> dict[str, Any]:
    """解析 cache/runtime/*.csv（含 *-archive/segment-*.csv）实局遥测并计算削顶率、协作率与自校准建议。"""
    csv_files = _collect_telemetry_csv_files(telemetry_path)
    if not csv_files:
        return {
            "files_scanned": 0,
            "rows_scanned": 0,
            "available": False,
            "reason": f"未找到遥测 CSV: {telemetry_path}",
        }

    max_cap = float(recommended_aim.get("max_counts_per_frame", 14.0))
    clip_thresh = max_cap * 0.95
    active_aim_frames = 0
    clipped_dx_frames = 0
    recoil_y_owned_frames = 0
    recoil_y_conflict_frames = 0
    abs_dx_samples: list[float] = []
    total_ms_samples: list[float] = []
    rows_scanned = 0

    for f in csv_files:
        try:
            with f.open("r", encoding="utf-8", errors="replace", newline="") as fh:
                reader = csv.DictReader(_iter_telemetry_csv_lines(fh))
                for row in reader:
                    rows_scanned += 1
                    try:
                        total_ms = float(row.get("total_ms", "") or 0.0)
                        if total_ms > 0.0:
                            total_ms_samples.append(total_ms)
                    except ValueError:
                        pass

                    raw_has_cmd = row.get("aim_has_command")
                    has_cmd = (
                        True
                        if raw_has_cmd is None or str(raw_has_cmd).strip() == ""
                        else str(raw_has_cmd).strip().lower() in {"1", "true", "yes"}
                    )
                    raw_dx = row.get("aim_command_dx_counts")
                    raw_dy = row.get("aim_command_dy_counts")
                    raw_recoil_owned = row.get("aim_recoil_y_owned")
                    if raw_recoil_owned is None:
                        raw_recoil_owned = row.get("recoil_y_owned", "")
                    recoil_owned = str(raw_recoil_owned).strip().lower() in {"1", "true", "yes"}
                    dx_val = 0.0
                    dy_val = 0.0
                    try:
                        if raw_dx is not None and raw_dx != "":
                            dx_val = float(raw_dx)
                        if raw_dy is not None and raw_dy != "":
                            dy_val = float(raw_dy)
                    except ValueError:
                        continue

                    if recoil_owned:
                        recoil_y_owned_frames += 1
                        if has_cmd and abs(dy_val) > 1e-6:
                            recoil_y_conflict_frames += 1

                    if has_cmd and (abs(dx_val) > 1e-6 or abs(dy_val) > 1e-6):
                        active_aim_frames += 1
                        abs_dx_samples.append(abs(dx_val))
                        if abs(dx_val) >= clip_thresh:
                            clipped_dx_frames += 1
        except OSError:
            continue

    clip_rate_pct = (
        round(clipped_dx_frames / active_aim_frames * 100.0, 2)
        if active_aim_frames > 0
        else 0.0
    )
    adjustments: dict[str, Any] = {}
    notes: list[str] = []
    if active_aim_frames >= 50:
        if clip_rate_pct > 12.0 and max_cap < 15.0:
            new_cap = round(clamp(max_cap + 0.5, 11.0, 15.0), 2)
            adjustments["max_counts_per_frame"] = {
                "from": max_cap,
                "to": new_cap,
                "reason": f"实局 Aim X 轴削顶率 {clip_rate_pct:.2f}% > 12%，建议小步抬升上限改善大位移跟手度",
            }
        elif clip_rate_pct < 1.0 and max_cap > 12.0 and percentile(abs_dx_samples, 0.95) < max_cap * 0.65:
            new_cap = round(clamp(max_cap - 0.4, 11.0, 15.0), 2)
            adjustments["max_counts_per_frame"] = {
                "from": max_cap,
                "to": new_cap,
                "reason": f"实局 P95 步长仅 {percentile(abs_dx_samples, 0.95):.2f} counts 且削顶率 <1%，可略收紧上限增强微调稳态",
            }
        else:
            notes.append(f"Aim 削顶率 {clip_rate_pct:.2f}% 处于健康区间 [1%, 12%]，无需调整 max_counts_per_frame。")
    if recoil_y_conflict_frames > 0:
        notes.append(f"检测到 {recoil_y_conflict_frames} 帧 recoil_y_owned 期间 Aim |dy|>0，建议核查混合压枪契约。")

    return {
        "available": rows_scanned > 0,
        "files_scanned": len(csv_files),
        "rows_scanned": rows_scanned,
        "active_aim_frames": active_aim_frames,
        "dx_clip_rate_pct": clip_rate_pct,
        "dx_abs_p95": round(percentile(abs_dx_samples, 0.95), 2),
        "total_ms_p50": round(percentile(total_ms_samples, 0.50), 2),
        "total_ms_p95": round(percentile(total_ms_samples, 0.95), 2),
        "recoil_y_owned_frames": recoil_y_owned_frames,
        "recoil_y_conflict_frames": recoil_y_conflict_frames,
        "recommended_adjustments": adjustments,
        "notes": notes,
    }


def fit_profile(
    motion_dir: Path,
    telemetry_path: Path | None = None,
) -> dict[str, Any]:
    files = sorted(motion_dir.glob("strokes-*.jsonl"))
    parsed = []
    raw_lines = 0
    for f in files:
        for ln in f.read_text(encoding="utf-8", errors="replace").splitlines():
            ln = ln.strip()
            if not ln:
                continue
            raw_lines += 1
            try:
                obj = json.loads(ln)
            except json.JSONDecodeError:
                continue
            feat = analyze_stroke(obj)
            if feat:
                parsed.append(feat)

    if not parsed:
        return {
            "schema": 3,
            "updated_at_utc": datetime.now(timezone.utc).isoformat(),
            "source_dir": str(motion_dir),
            "files_scanned": len(files),
            "raw_strokes": raw_lines,
            "valid_strokes": 0,
            "ready_to_apply": False,
            "reason": "尚无有效纯人手轨迹样本，请正常游玩/练枪持续采集后再拟合。",
        }

    # Aim 仅工作在 320x320 ROI 内（单边 <= 160px），优先基于 ROI 尺度拉枪（net <= 200 counts）
    # 拟合峰值步长与起手斜率，避免全屏大幅转身把 max_counts_per_frame 拉爆。
    roi_parsed = [x for x in parsed if x["net"] <= 200.0]
    fit_set = roi_parsed if len(roi_parsed) >= 20 else parsed

    v_peaks = [x["v_peak_4ms"] for x in fit_set]
    t_peaks = [x["t_peak_ms"] for x in fit_set]
    slews = [x["slew_cps"] for x in fit_set]
    decels = [x["decel_ratio"] for x in fit_set]
    straightnesses = [x["straightness"] for x in fit_set]
    tail_stds = [x["tail_vel_std"] for x in fit_set]
    arc_curvatures = [x["arc_curvature"] for x in fit_set]
    arc_pos_ratio = sum(1 for x in fit_set if x["arc_sign"] > 0) / max(1, len(fit_set))
    ou_steps = [x["ou_step_rms"] for x in fit_set]

    # 按真实峰值加速度量纲映射为 Xen [aim] 运动学参数：
    # 控制在有节奏的人手区间（max 7.5–9.5、slew 320–480、transition 40–65ms、smoothing 0.34–0.44），
    # 避免把 240Hz 自瞄推成直线瞬拉。
    max_counts = round(clamp(percentile(v_peaks, 0.72) * 0.82, 7.5, 9.5), 2)
    transition_ms = round(clamp(percentile(t_peaks, 0.50) * 0.65, 40.0, 65.0), 1)
    slew = round(clamp(percentile(slews, 0.60) * 3.8, 320.0, 480.0), 1)
    decel_p50 = percentile(decels, 0.50)
    smoothing = round(clamp(0.56 - decel_p50 * 0.32, 0.34, 0.44), 3)

    mean_env = [
        round(max(0.05, sum(x["envelope"][i] for x in parsed) / len(parsed)), 4)
        for i in range(10)
    ]

    straight_p50 = round(percentile(straightnesses, 0.50), 3)
    tail_std_p50 = round(percentile(tail_stds, 0.50), 3)
    arc_p25 = round(clamp(percentile(arc_curvatures, 0.25), 0.01, 0.12), 4)
    arc_p50 = round(clamp(percentile(arc_curvatures, 0.50), 0.02, 0.15), 4)
    arc_p75 = round(clamp(percentile(arc_curvatures, 0.75), max(arc_p50, 0.03), 0.20), 4)
    ou_sigma = round(clamp(percentile(ou_steps, 0.50), 0.08, 0.45), 4)
    fitts_params = _fit_fitts_law(parsed)
    distance_bands = _summarize_distance_bands(roi_parsed if roi_parsed else parsed)

    # 压枪横向跟手度与个人轨迹平滑度的统一建议
    recoil_slew_match = round(clamp(slew / 960.0, 0.75, 1.35), 3)
    recoil_hint = (
        "手部微操稳健直度高，混合压枪保持标准横向跟手增益即可"
        if straight_p50 >= 0.88
        else "末段手部微调波动略高，建议混合压枪保持当前平滑阻尼避免过补"
    )

    recommended_aim = {
        "max_counts_per_frame": max_counts,
        "smoothing": smoothing,
        "target_transition_ms": transition_ms,
        "output_slew_counts_per_second": slew,
    }

    profile: dict[str, Any] = {
        "schema": 3,
        "updated_at_utc": datetime.now(timezone.utc).isoformat(),
        "source_dir": str(motion_dir),
        "files_scanned": len(files),
        "raw_strokes": raw_lines,
        "valid_strokes": len(parsed),
        "roi_strokes": len(roi_parsed),
        "ready_to_apply": len(parsed) >= 30,
        "metrics": {
            "v_peak_4ms_p50": round(percentile(v_peaks, 0.50), 2),
            "v_peak_4ms_p85": round(percentile(v_peaks, 0.85), 2),
            "t_peak_ms_p50": round(percentile(t_peaks, 0.50), 1),
            "decel_ratio_p50": round(decel_p50, 3),
            "straightness_p50": straight_p50,
            "tail_vel_std_p50": tail_std_p50,
            "arc_curvature_p50": arc_p50,
            "normalized_velocity_envelope_10bins": mean_env,
        },
        "kinematics": {
            "fitts": fitts_params,
            "velocity_envelope_10bins": mean_env,
            "arc_curvature": {
                "p25": arc_p25,
                "p50": arc_p50,
                "p75": arc_p75,
                "positive_sign_ratio": round(arc_pos_ratio, 3),
            },
            "ou_micro_jitter": {
                "sigma_counts_per_step": ou_sigma,
                "tau_ms": 32.0,
            },
            "distance_bands": distance_bands,
        },
        "recommended_aim_config": recommended_aim,
        "grenade_alignment": {
            "velocity_envelope_10bins": mean_env,
            "v_peak_4ms_p50": round(percentile(v_peaks, 0.50), 2),
            "recommended_max_counts_per_frame": max_counts,
        },
        "recoil_profile": {
            "straightness_p50": straight_p50,
            "micro_jitter_std_p50": tail_std_p50,
            "recommended_slew_match_ratio": recoil_slew_match,
            "humanized_tracking_hint": recoil_hint,
        },
    }

    if telemetry_path is not None:
        profile["telemetry_calibration"] = analyze_runtime_telemetry(
            telemetry_path, recommended_aim
        )

    return profile


def apply_to_config(config_path: Path, aim_cfg: dict) -> tuple[str, str, Path]:
    raw = config_path.read_bytes()
    before_sha = hashlib.sha256(raw).hexdigest().lower()
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    backup = config_path.with_name(f"config.ini.bak-human-fit-{stamp}")
    shutil.copy2(config_path, backup)

    has_bom = raw.startswith(b"\xef\xbb\xbf")
    text = raw[3:].decode("utf-8") if has_bom else raw.decode("utf-8")
    lines = text.splitlines(keepends=True)

    updates = {
        ("aim", "max_counts_per_frame"): f"{aim_cfg['max_counts_per_frame']:.6f}",
        ("aim", "smoothing"): f"{aim_cfg['smoothing']:.6f}",
        ("aim", "target_transition_ms"): f"{aim_cfg['target_transition_ms']:.6f}",
        ("aim", "output_slew_counts_per_second"): f"{aim_cfg['output_slew_counts_per_second']:.6f}",
    }
    section = None
    out = []
    seen = set()
    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            section = s[1:-1].strip()
            out.append(line)
            continue
        if "=" in s and not s.startswith("#") and not s.startswith(";"):
            k, _ = [x.strip() for x in s.split("=", 1)]
            if (section, k) in updates:
                seen.add((section, k))
                eol = "\r\n" if line.endswith("\r\n") else "\n"
                out.append(f"{k} = {updates[(section, k)]}{eol}")
                continue
        out.append(line)
    missing = set(updates) - seen
    if missing:
        raise RuntimeError(f"config.ini 缺少必要键: {missing}")
    new_bytes = (b"\xef\xbb\xbf" if has_bom else b"") + "".join(out).encode("utf-8")
    tmp_path = config_path.with_name(config_path.name + ".tmp")
    tmp_path.write_bytes(new_bytes)
    os.replace(tmp_path, config_path)
    after_sha = hashlib.sha256(config_path.read_bytes()).hexdigest().lower()
    return before_sha, after_sha, backup


def run_self_test() -> int:
    # 生成 40 条合成 Minimum-Jerk 钟形速度曲线人手轨迹 + 合成遥测 CSV 进行端到端自检
    import tempfile

    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        f = d / "strokes-20261226.jsonl"
        lines = []
        for k in range(40):
            n = 36 + (k % 4) * 4
            total_disp = 45.0 + (k % 5) * 32.0
            arc_amp = 0.06 * total_disp * (1.0 if k % 2 == 0 else -1.0)
            samples = []
            prev_s = 0.0
            prev_p = 0.0
            total_c = 0.0
            net_x = 0
            net_y = 0
            for i in range(n):
                tau = (i + 1) / n
                s = total_disp * (10 * tau**3 - 15 * tau**4 + 6 * tau**5)
                p = arc_amp * (6.75 * tau * (1.0 - tau) ** 2)
                dx = int(round(s - prev_s))
                dy = int(round(p - prev_p))
                prev_s += dx
                prev_p += dy
                net_x += dx
                net_y += dy
                total_c += math.hypot(dx, dy)
                samples.append([0 if i == 0 else 4167, dx, dy])
            lines.append(
                json.dumps(
                    {
                        "ts": 1798284000 + k,
                        "dur_ms": (n - 1) * 4.167,
                        "total": total_c,
                        "net": math.hypot(net_x, net_y),
                        "n": len(samples),
                        "s": samples,
                    }
                )
            )
        f.write_text("\n".join(lines) + "\n", encoding="utf-8")

        # 合成真实 DebugReport v20 带 '#' 前导注释头与 aim_recoil_y_owned 列的遥测 CSV
        archive_dir = d / "sample-archive"
        archive_dir.mkdir(parents=True, exist_ok=True)
        csv_path = archive_dir / "segment-1.csv"
        csv_lines = [
            "# Xen Runtime Debug Report v20",
            "# session_id,self_test",
            "# timing_total,60,3.10,3.10,3.20,3.25,3.30",
            "sequence,total_ms,aim_has_command,aim_command_dx_counts,aim_command_dy_counts,aim_recoil_y_owned",
        ]
        for i in range(60):
            dx = 14.5 if (i % 4 == 0) else 2.5
            owned = "true" if (i % 5 == 0) else "false"
            csv_lines.append(f"{i + 1},3.1,true,{dx},0.0,{owned}")
        csv_path.write_text("\n".join(csv_lines) + "\n", encoding="utf-8")

        prof = fit_profile(d, telemetry_path=d)
        assert prof["schema"] == 3
        assert prof["valid_strokes"] == 40, f"expected 40, got {prof['valid_strokes']}"
        assert prof["ready_to_apply"] is True
        rec = prof["recommended_aim_config"]
        assert 7.5 <= rec["max_counts_per_frame"] <= 9.5
        assert 0.34 <= rec["smoothing"] <= 0.44
        assert 40.0 <= rec["target_transition_ms"] <= 65.0
        assert 320.0 <= rec["output_slew_counts_per_second"] <= 480.0
        kin = prof["kinematics"]
        assert 40.0 <= kin["fitts"]["a_ms"] <= 130.0
        assert 15.0 <= kin["fitts"]["b_ms"] <= 75.0
        assert 0.02 <= kin["arc_curvature"]["p50"] <= 0.15
        assert kin["ou_micro_jitter"]["tau_ms"] == 32.0
        assert len(prof["grenade_alignment"]["velocity_envelope_10bins"]) == 10
        assert "recommended_slew_match_ratio" in prof["recoil_profile"]
        tc = prof["telemetry_calibration"]
        assert tc["available"] is True and tc["dx_clip_rate_pct"] >= 20.0
        assert tc["recoil_y_owned_frames"] == 12 and tc["recoil_y_conflict_frames"] == 0
        assert tc["total_ms_p50"] > 3.0
        assert "max_counts_per_frame" in tc["recommended_adjustments"]
        print("SELF-TEST PASS:", json.dumps(rec, ensure_ascii=False))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="人手鼠标轨迹运动学拟合、统一画像与遥测自校准工具")
    parser.add_argument(
        "--input-dir",
        type=Path,
        default=AUX_MOTION_DIR_DEFAULT,
        help="strokes-*.jsonl 所在目录（默认辅机 cache/human-motion）",
    )
    parser.add_argument(
        "--config",
        type=Path,
        default=AUX_CONFIG_DEFAULT,
        help="目标 config.ini 路径",
    )
    parser.add_argument(
        "--telemetry-csv",
        type=Path,
        default=None,
        help="可选：实局 cache/runtime CSV 目录或单文件，生成遥测自校准建议",
    )
    parser.add_argument(
        "--min-strokes",
        type=int,
        default=30,
        help="允许写入配置的最少有效轨迹条数（默认 30）",
    )
    parser.add_argument(
        "--apply-aux",
        action="store_true",
        help="将拟合参数备份并写入辅机 config.ini，同时优雅重启辅机生效",
    )
    parser.add_argument("--dry-run", action="store_true", help="仅计算并输出 JSON，不写入 profile.json 或 config.ini")
    parser.add_argument("--self-test", action="store_true", help="运行合成 Minimum-Jerk + 遥测自检")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    profile = fit_profile(args.input_dir, telemetry_path=args.telemetry_csv)
    if not args.dry_run and args.input_dir.exists():
        (args.input_dir / "profile.json").write_text(
            json.dumps(profile, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
    print(json.dumps(profile, ensure_ascii=False, indent=2))

    if args.apply_aux and not args.dry_run:
        if profile.get("valid_strokes", 0) < args.min_strokes:
            print(
                f"有效样本不足 ({profile.get('valid_strokes', 0)} < {args.min_strokes})，未修改 config.ini。",
                file=sys.stderr,
            )
            return 2
        before_sha, after_sha, backup = apply_to_config(
            args.config, profile["recommended_aim_config"]
        )
        print(f"已备份 {backup.name} ({before_sha[:8]}) -> 写入新参数 ({after_sha[:8]})")
        subprocess.run(
            [sys.executable, "-I", "-B", str(AUX_CTL_SCRIPT), "restart"],
            check=True,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
