#!/usr/bin/env python3
"""从 CS2 overview radar_info 生成雷达初始两点标定（可选回退）。

overview 给出世界坐标与 1024 雷达图的线性关系：
  overview_px = (world_x - pos_x) / scale
  overview_py = (pos_y - world_y) / scale
雷达面板显示整张 overview 时，面板像素 = overview_px * 面板边长 / 1024。
因此 a = 面板边长/(1024*scale)、b = -pos_x*a、c = -a、d = pos_y*a。

生成结果只是“初始/交叉校验”标定，未经过游戏内两点实测；用户仍应逐图做
两点标定，脚本不会覆盖已有 verified=true 的标定。只读本地 txt，不联网。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

NUMBER = re.compile(r'"(?P<key>pos_x|pos_y|scale)"\s+"(?P<value>-?\d+(?:\.\d+)?)"')
DEFAULT_FINGERPRINT = "2560x1440;roi=10,10,479,479;hud=1.25;scale=0.40"


def parse_radar_info(text: str) -> dict | None:
    values = {match.group("key"): float(match.group("value")) for match in NUMBER.finditer(text)}
    if not all(key in values for key in ("pos_x", "pos_y", "scale")):
        return None
    if values["scale"] <= 0:
        return None
    return values


def calibrate(values: dict, panel: int) -> dict:
    a = panel / (1024.0 * values["scale"])
    return {
        "a": a,
        "b": -values["pos_x"] * a,
        "c": -a,
        "d": values["pos_y"] * a,
        "residual_px": 0.0,
        "valid": True,
        "verified": False,
        "source": "overview-radar-info",
    }


def merge(existing: dict, generated: dict) -> dict:
    result = dict(existing)
    for map_name, entry in generated.items():
        old = result.get(map_name, {})
        # 已人工验证或游戏内两点标定的条目优先，不被 overview 覆盖。
        if old.get("verified") is True or old.get("source") == "in-game-2point":
            continue
        result[map_name] = entry
    return result


def write_json(path: Path, document: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(document, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def run(source: Path, output: Path, panel: int, fingerprint: str) -> int:
    files = sorted(source.glob("de_*.txt"))
    if not files:
        print(f"[失败] 源目录没有 de_*.txt：{source}")
        return 1
    generated = {}
    for path in files:
        values = parse_radar_info(path.read_text(encoding="utf-8", errors="replace"))
        if not values:
            print(f"  跳过（缺 pos_x/pos_y/scale）：{path.name}")
            continue
        entry = calibrate(values, panel)
        entry["hud_fingerprint"] = fingerprint
        generated[path.stem] = entry
    if not generated:
        print("[失败] 没有解析到任何 overview 标定")
        return 1
    target = output / "calibrations.json"
    existing = {}
    if target.exists():
        try:
            document = json.loads(target.read_text(encoding="utf-8"))
            existing = document.get("calibrations", {}) if isinstance(document, dict) else {}
        except (OSError, ValueError):
            existing = {}
    merged = merge(existing, generated)
    write_json(target, {
        "schema_version": 1,
        "note": "overview 初始标定，未游戏内实测；以 [radar] hud_fingerprint 变更即失效。",
        "calibrations": merged,
    })
    print(f"已写入 {target}：{len(merged)} 图")
    for map_name in sorted(merged):
        item = merged[map_name]
        print(f"  {map_name}: a={item['a']:.6f} c={item['c']:.6f} source={item.get('source','?')}")
    return 0


def self_test() -> int:
    text = '"de_mirage"\n{\n "pos_x" "-3230"\n "pos_y" "1713"\n "scale" "5.00"\n}\n'
    values = parse_radar_info(text)
    if not values:
        print("[失败] 自测解析失败"); return 1
    entry = calibrate(values, 479)
    if abs(entry["a"] - 479 / (1024 * 5.0)) > 1e-12 or entry["c"] >= 0 or entry["b"] <= 0 or entry["d"] <= 0:
        print("[失败] 自测公式/符号不符"); return 1
    if merge({"de_mirage": {"verified": True, "a": 1}}, {"de_mirage": entry})["de_mirage"]["a"] != 1:
        print("[失败] 自测未保留已人工验证标定"); return 1
    print("自测通过：overview 解析、轴对齐符号、已人工验证标定保留")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="从 overview radar_info 生成 cache/radar/calibrations.json")
    parser.add_argument("--source", type=Path, help="包含 de_*.txt 的目录")
    parser.add_argument("--output", type=Path, default=Path("cache/radar"), help="输出目录（默认 cache/radar）")
    parser.add_argument("--panel", type=int, default=479, help="雷达面板边长（默认479）")
    parser.add_argument("--hud-fingerprint", default=DEFAULT_FINGERPRINT)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.source:
        parser.error("需要 --source 或 --self-test")
    if not args.source.is_dir():
        print(f"[失败] 源目录不存在：{args.source}")
        return 1
    return run(args.source, args.output, args.panel, args.hud_fingerprint)


if __name__ == "__main__":
    sys.exit(main())
