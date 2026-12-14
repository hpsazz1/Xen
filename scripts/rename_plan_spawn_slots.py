#!/usr/bin/env python3
"""按实际出生点表重命名现役方案的前缀号位（T1/CT3...）。

背景：nades.ai 的 spawn_number_source 与游戏实际出生点顺序可能不同；本脚本以
cache/radar/spawns.json 的实际坐标为唯一真值，把方案名称前缀改为最近的号位，
并同步更新 references/<stem>/reference.json 中的 plan/aim_plan 名称，避免出现
两套号位规则。

只改名称，不改 setpos/setang、动作、参考图。默认 dry-run；--apply 才写回，
写回前把每个文件复制到 --backup 指定的独立目录。
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import sys
from pathlib import Path

PREFIX = re.compile(r"^(CT|T)\s*(\d+)(.*)$")
POSITION = re.compile(r"setpos\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)")


def normalize_map(value: str) -> str:
    value = value.strip().lower()
    return value[3:] if value.startswith("de_") else value


def read_json(path: Path) -> dict:
    with path.open(encoding="utf-8-sig") as handle:
        return json.load(handle)


def write_json(path: Path, document: dict) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    with temporary.open("w", encoding="utf-8", newline="\n") as handle:
        json.dump(document, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    os.replace(temporary, path)


def proposals(plans_root: Path, spawns: dict) -> tuple[list[dict], list[str]]:
    result: list[dict] = []
    warnings: list[str] = []
    maps = spawns.get("maps", {})
    for plan_path in sorted(plans_root.glob("*.json")):
        document = read_json(plan_path)
        name = document.get("name", "")
        match = PREFIX.match(name)
        if not match:
            continue
        team, old_slot, suffix = match.group(1), int(match.group(2)), match.group(3)
        notes = document.get("notes", "")
        position = POSITION.search(notes) if isinstance(notes, str) else None
        if not position:
            warnings.append(f"{plan_path.name}: 缺少 setpos，跳过")
            continue
        x, y = float(position.group(1)), float(position.group(2))
        map_name = normalize_map(str(document.get("map", "")))
        slots = maps.get(map_name, {}).get(team, {})
        if not slots:
            warnings.append(f"{plan_path.name}: 出生点表没有 {map_name}/{team}，跳过")
            continue
        candidates = sorted(
            (math.hypot(float(point["x"]) - x, float(point["y"]) - y), int(slot))
            for slot, point in slots.items()
        )
        distance, new_slot = candidates[0]
        if distance > 80:
            warnings.append(f"{plan_path.name}: 距最近号位 {distance:.1f}u，跳过")
            continue
        if new_slot == old_slot:
            continue
        result.append({
            "path": plan_path,
            "old_name": name,
            "new_name": f"{team}{new_slot}{suffix}",
            "map": map_name,
            "team": team,
            "old_slot": old_slot,
            "new_slot": new_slot,
            "distance": distance,
        })
    return result, warnings


def check_collisions(all_plans: list[dict], changes: list[dict]) -> list[str]:
    collisions: list[str] = []
    changed = {item["path"].name: item["new_name"] for item in changes}
    keys: dict[tuple[str, str, str], list[str]] = {}
    for document, filename in all_plans:
        name = changed.get(filename, document.get("name", ""))
        key = (str(document.get("map", "")), str(document.get("team", "")), name)
        keys.setdefault(key, []).append(filename)
    for (map_name, team, name), files in keys.items():
        if len(files) > 1:
            collisions.append(f"{map_name}/{team}/{name}: {', '.join(files)}")
    return collisions


def apply(plans_root: Path, changes: list[dict], backup: Path) -> None:
    backup.mkdir(parents=True, exist_ok=True)
    for item in changes:
        plan_path: Path = item["path"]
        relative = Path("plans") / plan_path.name
        (backup / relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(plan_path, backup / relative)
        document = read_json(plan_path)
        document["name"] = item["new_name"]
        write_json(plan_path, document)
        reference_path = plans_root.parent / "references" / plan_path.stem / "reference.json"
        if not reference_path.exists():
            print(f"  警告：{reference_path} 不存在，只改方案名称")
            continue
        reference_relative = Path("references") / plan_path.stem / "reference.json"
        (backup / reference_relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(reference_path, backup / reference_relative)
        reference = read_json(reference_path)
        for key in ("plan", "aim_plan"):
            value = reference.get(key)
            if isinstance(value, dict) and value.get("name") == item["old_name"]:
                value["name"] = item["new_name"]
        write_json(reference_path, reference)


def self_test() -> int:
    import tempfile
    with tempfile.TemporaryDirectory(prefix="xen-plan-rename-") as directory:
        root = Path(directory)
        plans = root / "plans"
        references = root / "references" / "p1"
        plans.mkdir(); references.mkdir(parents=True)
        plan = {"name": "T1 测试烟", "map": "de_mirage", "team": "T",
                "notes": "setpos 1216 -115 -144; setang 0 0 0"}
        write_json(plans / "p1.json", plan)
        write_json(references / "reference.json", {"plan": plan, "aim_plan": plan})
        spawns = {"maps": {"mirage": {"T": {"4": {"x": 1216, "y": -115, "z": -144}}}}}
        changes, warnings = proposals(plans, spawns)
        if len(changes) != 1 or changes[0]["new_name"] != "T4 测试烟" or warnings:
            print(f"[失败] 自测提案不符: {changes} {warnings}"); return 1
        apply(plans, changes, root / "backup")
        updated = read_json(plans / "p1.json")
        reference = read_json(references / "reference.json")
        if updated["name"] != "T4 测试烟" or reference["plan"]["name"] != "T4 测试烟" or \
                reference["aim_plan"]["name"] != "T4 测试烟":
            print("[失败] 自测未同步方案/参考清单名称"); return 1
        if not (root / "backup" / "plans" / "p1.json").exists():
            print("[失败] 自测备份缺失"); return 1
    print("自测通过：按最近号位重命名、同步参考清单、写回备份")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="按 spawns.json 重命名现役方案号位前缀")
    parser.add_argument("--plans-root", type=Path, help="plans 目录（可 UNC）")
    parser.add_argument("--spawns", type=Path, default=Path("cache/radar/spawns.json"))
    parser.add_argument("--backup", type=Path, help="--apply 时必填的备份目录")
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.plans_root or not args.spawns:
        parser.error("需要 --plans-root 和 --spawns")
    spawns = read_json(args.spawns)
    changes, warnings = proposals(args.plans_root, spawns)
    all_plans = [(read_json(path), path.name) for path in sorted(args.plans_root.glob("*.json"))]
    collisions = check_collisions(all_plans, changes)
    for warning in warnings:
        print("警告：" + warning)
    for item in changes:
        print(f"{item['path'].name}: {item['old_name']} -> {item['new_name']} "
              f"({item['map']}/{item['team']}, 最近 {item['distance']:.1f}u)")
    print(f"共 {len(changes)} 条待重命名，冲突 {len(collisions)} 条")
    for collision in collisions:
        print("冲突：" + collision)
    if collisions:
        return 1
    if not args.apply:
        print("dry-run：未写回；确认后加 --apply --backup <目录>")
        return 0
    if not args.backup:
        print("[失败] --apply 需要 --backup")
        return 1
    apply(args.plans_root, changes, args.backup)
    print(f"已写回 {len(changes)} 条；备份：{args.backup}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
