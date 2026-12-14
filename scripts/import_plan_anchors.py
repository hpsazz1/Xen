#!/usr/bin/env python3
"""把现役方案 setpos/setang 合并进雷达 anchors.json。

附近推荐应优先显示现役方案，而不是 by-map 的投掷站位参考。脚本只读 plans 与
references，保留 anchors.json 中 source != "plan" 的条目，替换/追加 source="plan"
的条目；`verified` 取 reference.json 的 manual_throw_verified。

默认 dry-run；--apply 才写回，写回前备份 anchors.json。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
from pathlib import Path

POSITION = re.compile(r"setpos\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)")
ANGLES = re.compile(r"setang\s+(-?\d+(?:\.\d+)?)\s+(-?\d+(?:\.\d+)?)")
PREFIX = re.compile(r"^(CT|T)\s*(\d+)", re.IGNORECASE)


def read_json(path: Path) -> dict:
    with path.open(encoding="utf-8-sig") as handle:
        return json.load(handle)


def write_json(path: Path, document: dict) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    with temporary.open("w", encoding="utf-8", newline="\n") as handle:
        json.dump(document, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    os.replace(temporary, path)


def build_plan_anchors(plans_root: Path, references_root: Path) -> tuple[list[dict], list[str]]:
    anchors: list[dict] = []
    warnings: list[str] = []
    for plan_path in sorted(plans_root.glob("*.json")):
        plan = read_json(plan_path)
        notes = plan.get("notes", "")
        position = POSITION.search(notes) if isinstance(notes, str) else None
        if not position:
            continue
        stem = plan_path.stem
        reference_path = references_root / stem / "reference.json"
        reference = read_json(reference_path) if reference_path.exists() else {}
        name = str(plan.get("name", ""))
        team = str(plan.get("team", ""))
        prefix = PREFIX.match(name)
        if not team and prefix:
            team = prefix.group(1).upper()
        slot = int(prefix.group(2)) if prefix else 0
        angles = ANGLES.search(notes) if isinstance(notes, str) else None
        anchor = {
            "id": "plan:" + stem,
            "source": "plan",
            "plan_id": plan_path.name,
            "map": str(plan.get("map", "")),
            "team": team,
            "x": float(position.group(1)),
            "y": float(position.group(2)),
            "z": float(position.group(3)),
            "spawn_slot": slot,
            "utility_type": "",
            "spawn_priority": None,
            "destination_name": name,
            "verification": "manual_throw_verified" if reference.get("manual_throw_verified") is True
                            else "unverified",
            "verified": reference.get("manual_throw_verified") is True,
            "valid": True,
        }
        if angles:
            anchor["yaw"] = float(angles.group(1))
            anchor["pitch"] = float(angles.group(2))
        anchors.append(anchor)
        if not reference_path.exists():
            warnings.append(f"{plan_path.name}: 没有 reference.json，按未验证导入")
    return anchors, warnings


def merge(existing: dict, plan_anchors: list[dict]) -> dict:
    kept = [item for item in existing.get("anchors", []) if item.get("source") != "plan"]
    result = {"schema_version": existing.get("schema_version", 1), "anchors": kept + plan_anchors}
    return result


def self_test() -> int:
    import tempfile
    with tempfile.TemporaryDirectory(prefix="xen-plan-anchors-") as directory:
        root = Path(directory)
        plans = root / "plans"; references = root / "references" / "p1"
        plans.mkdir(); references.mkdir(parents=True)
        plan = {"map": "de_mirage", "team": "T", "name": "T4 VIP烟",
                "notes": "setpos 1216 -115 -144; setang -137 0 0"}
        write_json(plans / "p1.json", plan)
        write_json(references / "reference.json", {"manual_throw_verified": True})
        anchors, warnings = build_plan_anchors(plans, root / "references")
        if len(anchors) != 1 or warnings:
            print(f"[失败] 自测方案锚点不符: {anchors} {warnings}"); return 1
        item = anchors[0]
        if item["source"] != "plan" or item["destination_name"] != "T4 VIP烟" or item["spawn_slot"] != 4 or \
                item["verified"] is not True or item["yaw"] != -137:
            print("[失败] 自测字段不符"); return 1
        merged = merge({"schema_version": 1, "anchors": [
            {"id": "old-plan", "source": "plan"}, {"id": "by-map", "source": "by-map"}]}, anchors)
        if len(merged["anchors"]) != 2 or merged["anchors"][-1]["source"] != "plan":
            print("[失败] 自测合并未替换旧 plan/保留 by-map"); return 1
    print("自测通过：现役方案锚点解析、manual_throw_verified、替换旧plan并保留by-map")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="合并现役方案锚点到 anchors.json")
    parser.add_argument("--plans-root", type=Path, help="plans 目录（可 UNC）")
    parser.add_argument("--references-root", type=Path, help="references 目录（可 UNC）")
    parser.add_argument("--anchors", type=Path, default=Path("cache/radar/anchors.json"))
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--backup", type=Path, help="--apply 的备份文件路径")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.plans_root or not args.references_root:
        parser.error("需要 --plans-root 和 --references-root")
    plan_anchors, warnings = build_plan_anchors(args.plans_root, args.references_root)
    for warning in warnings:
        print("警告：" + warning)
    if not plan_anchors:
        print("[失败] 没有解析到带 setpos 的方案")
        return 1
    existing = read_json(args.anchors)
    merged = merge(existing, plan_anchors)
    verified = sum(1 for item in plan_anchors if item["verified"])
    print(f"方案锚点 {len(plan_anchors)} 条（verified {verified}），"
          f"原锚点 {len(existing.get('anchors', []))} 条 -> {len(merged['anchors'])} 条")
    if not args.apply:
        print("dry-run：未写回；确认后加 --apply --backup <文件>")
        return 0
    if not args.backup:
        print("[失败] --apply 需要 --backup")
        return 1
    args.backup.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.anchors, args.backup)
    write_json(args.anchors, merged)
    print(f"已写回 {args.anchors}；备份 {args.backup}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
