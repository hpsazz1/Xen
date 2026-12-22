#!/usr/bin/env python3
"""汇总 9 把武器扫频测录结果，产出 assets/weapon_fire_intervals.json。"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys


TARGET_WEAPONS = [
    ("weapon_m4a1_silencer", "m4a1_s", "rifle"),
    ("weapon_m4a1", "m4a4", "rifle"),
    ("weapon_ak47", "ak47", "rifle"),
    ("weapon_famas", "famas", "rifle"),
    ("weapon_galilar", "galil", "rifle"),
    ("weapon_deagle", "deagle", "pistol"),
    ("weapon_tec9", "tec9", "pistol"),
    ("weapon_usp_silencer", "usp_s", "pistol"),
    ("weapon_glock", "glock", "pistol"),
]


def load_step_analyses(weapon_dir: Path) -> list[dict]:
    steps = []
    if not weapon_dir.exists():
        return steps
    for p in sorted(weapon_dir.glob("*/analysis.json")):
        data = json.loads(p.read_text(encoding="utf-8-sig"))
        if p.parent.name != f"{data['commanded_interval_ms']}ms":
            raise ValueError(f"档位与文件名不一致 {p}")
        steps.append(data)
    steps.sort(key=lambda d: int(d.get("commanded_interval_ms", 0)))
    return steps


def pick_metrics(steps: list[dict], retest_steps: list[dict] | None = None) -> dict:
    def complete(step, minimum):
        n = step.get("shots_commanded", 0)
        return (type(n) is int and n >= minimum and step.get("shots_up_count") == n
                and step.get("ammo_events_detected") == n and step.get("swallow_rate") == 0
                and len(step.get("video_sha256", "")) == 64)

    # 只接受独立长序列复测通过、且从该档起所有较慢扫频均零吞枪的档位。
    steps = sorted(steps, key=lambda s: s["commanded_interval_ms"])
    retest_by_ms = {s["commanded_interval_ms"]: s for s in retest_steps or []}
    if len(retest_by_ms) != len(retest_steps or []):
        return {}
    zero_swallow = [s for s in steps if complete(s, 6)]
    for idx, candidate in enumerate(steps):
        rt = retest_by_ms.get(candidate["commanded_interval_ms"])
        if (rt and complete(rt, 7) and rt["shots_commanded"] > candidate["shots_commanded"]
                and rt["weapon"] == candidate["weapon"] and rt["video_sha256"] != candidate["video_sha256"]
                and all(complete(later, 6) for later in steps[idx:])):
            min_step = candidate
            break
    else:
        return {}

    ammo_stats = min_step.get("ammo_interval_stats") or {}
    cmd_min = int(min_step.get("commanded_interval_ms", 0))
    measured_p50 = ammo_stats.get("p50_ms")
    measured_p95 = ammo_stats.get("p95_ms")
    rt_min = retest_by_ms.get(cmd_min)
    rt_stats = (rt_min.get("ammo_interval_stats") or {}) if rt_min else {}

    # 较慢点射参考档按零吞枪和时间筛选，不能据此确定散布恢复。
    tap_candidates = [s for s in zero_swallow if int(s.get("commanded_interval_ms", 0)) >= max(cmd_min * 2.2, 260)]
    tap_step = tap_candidates[0] if tap_candidates else (zero_swallow[-1] if zero_swallow else min_step)
    tap_stats = tap_step.get("ammo_interval_stats") or {}

    return {
        "min_cycle_ms": cmd_min,
        "min_cycle_measured_p50_ms": measured_p50,
        "min_cycle_measured_p95_ms": measured_p95,
        "min_cycle_sample_count": int(min_step.get("ammo_events_detected", 0)),
        "min_cycle_swallow_rate": float(min_step.get("swallow_rate", 1.0)),
        "min_cycle_video_sha256": min_step.get("video_sha256", ""),
        "retest_shots_commanded": int(rt_min.get("shots_commanded", 0)) if rt_min else None,
        "retest_sample_count": int(rt_min.get("ammo_events_detected", 0)) if rt_min else None,
        "retest_swallow_rate": float(rt_min.get("swallow_rate", 1.0)) if rt_min else None,
        "retest_measured_p50_ms": rt_stats.get("p50_ms") if rt_min else None,
        "retest_measured_p95_ms": rt_stats.get("p95_ms") if rt_min else None,
        "retest_video_sha256": rt_min.get("video_sha256", "") if rt_min else None,
        "accurate_tap_interval_ms": int(tap_step.get("commanded_interval_ms", cmd_min)),
        "accurate_tap_measured_p50_ms": tap_stats.get("p50_ms"),
        "accurate_tap_measured_p95_ms": tap_stats.get("p95_ms"),
        "accurate_tap_sample_count": int(tap_step.get("ammo_events_detected", 0)),
        "accurate_tap_swallow_rate": float(tap_step.get("swallow_rate", 1.0)),
        "accurate_tap_video_sha256": tap_step.get("video_sha256", ""),
        "sweep_steps": [
            {
                "commanded_interval_ms": int(s.get("commanded_interval_ms", 0)),
                "shots_commanded": int(s.get("shots_commanded", 0)),
                "ammo_events_detected": int(s.get("ammo_events_detected", 0)),
                "swallow_rate": float(s.get("swallow_rate", 1.0)),
                "ammo_p50_ms": (s.get("ammo_interval_stats") or {}).get("p50_ms"),
                "ammo_p95_ms": (s.get("ammo_interval_stats") or {}).get("p95_ms"),
                "video_sha256": s.get("video_sha256", ""),
            }
            for s in steps
        ],
        "retest_steps": [
            {
                "commanded_interval_ms": int(s.get("commanded_interval_ms", 0)),
                "shots_commanded": int(s.get("shots_commanded", 0)),
                "ammo_events_detected": int(s.get("ammo_events_detected", 0)),
                "swallow_rate": float(s.get("swallow_rate", 1.0)),
                "ammo_p50_ms": (s.get("ammo_interval_stats") or {}).get("p50_ms"),
                "ammo_p95_ms": (s.get("ammo_interval_stats") or {}).get("p95_ms"),
                "video_sha256": s.get("video_sha256", ""),
            }
            for s in (retest_steps or [])
        ],
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--evidence-dir", type=Path, required=True)
    ap.add_argument("--source-dir", type=Path, help="复算时保留原始录像根目录")
    ap.add_argument("--retest-dir", type=Path, default=None)
    ap.add_argument("--out-json", type=Path, required=True)
    ap.add_argument("--out-csv", type=Path, default=None)
    ap.add_argument("--task-id", default="XEN-WEAPON-INTERVAL-20261222-001")
    args = ap.parse_args()

    retest_dir = args.retest_dir if args.retest_dir else (args.evidence_dir / "retest_min_cycle")
    weapons_out = {}
    csv_rows = []
    for gsi_name, canonical, category in TARGET_WEAPONS:
        steps = load_step_analyses(args.evidence_dir / canonical)
        retest_steps = load_step_analyses(retest_dir / canonical) if retest_dir.exists() else []
        if any(s.get("weapon") != gsi_name for s in steps + retest_steps):
            raise ValueError(f"证据目录含其他武器 {canonical}")
        metrics = pick_metrics(steps, retest_steps)
        if not metrics:
            print(f"[WARN] {gsi_name} ({canonical}) 无有效扫频数据", file=sys.stderr)
            continue
        weapons_out[gsi_name] = {
            "weapon_id": gsi_name,
            "canonical_id": canonical,
            "category": category,
            **metrics,
        }
        for kind, s_list in (("sweep", steps), ("retest", retest_steps)):
            for s in s_list:
                st = s.get("ammo_interval_stats") or {}
                csv_rows.append([
                    kind, gsi_name, canonical, category,
                    s.get("commanded_interval_ms"), s.get("shots_commanded"),
                    s.get("ammo_events_detected"), s.get("swallow_rate"),
                    st.get("p50_ms"), st.get("p95_ms"), s.get("video_sha256", ""),
                ])

    if len(weapons_out) != len(TARGET_WEAPONS):
        print("缺少独立长序列零吞枪复测，保留原文件", file=sys.stderr)
        return 2
    payload = {
        "schema_version": 1,
        "task_id": args.task_id,
        "source": "cs2-dust2-kmbox-120fps-sweep-20261222",
        "evidence_dir": str(args.source_dir or args.evidence_dir.resolve()),
        "weapon_count": len(weapons_out),
        "weapons": weapons_out,
    }
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.out_csv:
        import csv as csv_mod
        args.out_csv.parent.mkdir(parents=True, exist_ok=True)
        with args.out_csv.open("w", encoding="utf-8", newline="") as f:
            w = csv_mod.writer(f)
            w.writerow([
                "phase", "weapon_id", "canonical_id", "category", "commanded_interval_ms",
                "shots_commanded", "ammo_events_detected", "swallow_rate", "ammo_p50_ms",
                "ammo_p95_ms", "video_sha256",
            ])
            w.writerows(csv_rows)
    print(f"[SUMMARY] 已写入 {args.out_json} ({len(weapons_out)}/{len(TARGET_WEAPONS)} 把武器)")
    for gsi_name, w in weapons_out.items():
        rt_info = (
            f"retest({w['retest_sample_count']}/{w['retest_shots_commanded']}, "
            f"swallow={w['retest_swallow_rate']:.2%}, p50={w['retest_measured_p50_ms']})"
            if w["retest_shots_commanded"] is not None else "no-retest"
        )
        print(
            f"  {w['canonical_id']:8s} min_cycle={w['min_cycle_ms']:3d}ms "
            f"(p50={w['min_cycle_measured_p50_ms']}, p95={w['min_cycle_measured_p95_ms']}, "
            f"swallow={w['min_cycle_swallow_rate']:.2%}) | {rt_info} | "
            f"tap={w['accurate_tap_interval_ms']:3d}ms (p50={w['accurate_tap_measured_p50_ms']})"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
