#!/usr/bin/env python3
"""将人工复核通过的道具 plan_id 批量写入辅机 review-marks.json（mark=keep）。

默认只做预检，传 --apply 才写入；写前自动备份原文件并原子替换。
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shutil
import tempfile

DEFAULT_GRENADE_ROOT = Path(r"\\192.168.3.20\XenLab$\releases\Xen-current\cache\grenade")


def apply_marks(grenade_root: Path, plan_ids: list[str], *, apply: bool = False) -> dict:
    marks_path = grenade_root / "review-marks.json"
    plans_dir = grenade_root / "plans"
    marks_doc = json.loads(marks_path.read_text(encoding="utf-8-sig"))
    marks = marks_doc.setdefault("marks", {})
    now_iso = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    added: list[str] = []
    updated: list[str] = []
    missing: list[str] = []
    unchanged: list[str] = []

    for raw in plan_ids:
        pid = str(raw).strip()
        if not pid:
            continue
        plan_file = plans_dir / pid
        if not plan_file.is_file():
            missing.append(pid)
            continue
        plan = json.loads(plan_file.read_text(encoding="utf-8-sig"))
        existing = marks.get(pid)
        if isinstance(existing, dict) and existing.get("mark") == "keep":
            unchanged.append(pid)
            continue
        entry = {
            "map": str(plan.get("map") or ""),
            "mark": "keep",
            "name": str(plan.get("name") or ""),
            "name_zh": str(plan.get("name_zh") or plan.get("name") or ""),
            "team": str(plan.get("team") or ""),
            "updated_at": now_iso,
        }
        if existing is None:
            added.append(pid)
        else:
            updated.append(pid)
        marks[pid] = entry

    backup_path = None
    if apply and (added or updated):
        marks_doc["updated_at"] = now_iso
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        backup_path = grenade_root / f"review-marks.json.bak-expand-{stamp}"
        shutil.copy2(marks_path, backup_path)
        payload = json.dumps(marks_doc, ensure_ascii=False, indent=2) + "\n"
        fd, tmp_name = tempfile.mkstemp(prefix="xrm_", suffix=".json", dir=str(grenade_root))
        try:
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(payload)
            os.replace(tmp_name, marks_path)
        except Exception:
            Path(tmp_name).unlink(missing_ok=True)
            raise

    return {
        "apply": apply,
        "added": len(added),
        "updated": len(updated),
        "unchanged": len(unchanged),
        "missing": missing,
        "backup": str(backup_path) if backup_path else None,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path, help="包含 approved_plan_ids 数组的 JSON 文件")
    parser.add_argument("--grenade-root", type=Path, default=DEFAULT_GRENADE_ROOT)
    parser.add_argument("--apply", action="store_true", help="确认写入辅机 review-marks.json")
    args = parser.parse_args(argv)

    raw = json.loads(args.input.read_text(encoding="utf-8-sig"))
    if isinstance(raw, dict):
        plan_ids = list(raw.get("approved_plan_ids") or raw.get("plan_ids") or [])
    elif isinstance(raw, list):
        plan_ids = list(raw)
    else:
        raise ValueError("输入 JSON 必须为 plan_id 数组或包含 approved_plan_ids 的对象")

    res = apply_marks(args.grenade_root, plan_ids, apply=args.apply)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
