#!/usr/bin/env python3
"""按同一识别算法并行复算扫频和复测，再走正式汇总入口。原始证据保持只读。"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import subprocess
import sys
import tempfile

from summarize_weapon_intervals import TARGET_WEAPONS


def rescore(pair):
    src, dst = pair
    videos = list((src / "rec").glob("*.mkv"))
    if len(videos) != 1:
        raise ValueError(f"需要唯一录像 {src}")
    name = next(gsi for gsi, canonical, _ in TARGET_WEAPONS if canonical == src.parent.name)
    subprocess.run([sys.executable, "-B", Path(__file__).with_name("analyze_weapon_intervals.py"),
                    "--video", videos[0], "--probe-report", src / "probe/result.json",
                    "--weapon", name, "--interval-ms", str(int(src.name[:-2])),
                    "--out-json", dst / "analysis.json", "--out-csv", dst / "analysis.csv"], check=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--evidence-dir", type=Path, required=True)
    ap.add_argument("--out-json", type=Path, required=True)
    ap.add_argument("--out-csv", type=Path, required=True)
    ap.add_argument("--workers", type=int, default=2, choices=range(1, 9))
    args = ap.parse_args()
    root = args.evidence_dir.resolve()
    temp = Path(__file__).resolve().parents[1] / "temp/XEN-WEAPON-INTERVAL-20261222-001"
    temp.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=temp) as scratch:
        tasks = [(step, Path(scratch) / step.relative_to(root))
                 for base in (root, root / "retest_min_cycle")
                 for _, canonical, _ in TARGET_WEAPONS
                 for step in (base / canonical).glob("*ms") if step.is_dir()]
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            list(pool.map(rescore, tasks))
        subprocess.run([sys.executable, "-B", Path(__file__).with_name("summarize_weapon_intervals.py"),
                        "--evidence-dir", scratch, "--source-dir", root, "--out-json", args.out_json,
                        "--out-csv", args.out_csv], check=True)


if __name__ == "__main__":
    main()
