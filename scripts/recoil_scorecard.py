#!/usr/bin/env python3
"""压枪黄金回归评分卡（只升不降门禁）。

用于量化评估单把武器候选压枪曲线的：
1. 精度指标：核心前 10 发 RMS (`rms_1_10_px`)、全弹匣 RMS (`rms_full_px`)、中位/P90/最大径向误差、相对无压枪收束率；
2. 动力学与平滑指标：事件密度、相邻子步加速度跳变峰值、单发累计位移守恒误差；
3. A/B 现役对照裁决：考虑 CS2 随机散布轻微波动容差，确认前 10 发不回退且整体正向提升后才允许晋升。
"""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
from typing import Any

import numpy as np


def _run_metrics(offsets_xy: np.ndarray) -> dict[str, float]:
    n = offsets_xy.shape[0]
    rad = np.sqrt(np.sum(offsets_xy ** 2, axis=1))
    core_n = min(10, n)
    return {
        "rms_1_10_px": float(np.sqrt(np.mean(rad[:core_n] ** 2))),
        "rms_full_px": float(np.sqrt(np.mean(rad ** 2))),
        "median_radial_px": float(np.median(rad)),
        "p90_radial_px": float(np.percentile(rad, 90)),
        "max_radial_px": float(np.max(rad)),
    }


def summarize_runs(runs: list[dict[str, Any]]) -> dict[str, float]:
    if not runs:
        raise ValueError("runs 为空，无法计算压枪评分")
    per_run = []
    for run in runs:
        if "offset_px" in run:
            offsets = np.asarray(run["offset_px"], dtype=float)
        elif "impacts" in run:
            pts = np.asarray(run["impacts"], dtype=float)
            offsets = pts[:, 1:] - pts[0, 1:]
        else:
            raise ValueError("run 缺少 offset_px 或 impacts 字段")
        per_run.append(_run_metrics(offsets))
    return {
        key: round(float(np.median([r[key] for r in per_run])), 4)
        for key in ("rms_1_10_px", "rms_full_px", "median_radial_px", "p90_radial_px", "max_radial_px")
    }


def analyze_profile_dynamics(
    profile: dict[str, Any],
    rounded_cum: list[list[float]] | None = None,
) -> dict[str, Any]:
    events = profile.get("events") or []
    if not events:
        raise ValueError("曲线 events 为空")
    arr = np.asarray(events, dtype=float)
    times = arr[:, 0]
    dxy = arr[:, 1:]
    dts = np.concatenate([[times[0]], np.diff(times)])
    if np.any(dts <= 0):
        raise ValueError("曲线事件时间非严格递增")

    # 速度 (counts/ms) 与相邻速度跳变 (counts/ms^2 * 1000 => counts/s per step)
    vel = dxy / dts[:, None]
    vel_mag = np.sqrt(np.sum(vel ** 2, axis=1))
    accel_jump = np.sqrt(np.sum(np.diff(vel, axis=0) ** 2, axis=1)) if len(vel) > 1 else np.zeros(1)
    total_xy = np.sum(dxy, axis=0)
    conservation_err = 0.0
    if rounded_cum:
        target_end = np.asarray(rounded_cum[-1], dtype=float)
        conservation_err = float(np.max(np.abs(total_xy - target_end)))

    return {
        "event_count": int(len(events)),
        "duration_ms": round(float(times[-1]), 3),
        "dt_mean_ms": round(float(np.mean(dts)), 3),
        "dt_min_ms": round(float(np.min(dts)), 3),
        "dt_max_ms": round(float(np.max(dts)), 3),
        "vel_peak_counts_per_ms": round(float(np.max(vel_mag)), 4),
        "accel_jump_p95": round(float(np.percentile(accel_jump, 95)), 4),
        "accel_jump_max": round(float(np.max(accel_jump)), 4),
        "total_counts": [round(float(total_xy[0]), 4), round(float(total_xy[1]), 4)],
        "conservation_error_counts": round(conservation_err, 6),
    }


