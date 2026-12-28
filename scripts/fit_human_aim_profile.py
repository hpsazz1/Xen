#!/usr/bin/env python3
"""持续人手鼠标轨迹运动学拟合与辅机 Aim 参数自动更新工具。

从 <辅机或本地>/cache/human-motion/strokes-*.jsonl 读取纯人手自由瞄准轨迹，
提取个人拉枪的 240Hz 等效峰值速度、起手加速斜率（slew rate）、起手爬坡时长与末端减速阻尼，
拟合出安全夹紧后的个人运动学配置并落盘 profile.json；可选 --apply-aux 备份并原子更新辅机 config.ini。
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
from pathlib import Path
import shutil
import subprocess
import sys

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

    # 展开时间轴（ms）与瞬时步长
    t_ms = 0.0
    pts: list[tuple[float, float]] = []
    for item in samples:
        if not isinstance(item, list) or len(item) != 3:
            continue
        dt_us, dx, dy = item
        t_ms += max(0.0, float(dt_us)) / 1000.0
        dist = math.hypot(float(dx), float(dy))
        pts.append((t_ms, dist))
    if len(pts) < 8 or pts[-1][0] < 35.0:
        return None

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
    # Aim 中 output_slew_step = output_slew_counts_per_second * dt，用于限制相邻两帧步长增量，
    # 因此真实量纲即为 v_peak_4ms / (t_peak_ms / 1000)，不得再乘以帧率 240Hz。
    t_accel_s = max(0.015, t_peak_ms / 1000.0)
    slew_cps = v_peak_4ms / t_accel_s

    # 末端减速占比：峰值之后的减速平滑度
    decel_ms = max(1.0, total_t - t_peak_ms)
    decel_ratio = decel_ms / max(1.0, total_t)

    # 10 段归一化速度包络（供可视化与长期轨迹演进对比）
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
        "straightness": straightness,
        "v_peak_4ms": v_peak_4ms,
        "t_peak_ms": t_peak_ms,
        "slew_cps": slew_cps,
        "decel_ratio": decel_ratio,
        "envelope": envelope,
    }


def fit_profile(motion_dir: Path) -> dict:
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
            "schema": 1,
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

    # 按安全边界映射为 Xen [aim] 运动学参数：
    # 实测 240Hz 下 slew 过低（~250）会导致压枪扫射与 AD 急停横移时跟枪滞后；
    # 取 ROI 起手斜率的 2.8 倍响应系数并夹紧在 [480, 960]（240Hz 单帧增量 2.0~4.0 counts，约 12~16ms 丝滑达峰），
    # 兼顾扫射锁头跟手度与无首帧瞬跳手感。
    max_counts = round(clamp(percentile(v_peaks, 0.70), 7.5, 10.0), 2)
    transition_ms = round(clamp(percentile(t_peaks, 0.50), 25.0, 85.0), 1)
    slew = round(clamp(percentile(slews, 0.85) * 2.8, 480.0, 960.0), 1)
    # 末端减速占比越高（越柔和），smoothing 越低；反之越跟手
    decel_p50 = percentile(decels, 0.50)
    smoothing = round(clamp(0.68 - decel_p50 * 0.45, 0.28, 0.58), 3)

    mean_env = [
        round(sum(x["envelope"][i] for x in parsed) / len(parsed), 4)
        for i in range(10)
    ]

    return {
        "schema": 1,
        "updated_at_utc": datetime.now(timezone.utc).isoformat(),
        "source_dir": str(motion_dir),
        "files_scanned": len(files),
        "raw_strokes": raw_lines,
        "valid_strokes": len(parsed),
        "ready_to_apply": len(parsed) >= 30,
        "metrics": {
            "v_peak_4ms_p50": round(percentile(v_peaks, 0.50), 2),
            "v_peak_4ms_p85": round(percentile(v_peaks, 0.85), 2),
            "t_peak_ms_p50": round(percentile(t_peaks, 0.50), 1),
            "decel_ratio_p50": round(decel_p50, 3),
            "normalized_velocity_envelope_10bins": mean_env,
        },
        "recommended_aim_config": {
            "max_counts_per_frame": max_counts,
            "smoothing": smoothing,
            "target_transition_ms": transition_ms,
            "output_slew_counts_per_second": slew,
        },
    }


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
    config_path.write_bytes(new_bytes)
    after_sha = hashlib.sha256(config_path.read_bytes()).hexdigest().lower()
    return before_sha, after_sha, backup


def run_self_test() -> int:
    # 生成 40 条合成 Minimum-Jerk 钟形速度曲线人手轨迹进行端到端自检
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        f = d / "strokes-20261226.jsonl"
        lines = []
        for k in range(40):
            # 160ms 总时长，总位移 180 counts，240Hz (4167us) 采样
            n = 38
            total_disp = 160.0 + (k % 5) * 15.0
            samples = []
            prev_s = 0.0
            total_c = 0.0
            net_x = 0
            for i in range(n):
                tau = (i + 1) / n
                # Minimum-jerk position: 10*t^3 - 15*t^4 + 6*t^5
                s = total_disp * (10 * tau**3 - 15 * tau**4 + 6 * tau**5)
                dx = int(round(s - prev_s))
                prev_s += dx
                net_x += dx
                total_c += abs(dx)
                samples.append([0 if i == 0 else 4167, dx, 0])
            lines.append(json.dumps({
                "ts": 1798284000 + k,
                "dur_ms": (n - 1) * 4.167,
                "total": total_c,
                "net": abs(net_x),
                "n": len(samples),
                "s": samples,
            }))
        f.write_text("\n".join(lines) + "\n", encoding="utf-8")
        prof = fit_profile(d)
        assert prof["valid_strokes"] == 40, f"expected 40, got {prof['valid_strokes']}"
        assert prof["ready_to_apply"] is True
        rec = prof["recommended_aim_config"]
        assert 7.5 <= rec["max_counts_per_frame"] <= 10.0
        assert 0.28 <= rec["smoothing"] <= 0.58
        assert 25.0 <= rec["target_transition_ms"] <= 85.0
        assert 480.0 <= rec["output_slew_counts_per_second"] <= 960.0
        print("SELF-TEST PASS:", json.dumps(rec, ensure_ascii=False))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="人手鼠标轨迹运动学拟合与辅机更新工具")
    parser.add_argument("--input-dir", type=Path, default=AUX_MOTION_DIR_DEFAULT,
                        help="strokes-*.jsonl 所在目录（默认辅机 cache/human-motion）")
    parser.add_argument("--config", type=Path, default=AUX_CONFIG_DEFAULT,
                        help="目标 config.ini 路径")
    parser.add_argument("--min-strokes", type=int, default=30,
                        help="允许写入配置的最少有效轨迹条数（默认 30）")
    parser.add_argument("--apply-aux", action="store_true",
                        help="将拟合参数备份并写入辅机 config.ini，同时优雅重启辅机生效")
    parser.add_argument("--self-test", action="store_true", help="运行合成 Minimum-Jerk 自检")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    profile = fit_profile(args.input_dir)
    if args.input_dir.exists():
        (args.input_dir / "profile.json").write_text(
            json.dumps(profile, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
    print(json.dumps(profile, ensure_ascii=False, indent=2))

    if args.apply_aux:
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
