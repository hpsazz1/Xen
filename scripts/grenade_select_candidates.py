#!/usr/bin/env python3
"""从辅机现存道具库中筛选五图高频核心增量点位（烟/火/闪）。

只读扫描辅机 cache/grenade/{plans,review-marks.json,references}，
按使用热度、确定性投法、与既有 keep 集合及已选条目空间/视角去重，
输出候选清单供训练模式批量采集与 KMBOX 画中画落点验证使用。
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import re
import sys

DEFAULT_GRENADE_ROOT = Path(r"\\192.168.3.20\XenLab$\releases\Xen-current\cache\grenade")
DEFAULT_OUTPUT = Path("temp/XEN-GRENADE-5MAP-EXPAND-20270102/candidates.json")

FIVE_MAPS = ("de_mirage", "de_dust2", "de_inferno", "de_ancient", "de_anubis")
SAFE_MOVEMENTS = frozenset({"原地投", "跳投", "W 跳投", "蹲投", "蹲跳投"})
DEFAULT_QUOTAS: dict[str, dict[str, int]] = {
    "de_mirage": {"smoke": 8, "molotov": 8, "flash": 8},
    "de_dust2": {"smoke": 8, "molotov": 8, "flash": 8},
    "de_inferno": {"smoke": 8, "molotov": 8, "flash": 8},
    "de_ancient": {"smoke": 8, "molotov": 8, "flash": 8},
    "de_anubis": {"smoke": 4, "molotov": 10, "flash": 10},
}

_NUMBER = r"-?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?"
_SETPOS_RE = re.compile(rf"setpos\s+({_NUMBER})\s+({_NUMBER})\s+({_NUMBER})")
_SETANG_RE = re.compile(rf"setang\s+({_NUMBER})\s+({_NUMBER})(?:\s+({_NUMBER}))?")


def parse_command_pose(command: str) -> tuple[list[float], list[float]] | None:
    if not command:
        return None
    pm = _SETPOS_RE.search(command)
    am = _SETANG_RE.search(command)
    if not pm or not am:
        return None
    pos = [float(pm.group(1)), float(pm.group(2)), float(pm.group(3))]
    pitch = float(am.group(1))
    yaw = float(am.group(2))
    roll = float(am.group(3)) if am.group(3) is not None else 0.0
    if not all(math.isfinite(v) for v in (*pos, pitch, yaw, roll)):
        return None
    return pos, [pitch, yaw, roll]


def classify_utility(plan: dict) -> str:
    text = f"{plan.get('name', '')} {plan.get('name_zh', '')}".lower()
    if "smoke" in text or "烟" in text:
        return "smoke"
    if "molotov" in text or "incendiary" in text or "燃烧" in text or "火" in text:
        return "molotov"
    if "flash" in text or "闪" in text:
        return "flash"
    if "he grenade" in text or "手雷" in text:
        return "he"
    return "other"


def angle_diff_deg(a: float, b: float) -> float:
    return abs(((a - b + 180.0) % 360.0) - 180.0)


def dist3(a: list[float], b: list[float]) -> float:
    return math.sqrt((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2)


def is_duplicate(candidate: dict, existing: list[dict], *, dist_thresh: float = 18.0, ang_thresh: float = 1.5) -> bool:
    for other in existing:
        if (other["map"] != candidate["map"]
                or other["team"] != candidate["team"]
                or other["utility"] != candidate["utility"]):
            continue
        if dist3(candidate["setpos"], other["setpos"]) >= dist_thresh:
            continue
        same_dest = (
            bool(candidate.get("destination_name"))
            and candidate["destination_name"].strip().lower() == str(other.get("destination_name", "")).strip().lower()
        )
        dp = abs(candidate["setang"][0] - other["setang"][0])
        dy = angle_diff_deg(candidate["setang"][1], other["setang"][1])
        same_ang = dp < ang_thresh and dy < ang_thresh
        if same_dest or same_ang:
            return True
    return False


def has_crouch(plan: dict) -> bool:
    if plan.get("crouch") is True:
        return True
    for act in plan.get("actions") or []:
        if (isinstance(act, dict)
                and act.get("type") == "key"
                and str(act.get("key", "")).upper() in ("CTRL", "LCTRL", "LEFT_CTRL")
                and int(act.get("start_ms", 1)) == 0):
            return True
    return False


def select_for_map(
    pool: list[dict],
    keep_items: list[dict],
    quota: dict[str, int],
) -> list[dict]:
    selected: list[dict] = []
    dedup_pool = list(keep_items)
    target_total = sum(quota.values())

    def pick_from_list(candidates: list[dict], need: int) -> int:
        added = 0
        # 优先在满足配额的同时尽量均衡 T/CT
        remaining = list(candidates)
        team_counts = Counter(x["team"] for x in selected)
        while added < need and remaining:
            preferred_team = "T" if team_counts["T"] <= team_counts["CT"] else "CT"
            chosen_idx = None
            # 先尝试在热度靠前里找平衡阵营（允许热度差不超过窗口）
            top_usage = remaining[0]["usage_count_3m"]
            for i, item in enumerate(remaining[:6]):
                if item["team"] == preferred_team and (top_usage - item["usage_count_3m"]) <= 15:
                    chosen_idx = i
                    break
            if chosen_idx is None:
                chosen_idx = 0
            cand = remaining.pop(chosen_idx)
            if is_duplicate(cand, dedup_pool):
                continue
            selected.append(cand)
            dedup_pool.append(cand)
            team_counts[cand["team"]] += 1
            added += 1
        return added

    leftovers: list[dict] = []
    by_util: dict[str, list[dict]] = defaultdict(list)
    for item in pool:
        by_util[item["utility"]].append(item)
    for u in by_util:
        by_util[u].sort(
            key=lambda x: (x["usage_count_3m"], x["recent_throws_30d"], 1 if x["has_standing"] else 0, x["plan_id"]),
            reverse=True,
        )

    for u in ("smoke", "molotov", "flash"):
        need = quota.get(u, 0)
        if need <= 0:
            continue
        got = pick_from_list(by_util[u], need)
        if got < need:
            # 记录未入选的同类
            pass
        picked_ids = {x["plan_id"] for x in selected}
        leftovers.extend(x for x in by_util[u] if x["plan_id"] not in picked_ids)

    if len(selected) < target_total and leftovers:
        leftovers.sort(
            key=lambda x: (x["usage_count_3m"], x["recent_throws_30d"], 1 if x["has_standing"] else 0, x["plan_id"]),
            reverse=True,
        )
        pick_from_list(leftovers, target_total - len(selected))

    # 排序：先 T 后 CT，再按道具类型与热度
    util_order = {"smoke": 0, "molotov": 1, "flash": 2}
    selected.sort(key=lambda x: (0 if x["team"] == "T" else 1, util_order.get(x["utility"], 9), -x["usage_count_3m"], x["plan_id"]))
    return selected


def build_candidates(grenade_root: Path, *, maps: tuple[str, ...] = FIVE_MAPS, quotas: dict[str, dict[str, int]] = DEFAULT_QUOTAS) -> dict:
    marks_path = grenade_root / "review-marks.json"
    marks_doc = json.loads(marks_path.read_text(encoding="utf-8-sig")) if marks_path.is_file() else {}
    marks = marks_doc.get("marks", {}) if isinstance(marks_doc, dict) else {}

    # 兼容旧 keep 方案未在 plan.json 中显式写入 team 的情况，从 station-radar.json 补查阵营用于去重
    radar_team_by_id: dict[str, str] = {}
    station_radar_path = grenade_root.parent / "radar" / "station-radar.json"
    if station_radar_path.is_file():
        try:
            sr_doc = json.loads(station_radar_path.read_text(encoding="utf-8-sig"))
            for _m_name, _teams in (sr_doc.get("maps") or {}).items():
                if not isinstance(_teams, dict):
                    continue
                for _t_name, _t_body in _teams.items():
                    if _t_name in ("T", "CT") and isinstance(_t_body, dict):
                        for _pid in (_t_body.get("plans") or {}):
                            radar_team_by_id[_pid] = _t_name
        except Exception:
            pass

    plans_dir = grenade_root / "plans"
    refs_dir = grenade_root / "references"

    keep_by_map: dict[str, list[dict]] = defaultdict(list)
    pool_by_map: dict[str, list[dict]] = defaultdict(list)
    stats_skip = Counter()

    for plan_file in sorted(plans_dir.glob("*.json")):
        plan_id = plan_file.name
        try:
            plan = json.loads(plan_file.read_text(encoding="utf-8-sig"))
        except Exception:
            stats_skip["bad_json"] += 1
            continue
        m = str(plan.get("map") or "")
        if m not in maps:
            continue
        mark_entry = marks.get(plan_id) or {}
        mark = mark_entry.get("mark", "")
        if mark == "remove":
            stats_skip["marked_remove"] += 1
            continue
        pose = parse_command_pose(str(plan.get("command") or ""))
        if not pose and mark == "keep":
            pose = parse_command_pose(str(plan.get("notes") or ""))
        if not pose:
            stats_skip["no_pose"] += 1
            continue
        pos, ang = pose
        team = str(plan.get("team") or "").upper()
        if team not in ("T", "CT") and mark == "keep":
            team = str(mark_entry.get("team") or radar_team_by_id.get(plan_id) or "").upper()
        if team not in ("T", "CT"):
            stats_skip["no_team"] += 1
            continue
        util = classify_utility(plan)
        if util not in ("smoke", "molotov", "flash"):
            stats_skip["other_utility"] += 1
            continue
        entry = {
            "plan_id": plan_id,
            "plan_stem": plan_file.stem,
            "map": m,
            "team": team,
            "utility": util,
            "movement": str(plan.get("movement") or ""),
            "crouch": has_crouch(plan),
            "setpos": pos,
            "setang": ang,
            "command": f"setpos {pos[0]:.6f} {pos[1]:.6f} {pos[2]:.6f}; setang {ang[0]:.6f} {ang[1]:.6f} {ang[2]:.6f}",
            "usage_count_3m": int(plan.get("usage_count_3m") or 0),
            "recent_throws_30d": int(plan.get("recent_throws_30d") or 0),
            "has_standing": (refs_dir / plan_file.stem / "standing.png").is_file(),
            "destination_name": str(plan.get("destination_name") or ""),
            "name": str(plan.get("name") or ""),
            "name_zh": str(plan.get("name_zh") or plan.get("name") or ""),
            "source_url": str(plan.get("source_url") or ""),
            "actions": plan.get("actions") or [],
        }
        if mark == "keep":
            keep_by_map[m].append(entry)
            continue
        if entry["movement"] not in SAFE_MOVEMENTS:
            stats_skip["unsafe_movement"] += 1
            continue
        if not entry["actions"]:
            stats_skip["no_actions"] += 1
            continue
        pool_by_map[m].append(entry)

    all_selected: list[dict] = []
    summary: dict[str, dict] = {}
    for m in maps:
        quota = quotas.get(m, {"smoke": 8, "molotov": 8, "flash": 8})
        picked = select_for_map(pool_by_map[m], keep_by_map[m], quota)
        all_selected.extend(picked)
        u_cnt = Counter(x["utility"] for x in picked)
        t_cnt = Counter(x["team"] for x in picked)
        mv_cnt = Counter(x["movement"] for x in picked)
        summary[m] = {
            "existing_keep": len(keep_by_map[m]),
            "eligible_pool": len(pool_by_map[m]),
            "selected": len(picked),
            "by_utility": dict(u_cnt),
            "by_team": dict(t_cnt),
            "by_movement": dict(mv_cnt),
            "standing_ready": sum(1 for x in picked if x["has_standing"]),
            "crouch_count": sum(1 for x in picked if x["crouch"]),
        }

    return {
        "schema_version": 1,
        "source_root": str(grenade_root),
        "total_selected": len(all_selected),
        "skipped_counts": dict(stats_skip),
        "summary": summary,
        "candidates": all_selected,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--grenade-root", type=Path, default=DEFAULT_GRENADE_ROOT)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--maps", nargs="+", default=list(FIVE_MAPS))
    args = parser.parse_args(argv)

    result = build_candidates(args.grenade_root, maps=tuple(args.maps))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(f"已筛选 {result['total_selected']} 条候选点位 -> {args.output}")
    for m, s in result["summary"].items():
        print(
            f"  {m:11s} | 已有keep={s['existing_keep']:2d} | 候选池={s['eligible_pool']:3d} | "
            f"入选={s['selected']:2d} | 道具={s['by_utility']} | 阵营={s['by_team']} | "
            f"已有站位图={s['standing_ready']}/{s['selected']} | 蹲姿={s['crouch_count']}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