def evaluate_candidate(
    candidate_profile: dict[str, Any],
    report: dict[str, Any],
    trial_runs: list[dict[str, Any]],
    *,
    incumbent_runs: list[dict[str, Any]] | None = None,
    incumbent_profile: dict[str, Any] | None = None,
    min_reduction_1_10: float = 0.30,
    min_reduction_full: float = 0.25,
    core_tolerance_px: float = 2.5,
    full_tolerance_px: float = 4.0,
) -> dict[str, Any]:
    """综合精度、动力学平滑度与现役 A/B 对照，给出 PASS/REJECT 门禁裁决。"""
    baseline = summarize_runs(report["runs"])
    candidate = summarize_runs(trial_runs)
    dynamics = analyze_profile_dynamics(candidate_profile, report.get("rounded_cumulative_counts"))

    red_1_10 = 1.0 - candidate["rms_1_10_px"] / baseline["rms_1_10_px"] if baseline["rms_1_10_px"] > 0 else 0.0
    red_full = 1.0 - candidate["rms_full_px"] / baseline["rms_full_px"] if baseline["rms_full_px"] > 0 else 0.0

    reasons: list[str] = []
    passed = True

    if dynamics["conservation_error_counts"] > 1e-3:
        passed = False
        reasons.append(f"位移守恒误差超限: {dynamics['conservation_error_counts']} > 0.001 counts")
    if red_1_10 < min_reduction_1_10:
        passed = False
        reasons.append(f"前10发收束率不足: {red_1_10:.1%} < {min_reduction_1_10:.1%}")
    if red_full < min_reduction_full:
        passed = False
        reasons.append(f"全弹匣收束率不足: {red_full:.1%} < {min_reduction_full:.1%}")

    vs_incumbent: dict[str, Any] | None = None
    if incumbent_runs:
        inc = summarize_runs(incumbent_runs)
        inc_dyn = analyze_profile_dynamics(incumbent_profile) if incumbent_profile else None
        d_core = round(candidate["rms_1_10_px"] - inc["rms_1_10_px"], 4)
        d_full = round(candidate["rms_full_px"] - inc["rms_full_px"], 4)
        d_med = round(candidate["median_radial_px"] - inc["median_radial_px"], 4)
        smooth_improved = (
            inc_dyn is not None and dynamics["accel_jump_max"] < inc_dyn["accel_jump_max"] * 0.90
        )
        vs_incumbent = {
            "incumbent_metrics": inc,
            "incumbent_dynamics": inc_dyn,
            "delta_rms_1_10_px": d_core,
            "delta_rms_full_px": d_full,
            "delta_median_radial_px": d_med,
            "smoothness_improved": smooth_improved,
        }
        # 考虑 CS2 随机散布轻微波动：前10发不可回退超 core_tolerance_px，全弹匣不可回退超 max(full_tolerance_px, 8%)
        full_tol = max(full_tolerance_px, inc["rms_full_px"] * 0.08)
        if d_core > core_tolerance_px:
            passed = False
            reasons.append(f"前10发较现役回退: +{d_core:.2f} px > {core_tolerance_px:.2f} px")
        if d_full > full_tol:
            passed = False
            reasons.append(f"全弹匣 RMS 较现役回退: +{d_full:.2f} px > {full_tol:.2f} px")
        # 若两项指标都没改善且平滑度也没改善，则不无谓换版
        if d_core > 0.0 and d_full > 0.0 and d_med > 0.0 and not smooth_improved:
            passed = False
            reasons.append("精度与平滑度均未优于现役基线，拒绝无收益换版")

    return {
        "schema_version": 1,
        "weapon_id": report.get("weapon_id"),
        "candidate_sha256": report.get("candidate_sha256"),
        "verdict": "PASS" if passed else "REJECT",
        "reasons": reasons,
        "baseline_metrics": baseline,
        "candidate_metrics": candidate,
        "reduction_1_10": round(red_1_10, 4),
        "reduction_full": round(red_full, 4),
        "dynamics": dynamics,
        "vs_incumbent": vs_incumbent,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="压枪黄金回归评分卡 CLI")
    ap.add_argument("--candidate-dir", type=Path, required=True, help="候选包目录（含 candidate.json/report.json/comparison.json）")
    ap.add_argument("--incumbent-measurement", type=Path, default=None, help="现役曲线同条件复测 JSON")
    ap.add_argument("--incumbent-profile", type=Path, default=None, help="现役曲线 JSON")
    ap.add_argument("--output", type=Path, default=None, help="写入 scorecard.json 路径")
    args = ap.parse_args()

    cand_profile = json.loads((args.candidate_dir / "candidate.json").read_text(encoding="utf-8-sig"))
    report = json.loads((args.candidate_dir / "report.json").read_text(encoding="utf-8-sig"))
    comp = json.loads((args.candidate_dir / "comparison.json").read_text(encoding="utf-8-sig"))
    inc_runs = None
    inc_prof = None
    if args.incumbent_measurement and args.incumbent_measurement.exists():
        inc_doc = json.loads(args.incumbent_measurement.read_text(encoding="utf-8-sig"))
        inc_runs = inc_doc.get("runs") or inc_doc.get("trial_runs")
    if args.incumbent_profile and args.incumbent_profile.exists():
        inc_prof = json.loads(args.incumbent_profile.read_text(encoding="utf-8-sig"))

    card = evaluate_candidate(
        cand_profile, report, comp["trial_runs"],
        incumbent_runs=inc_runs, incumbent_profile=inc_prof,
    )
    out_text = json.dumps(card, ensure_ascii=False, indent=2)
    if args.output:
        args.output.write_text(out_text, encoding="utf-8")
    print(out_text)
    return 0 if card["verdict"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
