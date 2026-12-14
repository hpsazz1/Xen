#!/usr/bin/env python3
"""从本地 CS2 出生点 cfg 生成雷达出生点表。

数据来源由调用方显式传入本地目录（例如社区跑图 cfg 的 spawn/ 目录）；
脚本只读 cfg，不联网、不改源文件。坐标作为事实数据写入 cache/radar/spawns.json，
不复制任何地图图像。by-map 的 spawn_priority/position 是投掷站位，不是出生点，
因此不能用于本表；本表只服务出生点徽标和两点标定的已知世界坐标。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import tempfile
from pathlib import Path

SCHEMA_VERSION = 1
ALIAS = re.compile(r'^\s*alias\s+"(?P<alias>CT\d+|T\d+)"\s+"(?P<command>[^"]*)"', re.IGNORECASE)
POSITION = re.compile(r"(?:setpos|setpos_exact)\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)")
ANGLES = re.compile(r"setang\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)")


def parse_cfg(path: Path) -> dict[str, dict[str, dict]]:
    result: dict[str, dict[str, dict]] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = ALIAS.match(line)
        if not match:
            continue
        alias = match.group("alias").upper()
        command = match.group("command")
        position = POSITION.search(command)
        if not position:
            continue
        team = "CT" if alias.startswith("CT") else "T"
        slot = int(alias[2:] if team == "CT" else alias[1:])
        if slot <= 0 or slot > 32:
            continue
        angles = ANGLES.search(command)
        entry = {
            "x": float(position.group(1)),
            "y": float(position.group(2)),
            "z": float(position.group(3)),
            "samples": 1,
            "verified": False,
            "confidence": "low",
            "source": "practice-cfg",
        }
        if angles:
            entry["yaw"] = float(angles.group(1))
            entry["pitch"] = float(angles.group(2))
        result.setdefault(team, {})[str(slot)] = entry
    return result


def load_existing(path: Path) -> dict:
    if not path.exists():
        return {}
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return document.get("maps", {}) if isinstance(document, dict) else {}


def merge(existing: dict, generated: dict) -> dict:
    """已人工验证的号位保留原坐标；未验证号位用 cfg 坐标重建。"""
    result: dict[str, dict[str, dict]] = {}
    for map_name in sorted(set(existing) | set(generated)):
        teams: dict[str, dict[str, dict]] = {}
        for team in ("CT", "T"):
            current = existing.get(map_name, {}).get(team, {})
            incoming = generated.get(map_name, {}).get(team, {})
            if not current and not incoming:
                continue
            slots: dict[str, dict] = {}
            for slot in sorted(set(current) | set(incoming), key=lambda value: int(value)):
                old = current.get(slot, {})
                if old.get("verified") is True:
                    slots[slot] = old
                elif slot in incoming:
                    slots[slot] = incoming[slot]
                else:
                    slots[slot] = old
            teams[team] = slots
        if teams:
            result[map_name] = teams
    return result


def write_json(path: Path, document: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(document, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def run(source: Path, output: Path) -> int:
    cfgs = sorted(source.glob("*.cfg"))
    if not cfgs:
        print(f"[失败] 源目录没有 .cfg：{source}")
        return 1
    generated: dict[str, dict] = {}
    for cfg in cfgs:
        teams = parse_cfg(cfg)
        if teams:
            generated[cfg.stem.lower()] = teams
    if not generated:
        print("[失败] 没有解析到任何 CT#/T# 出生点")
        return 1
    target = output / "spawns.json"
    merged = merge(load_existing(target), generated)
    document = {
        "schema_version": SCHEMA_VERSION,
        "note": "坐标来自社区跑图出生点cfg，未经游戏内逐号位人工验证；verified=true 需用户手动确认。",
        "source": "local-practice-cfg",
        "maps": merged,
    }
    write_json(target, document)
    total = sum(len(slots) for teams in merged.values() for slots in teams.values())
    print(f"已写入 {target}：{len(merged)} 图、{total} 个出生点")
    for map_name in sorted(merged):
        counts = {team: len(merged[map_name].get(team, {})) for team in ("CT", "T")}
        print(f"  {map_name}: CT {counts['CT']} / T {counts['T']}")
    verified = sum(1 for teams in merged.values() for slots in teams.values()
                   for entry in slots.values() if entry.get("verified") is True)
    print(f"已人工验证号位：{verified}（未验证号位按低置信输出）")
    return 0


def self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="xen-spawn-") as directory:
        root = Path(directory)
        source = root / "spawn"
        source.mkdir()
        (source / "mirage.cfg").write_text(
            'alias "CT1" "setpos_exact -1776 -1976 -240;setang 0 331 0;say ct1"\n'
            'alias "CT2" "setpos_exact -1776 -1800 -240;setang 0 36 0"\n'
            'alias "T1" "setpos_exact 1296 -352 -144;setang 0 227 0"\n'
            'alias "T2" "setpos_exact 1296 32 -144"\n',
            encoding="utf-8")
        output = root / "out"
        if run(source, output) != 0:
            print("[失败] 自测首次导入失败")
            return 1
        document = json.loads((output / "spawns.json").read_text(encoding="utf-8"))
        maps = document["maps"]["mirage"]
        checks = [
            maps["CT"]["1"]["x"] == -1776 and maps["CT"]["1"]["y"] == -1976,
            maps["CT"]["1"]["yaw"] == 0 and maps["CT"]["1"]["pitch"] == 331,
            maps["T"]["2"]["x"] == 1296 and "yaw" not in maps["T"]["2"],
            maps["T"]["1"]["verified"] is False and maps["T"]["1"]["confidence"] == "low",
        ]
        if not all(checks):
            print("[失败] 自测解析/字段不符合预期")
            return 1
        maps["T"]["1"]["verified"] = True
        maps["T"]["1"]["x"] = 9999
        (output / "spawns.json").write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
        if run(source, output) != 0:
            print("[失败] 自测二次导入失败")
            return 1
        merged = json.loads((output / "spawns.json").read_text(encoding="utf-8"))["maps"]["mirage"]
        if merged["T"]["1"]["x"] != 9999 or merged["T"]["1"]["verified"] is not True:
            print("[失败] 自测未保留已人工验证坐标")
            return 1
    print("自测通过：解析 CT#/T#、setpos_exact、缺失 setang、已验证坐标保留")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="从本地出生点 cfg 生成 cache/radar/spawns.json")
    parser.add_argument("--source", type=Path, help="包含 <map>.cfg 的目录")
    parser.add_argument("--output", type=Path, default=Path("cache/radar"), help="输出目录（默认 cache/radar）")
    parser.add_argument("--self-test", action="store_true", help="使用临时夹具自测，不读写真实目录")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.source:
        parser.error("需要 --source 或 --self-test")
    if not args.source.is_dir():
        print(f"[失败] 源目录不存在：{args.source}")
        return 1
    return run(args.source, args.output)


if __name__ == "__main__":
    sys.exit(main())
