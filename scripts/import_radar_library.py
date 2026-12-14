#!/usr/bin/env python3
"""by-map 备用库只读导入器（XEN-RADAR-ALIGN-20261214-001 Phase 2）。

只读扫描 --source 下的 *.json（跳过 _manifest.json），在 --output 下生成
library.json / anchors.json / spawn_slots.json / coverage.json，并在 calibrations.json
缺失时创建空表；不生成可执行 Plan、不联网、不修改备用库、不新增 kind 字段。

字段语义：
- yaw/pitch 与 command 的 setang 同序，优先解析 ``setang yaw pitch roll``；
  解析失败回退 angles[0]/angles[1]；两者都不可用则 yaw/pitch 为 null 且 valid=false。
- spawn_priority 保留 true/false/null 三态，null 绝不当 false。
- valid 要求 position 三轴与 command 的 setpos 均可解析，且 yaw/pitch 可用。
- 缺失地图基准取 Xen/radar/radar.cpp 中 kMaps 的 8 图表（含 overpass）。
- spawn_slots 只记录 spawn_priority is True 且 utility_type == "smoke" 的号位分布。
  by-map 的 position 是投掷站位而不是出生点坐标，因此本脚本不生成 spawns.json；
  出生点坐标由 scripts/import_spawn_table.py 从本地出生点 cfg 生成。
"""

import argparse
import hashlib
import json
import math
import re
import statistics
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass, replace
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import urlparse

SCHEMA_VERSION = 1
MANIFEST_NAME = "_manifest.json"
DEFAULT_SOURCE = r"C:\Users\Administrator\Desktop\by-map"
DEFAULT_OUTPUT = "cache/radar"
UTILITY_TYPES = ("smoke", "flash", "he", "molotov")
# 与 Xen/radar/radar.cpp 的 normalize_map_name 8 图基准表保持一致。
EXPECTED_MAPS = ("ancient", "anubis", "cache", "dust2", "inferno", "mirage", "nuke", "overpass")
OUTPUT_NAMES = ("library.json", "anchors.json", "spawn_slots.json", "coverage.json")

_NUMBER = r"-?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?"
_SETPOS_RE = re.compile(rf"setpos\s+({_NUMBER})\s+({_NUMBER})\s+({_NUMBER})")
_SETANG_RE = re.compile(rf"setang\s+({_NUMBER})\s+({_NUMBER})(?:\s+({_NUMBER}))?")

# 英文命名参考现役道具的 `<Side><Spawn> <Callout> <Type>` 结构；源数据仍保留中文
# movement/keys_text/instructions，另存确定性英文标签，不把翻译当作来源验证。
SIDE_EN_LABELS = {
    "t": "T",
    "ct": "CT",
    "both": "Both",
    "terrorist": "T",
    "terrorists": "T",
    "counter-terrorist": "CT",
    "counter-terrorists": "CT",
    "counters": "CT",
}
UTILITY_EN_LABELS = {
    "smoke": "Smoke",
    "flash": "Flash",
    "he": "HE",
    "molotov": "Molotov",
}
MOVEMENT_EN = {
    "跳投": "Jump Throw",
    "原地投": "Standing Throw",
    "W 跳投": "W Jump Throw",
    "跑跳投": "Run Jump Throw",
    "跑动投": "Run Throw",
    "静步跳投": "Walk Jump Throw",
    "蹲投": "Crouch Throw",
    "蹲跳投": "Crouch Jump Throw",
    "静步投": "Walk Throw",
    "W 投": "W Throw",
    "蹲静步投": "Crouch Walk Throw",
}
KEY_TOKEN_EN = {
    "跳跃": "Jump",
    "下蹲": "Crouch",
    "静步": "Walk",
    "跑动": "Run",
    "W": "W",
    "LMB": "LMB",
    "MMB": "MMB",
    "RMB": "RMB",
}


def utc_timestamp():
    """返回秒级 UTC ISO8601 时间戳（以 Z 结尾）。"""
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")


def parse_setpos(command):
    """解析 command 中的 setpos，返回 (x, y, z)；缺失或非有限值时返回 None。"""
    if not isinstance(command, str):
        return None
    match = _SETPOS_RE.search(command)
    if match is None:
        return None
    values = tuple(float(group) for group in match.groups())
    return values if all(math.isfinite(value) for value in values) else None


def parse_setang(command):
    """解析 command 中的 setang yaw pitch，返回 (yaw, pitch)；不可用时返回 None。"""
    if not isinstance(command, str):
        return None
    match = _SETANG_RE.search(command)
    if match is None:
        return None
    yaw = float(match.group(1))
    pitch = float(match.group(2))
    return (yaw, pitch) if math.isfinite(yaw) and math.isfinite(pitch) else None


def parse_position(value):
    """校验 position 为三个有限数值，返回 (x, y, z)；否则返回 None。"""
    if not isinstance(value, (list, tuple)) or len(value) < 3:
        return None
    try:
        coords = tuple(float(value[index]) for index in range(3))
    except (TypeError, ValueError):
        return None
    return coords if all(math.isfinite(coord) for coord in coords) else None


def resolve_orientation(command, angles):
    """按 command setang 优先、angles 回退的顺序解析 yaw/pitch。"""
    setang = parse_setang(command)
    if setang is not None:
        return setang
    if isinstance(angles, (list, tuple)) and len(angles) >= 2:
        try:
            yaw = float(angles[0])
            pitch = float(angles[1])
        except (TypeError, ValueError):
            return None
        if math.isfinite(yaw) and math.isfinite(pitch):
            return (yaw, pitch)
    return None


def parse_spawn_slot(value):
    """号位只接受整数（含整值浮点与纯数字字符串），其余一律视为缺失。"""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float) and value.is_integer():
        return int(value)
    if isinstance(value, str) and value.strip().isdigit():
        return int(value.strip())
    return None


def parse_spawn_priority(value):
    """保留 true/false/null 三态；缺失与其它类型按 null 处理。"""
    if value is True:
        return True
    if value is False:
        return False
    return None


def clean_text(value):
    """把字符串字段规范为去空白文本；非字符串或空串返回 None。"""
    if not isinstance(value, str):
        return None
    text = value.strip()
    return text or None


def english_side(team):
    """把归一化阵营映射为英文标签；未知值保留大写形式。"""
    if not isinstance(team, str) or not team:
        return None
    return SIDE_EN_LABELS.get(team.casefold(), team.upper())


def english_utility_type(utility_type):
    """把道具类型映射为英文标签；未知值原样保留。"""
    if not isinstance(utility_type, str) or not utility_type:
        return None
    return UTILITY_EN_LABELS.get(utility_type.casefold(), utility_type)


def translate_keys_text(text):
    """按已知中文按键词表翻译；遇到未知词返回 None，不做猜测。"""
    if not isinstance(text, str):
        return None
    tokens = [token.strip() for token in text.split("+") if token.strip()]
    if not tokens:
        return None
    translated = []
    for token in tokens:
        value = KEY_TOKEN_EN.get(token)
        if value is None:
            return None
        translated.append(value)
    return " + ".join(translated)


def translate_movement(text):
    """按已知投掷方式词表翻译；未知值返回 None。"""
    if not isinstance(text, str):
        return None
    return MOVEMENT_EN.get(text.strip())


def normalize_instructions(value):
    """保留非空字符串指令列表；缺字段或非法类型返回空元组。"""
    if not isinstance(value, (list, tuple)):
        return ()
    return tuple(
        text.strip()
        for text in value
        if isinstance(text, str) and text.strip()
    )


def translate_instructions(instructions, keys_text, keys_en):
    """仅翻译已知的两种 nades.ai 指令模板；模板不匹配返回 None。"""
    if not instructions or not isinstance(keys_text, str) or keys_en is None:
        return None
    translated = []
    for text in instructions:
        if text == f"传送到投掷位置并面向瞄点，执行 {keys_text}。":
            translated.append(
                "Teleport to the throw position and face the aim point, then "
                f"{keys_en}."
            )
        elif text == f"传送到投掷位置并面向瞄点，原地按 {keys_text} 投掷。":
            translated.append(
                "Teleport to the throw position, face the aim point, then press "
                f"{keys_en} to throw from standstill."
            )
        else:
            return None
    return tuple(translated)


def clean_intermediate_targets(value):
    """保留落点/中间目标坐标列表；非列表或空列表返回 None。"""
    if not isinstance(value, list) or not value:
        return None
    try:
        return [
            [float(coord) for coord in point]
            if isinstance(point, (list, tuple)) and len(point) >= 3
            else point
            for point in value
        ]
    except (TypeError, ValueError):
        return None


def slug_variant(source_url, destination_name):
    """从来源 URL 最后一段提取英文变体，用于同名候选消歧。"""
    if not isinstance(source_url, str):
        return None
    try:
        path = urlparse(source_url).path.strip("/")
    except ValueError:
        return None
    slug = path.rsplit("/", 1)[-1] if path else ""
    if not slug:
        return None
    dest = destination_name.casefold() if isinstance(destination_name, str) else ""
    dest_slug = "-".join(re.findall(r"[a-z0-9]+", dest))
    rest = slug
    if dest_slug:
        if slug == dest_slug:
            rest = ""
        elif slug.startswith(dest_slug + "-"):
            rest = slug[len(dest_slug) + 1:]
        elif slug.startswith(dest_slug):
            rest = slug[len(dest_slug):].lstrip("-")
    words = [word.capitalize() for word in re.split(r"[-_]+", rest) if word]
    return " ".join(words) or None


def short_entry_id(entry_id):
    """返回条目 ID 的短后缀用于极端同名兜底。"""
    tail = entry_id.rsplit(":", 1)[-1]
    return tail[:6] if tail else entry_id[:6]


def source_base_name(side_en, spawn_slot, destination, utility_en):
    """按现役风格生成基础英文名，并返回命名依据标签。"""
    side = side_en or "Unknown"
    utility = utility_en or "Utility"
    callout = destination or "Unknown"
    if side in ("T", "CT") and spawn_slot is not None:
        return f"{side}{spawn_slot} {callout} {utility}", "source_spawn_number"
    return f"{side} {callout} {utility}", "side_destination_type"


def normalize_map_name(value, fallback):
    """地图名取条目字段并回退文件名；去掉 de_ 前缀便于与 8 图基准比较。"""
    text = clean_text(value) or fallback
    key = text.casefold()
    if key.startswith("de_") and len(key) > 3:
        return key[3:]
    return key


def normalize_team(value):
    """队伍保留源语义：t/ct/both；常见别名归一为 t/ct，未知值原样保留。"""
    text = clean_text(value)
    if text is None:
        return None
    key = text.casefold()
    if key in ("t", "terrorist", "terrorists"):
        return "t"
    if key in ("ct", "counter-terrorist", "counter-terrorists", "counters"):
        return "ct"
    return key


@dataclass(frozen=True)
class LibraryEntry:
    """归一化后的单条备用库条目，同时作为 library/anchors 的数据源。"""

    entry_id: str
    map_name: str
    team: object
    x: object
    y: object
    z: object
    yaw: object
    pitch: object
    utility_type: object
    spawn_priority: object
    spawn_slot: object
    destination_name: object
    source_url: object
    keys_text: object
    movement: object
    verification: object
    valid: bool
    has_setpos: bool
    source_file: str
    source_index: int
    utility_type_zh: object
    command: object
    instructions: tuple
    instructions_en: object
    intermediate_targets: object
    input_timeline: object
    details_complete: object
    origin: object
    source_updated: object
    source_published: object
    retrieved_date: object
    side_en: object
    utility_type_en: object
    keys_text_en: object
    movement_en: object
    name_base: str
    variant_en: object
    name_en: str
    name_basis: str
    active_reference: tuple = ()

    def to_library(self):
        return {
            "id": self.entry_id,
            "map": self.map_name,
            "team": self.team,
            "x": self.x,
            "y": self.y,
            "z": self.z,
            "yaw": self.yaw,
            "pitch": self.pitch,
            "utility_type": self.utility_type,
            "spawn_priority": self.spawn_priority,
            "spawn_slot": self.spawn_slot,
            "destination_name": self.destination_name,
            "source_url": self.source_url,
            "keys_text": self.keys_text,
            "movement": self.movement,
            "verification": self.verification,
            "valid": self.valid,
            "source_file": self.source_file,
            "source_index": self.source_index,
            "utility_type_zh": self.utility_type_zh,
            "command": self.command,
            "instructions": list(self.instructions),
            "instructions_en": (
                list(self.instructions_en)
                if self.instructions_en is not None else None
            ),
            "intermediate_targets": self.intermediate_targets,
            "input_timeline": self.input_timeline,
            "details_complete": self.details_complete,
            "origin": self.origin,
            "source_updated": self.source_updated,
            "source_published": self.source_published,
            "retrieved_date": self.retrieved_date,
            "side_en": self.side_en,
            "utility_type_en": self.utility_type_en,
            "keys_text_en": self.keys_text_en,
            "movement_en": self.movement_en,
            "name_en": self.name_en,
            "name_basis": self.name_basis,
            "active_reference": [dict(item) for item in self.active_reference],
        }

    def to_anchor(self):
        return {
            "id": self.entry_id,
            "source": "by-map",
            "map": self.map_name,
            "team": self.team,
            "x": self.x,
            "y": self.y,
            "z": self.z,
            "yaw": self.yaw,
            "pitch": self.pitch,
            "spawn_slot": self.spawn_slot,
            "utility_type": self.utility_type,
            "spawn_priority": self.spawn_priority,
            "destination_name": self.destination_name,
            "name_en": self.name_en,
            "verification": self.verification,
            "valid": self.valid,
        }


def discover_source_files(source):
    """列出 source 下待导入的数据 JSON，跳过 _manifest.json。"""
    source_path = Path(source)
    if not source_path.is_dir():
        raise ValueError(f"备用库目录不存在：{source_path}")
    files = [
        path
        for path in source_path.glob("*.json")
        if path.name.casefold() != MANIFEST_NAME.casefold()
    ]
    files.sort(key=lambda path: path.name)
    if not files:
        raise ValueError(f"备用库目录内没有数据 JSON：{source_path}")
    return files


def load_raw_entries(files):
    """只读取入数据文件，返回 (文件主名, 序号, 条目) 列表。"""
    raw = []
    for path in files:
        text = path.read_text(encoding="utf-8-sig")
        try:
            data = json.loads(text)
        except json.JSONDecodeError as exc:
            raise ValueError(f"{path.name} 不是有效 JSON：{exc}") from exc
        if not isinstance(data, list):
            raise ValueError(f"{path.name} 顶层不是 JSON 数组")
        stem = path.stem.strip().casefold()
        for index, item in enumerate(data):
            if not isinstance(item, dict):
                raise ValueError(f"{path.name} 第 {index + 1} 条不是 JSON 对象")
            raw.append((stem, index, item))
    return raw


def normalize_entry(stem, index, item):
    """把源条目归一为 LibraryEntry；缺 id 视为数据缺陷。"""
    entry_id = clean_text(item.get("id"))
    if entry_id is None:
        raise ValueError(f"{stem}.json 第 {index + 1} 条缺少 id")
    map_name = normalize_map_name(item.get("map"), stem)
    position = parse_position(item.get("position"))
    command = item.get("command")
    command_text = clean_text(command)
    has_setpos = parse_setpos(command) is not None
    orientation = resolve_orientation(command, item.get("angles"))
    if position is not None:
        x, y, z = position
    else:
        x = y = z = None
    if orientation is not None:
        yaw, pitch = orientation
    else:
        yaw = pitch = None
    valid = position is not None and has_setpos and yaw is not None and pitch is not None
    team = normalize_team(item.get("side"))
    utility_type = clean_text(item.get("utility_type"))
    destination = clean_text(item.get("destination_name"))
    source_url = clean_text(item.get("source_url"))
    keys_text = clean_text(item.get("keys_text"))
    movement = clean_text(item.get("movement"))
    spawn_slot = parse_spawn_slot(item.get("spawn_number_source"))
    side_en = english_side(team)
    utility_type_en = english_utility_type(utility_type)
    keys_text_en = translate_keys_text(keys_text)
    instructions = normalize_instructions(item.get("instructions"))
    name_base, name_basis = source_base_name(
        side_en, spawn_slot, destination, utility_type_en
    )
    details_complete = item.get("details_complete")
    if not isinstance(details_complete, bool):
        details_complete = None
    return LibraryEntry(
        entry_id=entry_id,
        map_name=map_name,
        team=team,
        x=x,
        y=y,
        z=z,
        yaw=yaw,
        pitch=pitch,
        utility_type=utility_type,
        spawn_priority=parse_spawn_priority(item.get("spawn_priority")),
        spawn_slot=spawn_slot,
        destination_name=destination,
        source_url=source_url,
        keys_text=keys_text,
        movement=movement,
        verification=clean_text(item.get("verification")),
        valid=valid,
        has_setpos=has_setpos,
        source_file=f"{stem}.json",
        source_index=index,
        utility_type_zh=clean_text(item.get("utility_type_zh")),
        command=command_text,
        instructions=instructions,
        instructions_en=translate_instructions(
            instructions, keys_text, keys_text_en
        ),
        intermediate_targets=clean_intermediate_targets(
            item.get("intermediate_targets")
        ),
        input_timeline=item.get("input_timeline"),
        details_complete=details_complete,
        origin=clean_text(item.get("origin")),
        source_updated=clean_text(item.get("source_updated")),
        source_published=clean_text(item.get("source_published")),
        retrieved_date=clean_text(item.get("retrieved_date")),
        side_en=side_en,
        utility_type_en=utility_type_en,
        keys_text_en=keys_text_en,
        movement_en=translate_movement(movement),
        name_base=name_base,
        variant_en=slug_variant(source_url, destination),
        name_en="",
        name_basis=name_basis,
    )


def build_entries(raw):
    """归一化全部条目，按 (map, id) 确定性排序，并拒绝重复 id。"""
    entries = []
    seen = {}
    for stem, index, item in raw:
        entry = normalize_entry(stem, index, item)
        if entry.entry_id in seen:
            other = seen[entry.entry_id]
            raise ValueError(
                f"条目 id 重复：{entry.entry_id}（{other[0]} 与 {entry.map_name}）"
            )
        seen[entry.entry_id] = (entry.map_name, index)
        entries.append(entry)
    entries.sort(key=lambda entry: (entry.map_name, entry.entry_id))
    return entries


def normalize_active_map(value):
    """归一现役方案地图名：去掉 de_ 前缀便于与 by-map 对照。"""
    text = clean_text(value) or ""
    key = text.casefold()
    return key[3:] if key.startswith("de_") and len(key) > 3 else key


def load_active_anchors(path):
    """只读取入 anchors.json 中 source=plan 的现役锚点。"""
    document = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    anchors = document.get("anchors") if isinstance(document, dict) else None
    if not isinstance(anchors, list):
        raise ValueError("现役锚点文件缺少 anchors 数组")
    return [
        item
        for item in anchors
        if isinstance(item, dict) and item.get("source") == "plan"
    ]


def load_plan_locations(plans_root):
    """只读取现役方案 JSON 的英文 location，按 (map, name) 建表。"""
    root = Path(plans_root)
    if not root.is_dir():
        raise ValueError(f"现役方案目录不存在：{root}")
    locations = {}
    for path in sorted(root.glob("*.json")):
        try:
            data = json.loads(path.read_text(encoding="utf-8-sig"))
        except (OSError, json.JSONDecodeError):
            continue
        if not isinstance(data, dict):
            continue
        name = clean_text(data.get("name"))
        if name is None:
            continue
        locations[(normalize_active_map(data.get("map")), name)] = clean_text(
            data.get("location")
        )
    return locations


def axis_difference(first, second):
    if first is None or second is None:
        return None
    return abs(float(first) - float(second))


def yaw_difference(first, second):
    if first is None or second is None:
        return None
    return abs((float(first) - float(second) + 180.0) % 360.0 - 180.0)


def apply_active_references(entries, active_anchors, plan_locations):
    """按地图/阵营/站位/瞄角匹配现役方案，只作命名参考，不转移验证状态。"""
    by_map_team = {}
    plan_keys = set()
    invalid_anchors = 0
    for anchor in active_anchors:
        map_name = normalize_active_map(anchor.get("map"))
        team = (clean_text(anchor.get("team")) or "").upper()
        name = clean_text(anchor.get("destination_name")) or clean_text(anchor.get("id"))
        if team not in ("T", "CT") or not name:
            invalid_anchors += 1
            continue
        try:
            x = float(anchor["x"])
            y = float(anchor["y"])
            z = float(anchor["z"])
        except (KeyError, TypeError, ValueError):
            invalid_anchors += 1
            continue
        plan_keys.add((map_name, team, name))
        by_map_team.setdefault((map_name, team), []).append({
            "name": name,
            "x": x,
            "y": y,
            "z": z,
            "yaw": anchor.get("yaw"),
            "pitch": anchor.get("pitch"),
            "spawn_slot": anchor.get("spawn_slot"),
            "verified": bool(anchor.get("verified")),
            "plan_id": anchor.get("plan_id"),
        })
    matched_entries = 0
    multi_match_entries = 0
    matched_plan_keys = set()
    updated = []
    for entry in entries:
        references = []
        if (entry.utility_type == "smoke" and entry.valid and
                entry.team in ("t", "ct") and entry.x is not None and
                entry.y is not None and entry.z is not None):
            team = entry.team.upper()
            for anchor in by_map_team.get((entry.map_name, team), []):
                distance = math.sqrt(
                    (entry.x - anchor["x"]) ** 2 +
                    (entry.y - anchor["y"]) ** 2 +
                    (entry.z - anchor["z"]) ** 2
                )
                if distance > 1.0:
                    continue
                yaw_diff = yaw_difference(entry.yaw, anchor["yaw"])
                pitch_diff = axis_difference(entry.pitch, anchor["pitch"])
                if yaw_diff is not None and yaw_diff > 10.0:
                    continue
                if pitch_diff is not None and pitch_diff > 10.0:
                    continue
                references.append({
                    "distance": round(distance, 3),
                    "yaw_diff": None if yaw_diff is None else round(yaw_diff, 3),
                    "pitch_diff": None if pitch_diff is None else round(pitch_diff, 3),
                    "anchor": anchor,
                    "location": plan_locations.get((entry.map_name, anchor["name"])),
                })
        if not references:
            updated.append(entry)
            continue
        references.sort(key=lambda item: (
            item["distance"],
            (item["yaw_diff"] or 0.0) + (item["pitch_diff"] or 0.0),
        ))
        unique = []
        seen = set()
        for item in references:
            anchor = item["anchor"]
            key = (anchor["name"], anchor["spawn_slot"])
            if key in seen:
                continue
            seen.add(key)
            slot = anchor["spawn_slot"]
            if not isinstance(slot, int) or slot <= 0:
                slot = None
            unique.append({
                "name": anchor["name"],
                "location": item["location"],
                "spawn_slot": slot,
                "verified": anchor["verified"],
                "distance": item["distance"],
                "yaw_diff": item["yaw_diff"],
                "pitch_diff": item["pitch_diff"],
                "plan_id": anchor["plan_id"],
            })
            matched_plan_keys.add((entry.map_name, team, anchor["name"]))
        best = unique[0]
        callout = best["location"] or entry.destination_name or "Unknown"
        prefix = f"{team}{best['spawn_slot']}" if best["spawn_slot"] else team
        updated.append(replace(
            entry,
            active_reference=tuple(unique),
            name_base=f"{prefix} {callout} Smoke",
            name_basis="active_plan_reference",
        ))
        matched_entries += 1
        if len(unique) > 1:
            multi_match_entries += 1
    stats = {
        "active_anchor_count": len(active_anchors),
        "usable_anchor_count": len(active_anchors) - invalid_anchors,
        "matched_entries": matched_entries,
        "multi_match_entries": multi_match_entries,
        "matched_plan_count": len(matched_plan_keys),
        "unmatched_plans": sorted(
            f"{map_name}/{team}/{name}"
            for map_name, team, name in plan_keys - matched_plan_keys
        ),
    }
    return updated, stats


def resolve_names(entries):
    """生成唯一英文名：现役/源基础名冲突时用 URL 变体或短 ID 消歧。"""
    base_counts = Counter(entry.name_base for entry in entries)
    used = set()
    resolved = []
    for entry in entries:
        base = entry.name_base
        if base_counts[base] > 1:
            if entry.variant_en:
                name = f"{base} — {entry.variant_en}"
            else:
                name = f"{base} [{short_entry_id(entry.entry_id)}]"
        else:
            name = base
        candidate = name
        suffix = 2
        while name in used:
            name = f"{candidate} #{suffix}"
            suffix += 1
        used.add(name)
        resolved.append(replace(entry, name_en=name))
    return resolved


def sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def snapshot_source_files(files, entries):
    """记录每个源文件的大小、SHA-256 与条目数，供追溯。"""
    counts = Counter(entry.source_file for entry in entries)
    result = []
    for path in files:
        result.append({
            "file": path.name,
            "entries": counts.get(f"{path.stem.strip().casefold()}.json", 0),
            "bytes": path.stat().st_size,
            "sha256": sha256_file(path),
        })
    return result


def manifest_snapshot(source_path, entries):
    """对照源 _manifest.json 的总数、类型与地图计数；缺失时不伪造通过。"""
    path = Path(source_path) / MANIFEST_NAME
    if not path.is_file():
        return {"present": False}
    try:
        manifest = json.loads(path.read_text(encoding="utf-8-sig"))
    except (OSError, json.JSONDecodeError):
        return {"present": True, "valid": False}
    if not isinstance(manifest, dict):
        return {"present": True, "valid": False}
    actual_families = ordered_utility_counts(Counter(
        entry.utility_type or "unknown" for entry in entries
    ))
    actual_maps = Counter(entry.map_name for entry in entries)
    actual_maps = {name: actual_maps[name] for name in sorted(actual_maps)}
    expected_total = manifest.get("total_items")
    expected_families = manifest.get("families")
    expected_maps_raw = manifest.get("maps")
    expected_maps = None
    if isinstance(expected_maps_raw, list):
        expected_maps = {
            str(item.get("map")): item.get("count")
            for item in expected_maps_raw
            if isinstance(item, dict) and item.get("map")
        }
    return {
        "present": True,
        "valid": True,
        "file": MANIFEST_NAME,
        "bytes": path.stat().st_size,
        "sha256": sha256_file(path),
        "source": manifest.get("source"),
        "extracted_at": manifest.get("extracted_at"),
        "expected_total": expected_total,
        "actual_total": len(entries),
        "matches_total": (
            expected_total == len(entries) if expected_total is not None else None
        ),
        "expected_families": expected_families,
        "actual_families": actual_families,
        "matches_families": (
            expected_families == actual_families
            if isinstance(expected_families, dict) else None
        ),
        "expected_maps": expected_maps,
        "actual_maps": actual_maps,
        "matches_maps": (
            expected_maps == actual_maps if expected_maps is not None else None
        ),
    }


def build_collection_stats(entries, source_files, manifest, active_stats):
    """生成字段/重复/验证/命名/现役参考统计，与现有 coverage 合并。"""
    def presence(predicate):
        present = sum(1 for entry in entries if predicate(entry))
        return {"present": present, "missing": len(entries) - present}

    def duplicate_summary(values):
        counter = Counter(values)
        groups = [key for key, count in counter.items() if count > 1]
        return {
            "groups": len(groups),
            "extra_rows": sum(counter[key] - 1 for key in groups),
            "values": groups[:20],
        }

    content_counter = Counter(
        (
            entry.map_name,
            entry.team,
            entry.utility_type,
            entry.x,
            entry.y,
            entry.z,
            entry.yaw,
            entry.pitch,
            entry.command,
            entry.destination_name,
        )
        for entry in entries
    )
    content_groups = [key for key, count in content_counter.items() if count > 1]
    verification_counts = Counter(
        entry.verification or "missing" for entry in entries
    )
    game_tested = sum(
        1
        for entry in entries
        if entry.verification in (
            "game_tested", "game_verified", "manual_throw_verified"
        )
    )
    name_counts = Counter(entry.name_en for entry in entries)
    if active_stats is None:
        active_stats = {
            "active_anchor_count": 0,
            "usable_anchor_count": 0,
            "matched_entries": 0,
            "multi_match_entries": 0,
            "matched_plan_count": 0,
            "unmatched_plans": [],
        }
    return {
        "source_files": source_files,
        "manifest": manifest,
        "fields": {
            "map": presence(lambda entry: bool(entry.map_name)),
            "side": presence(lambda entry: bool(entry.team)),
            "utility_type": presence(lambda entry: bool(entry.utility_type)),
            "source_id": presence(lambda entry: bool(entry.entry_id)),
            "source_url": presence(lambda entry: bool(entry.source_url)),
            "position": presence(
                lambda entry: entry.x is not None and entry.y is not None
                and entry.z is not None
            ),
            "angles": presence(
                lambda entry: entry.yaw is not None and entry.pitch is not None
            ),
            "command": presence(lambda entry: bool(entry.command)),
            "instructions": presence(lambda entry: bool(entry.instructions)),
            "movement": presence(lambda entry: bool(entry.movement)),
            "keys_text": presence(lambda entry: bool(entry.keys_text)),
            "destination_name": presence(
                lambda entry: bool(entry.destination_name)
            ),
            "intermediate_targets": presence(
                lambda entry: bool(entry.intermediate_targets)
            ),
            "spawn_priority": presence(
                lambda entry: entry.spawn_priority is not None
            ),
            "spawn_number_source": presence(
                lambda entry: entry.spawn_slot is not None
            ),
            "verification": presence(lambda entry: bool(entry.verification)),
            "input_timeline": presence(
                lambda entry: entry.input_timeline is not None
            ),
            "details_complete": presence(
                lambda entry: entry.details_complete is not None
            ),
            "origin": presence(lambda entry: bool(entry.origin)),
            "source_updated": presence(
                lambda entry: bool(entry.source_updated)
            ),
            "source_published": presence(
                lambda entry: bool(entry.source_published)
            ),
            "retrieved_date": presence(
                lambda entry: bool(entry.retrieved_date)
            ),
        },
        "duplicates": {
            "by_id": duplicate_summary(entry.entry_id for entry in entries),
            "by_source_url": duplicate_summary(
                entry.source_url for entry in entries if entry.source_url
            ),
            "by_content": {
                "groups": len(content_groups),
                "extra_rows": sum(
                    content_counter[key] - 1 for key in content_groups
                ),
            },
        },
        "verification": {
            "counts": dict(sorted(verification_counts.items())),
            "game_tested": game_tested,
            "not_game_tested": len(entries) - game_tested,
        },
        "naming": {
            "unique_names": len(name_counts),
            "duplicate_name_groups": sum(
                1 for count in name_counts.values() if count > 1
            ),
            "base_collision_groups": sum(
                1
                for count in Counter(
                    entry.name_base for entry in entries
                ).values()
                if count > 1
            ),
            "resolved_with_variant": sum(
                1 for entry in entries
                if entry.variant_en and " — " in entry.name_en
            ),
            "resolved_with_short_id": sum(
                1 for entry in entries if " [" in entry.name_en
            ),
            "name_basis": dict(sorted(Counter(
                entry.name_basis for entry in entries
            ).items())),
            "policy": (
                "name_en 在现役匹配时使用现役方案实际号位 + 英文 location + "
                "道具类型；其余使用侧/源 spawn_number_source/英文 destination/"
                "英文类型；同名用来源 URL 变体或短 ID 消歧。"
            ),
        },
        "active_reference": active_stats,
    }


def ordered_utility_counts(counter):
    """按固定类型顺序输出计数，未知类型追加在末尾。"""
    ordered = {}
    for name in UTILITY_TYPES:
        if counter.get(name):
            ordered[name] = counter[name]
    for name in sorted(counter):
        if name not in UTILITY_TYPES and counter[name]:
            ordered[name] = counter[name]
    return ordered


def spawn_priority_key(value):
    return "null" if value is None else ("true" if value else "false")


def build_library(entries, source, generated_at):
    utility = {}
    priority = {"true": 0, "false": 0, "null": 0}
    maps = {}
    for entry in entries:
        utility[entry.utility_type or "unknown"] = utility.get(entry.utility_type or "unknown", 0) + 1
        priority[spawn_priority_key(entry.spawn_priority)] += 1
        maps[entry.map_name] = maps.get(entry.map_name, 0) + 1
    return {
        "schema_version": SCHEMA_VERSION,
        "generated_at": generated_at,
        "source": str(source),
        "totals": {
            "entries": len(entries),
            "utility_type": ordered_utility_counts(utility),
            "spawn_priority": priority,
        },
        "maps": {name: maps[name] for name in sorted(maps)},
        "entries": [entry.to_library() for entry in entries],
    }


def build_anchors(entries):
    return {
        "schema_version": SCHEMA_VERSION,
        "anchors": [entry.to_anchor() for entry in entries],
    }


def median_coordinates(samples):
    """逐轴取中位数；保留 3 位小数以去掉浮点尾差（源坐标精度为 2 位小数）。"""
    xs, ys, zs = zip(*samples)
    return (
        round(float(statistics.median(xs)), 3),
        round(float(statistics.median(ys)), 3),
        round(float(statistics.median(zs)), 3),
    )


def build_spawns(entries):
    """按 map/team/slot 汇总 spawn_priority=true 的 smoke 号位分布。

    by-map 的 position 是投掷站位而不是出生点坐标，因此这里只输出号位清单，
    不输出任何坐标；出生点坐标由 import_spawn_table.py 从本地出生点 cfg 生成。

    返回 (spawn_slots 文档, 无号位跳过列表, 无坐标跳过列表, 每图 spawns 号位表)。
    """
    groups = {}
    skipped_without_slot = []
    skipped_without_coordinates = []
    without_slot_per_map = {}
    without_coordinates_per_map = {}
    for entry in entries:
        if entry.spawn_priority is not True or entry.utility_type != "smoke":
            continue
        if entry.spawn_slot is None:
            skipped_without_slot.append(entry.entry_id)
            without_slot_per_map.setdefault(entry.map_name, []).append(entry.entry_id)
            continue
        if entry.x is None or entry.y is None or entry.z is None:
            skipped_without_coordinates.append(entry.entry_id)
            without_coordinates_per_map.setdefault(entry.map_name, []).append(entry.entry_id)
            continue
        team = entry.team or "unknown"
        per_team = groups.setdefault(entry.map_name, {}).setdefault(team, {})
        per_team.setdefault(entry.spawn_slot, []).append((entry.x, entry.y, entry.z))
    maps = {}
    spawn_slots = {}
    for map_name in sorted(groups):
        teams = {}
        slot_report = {}
        for team in sorted(groups[map_name]):
            slots = {}
            samples = {}
            for slot in sorted(groups[map_name][team]):
                slots[str(slot)] = len(groups[map_name][team][slot])
            teams[team] = slots
            slot_report[team] = sorted(groups[map_name][team])
        maps[map_name] = {"teams": teams}
        spawn_slots[map_name] = slot_report
    return (
        {
            "schema_version": SCHEMA_VERSION,
            "note": "by-map position 是投掷站位，不是出生点坐标；出生点坐标见 spawns.json。",
            "maps": maps,
        },
        skipped_without_slot,
        skipped_without_coordinates,
        spawn_slots,
        without_slot_per_map,
        without_coordinates_per_map,
    )


def build_coverage(entries, spawns_slots, skipped_without_slot, skipped_without_coordinates,
                   without_slot_per_map, without_coordinates_per_map, source, generated_at):
    """生成每图覆盖报告：计数、三态、号位、缺失地图与跳过条目。"""
    per_map = {}
    for entry in entries:
        bucket = per_map.setdefault(entry.map_name, {
            "utility_type": {},
            "spawn_priority": {"true": 0, "false": 0, "null": 0},
            "present_slots": set(),
            "entries": 0,
            "no_setpos_entries": 0,
        })
        bucket["entries"] += 1
        key = entry.utility_type or "unknown"
        bucket["utility_type"][key] = bucket["utility_type"].get(key, 0) + 1
        bucket["spawn_priority"][spawn_priority_key(entry.spawn_priority)] += 1
        if entry.spawn_slot is not None:
            bucket["present_slots"].add(entry.spawn_slot)
        if not entry.has_setpos:
            bucket["no_setpos_entries"] += 1
    present = sorted(per_map)
    maps = {}
    for map_name in present:
        bucket = per_map[map_name]
        maps[map_name] = {
            "entries": bucket["entries"],
            "utility_type": ordered_utility_counts(bucket["utility_type"]),
            "spawn_priority": bucket["spawn_priority"],
            "present_slots": sorted(bucket["present_slots"]),
            "spawns_slots": spawns_slots.get(map_name, {}),
            "no_setpos_entries": bucket["no_setpos_entries"],
            "spawn_priority_true_without_slot": len(without_slot_per_map.get(map_name, [])),
            "spawn_priority_true_without_slot_ids": sorted(without_slot_per_map.get(map_name, [])),
            "spawn_priority_true_without_coordinates": len(
                without_coordinates_per_map.get(map_name, [])
            ),
            "spawn_priority_true_without_coordinates_ids": sorted(
                without_coordinates_per_map.get(map_name, [])
            ),
        }
    return {
        "schema_version": SCHEMA_VERSION,
        "generated_at": generated_at,
        "source": str(source),
        "expected_maps": list(EXPECTED_MAPS),
        "present_maps": present,
        "missing_maps": [name for name in EXPECTED_MAPS if name not in per_map],
        "unexpected_maps": [name for name in present if name not in EXPECTED_MAPS],
        "entries": len(entries),
        "valid_entries": sum(1 for entry in entries if entry.valid),
        "invalid_entries": sum(1 for entry in entries if not entry.valid),
        "no_setpos_entries": sum(1 for entry in entries if not entry.has_setpos),
        "spawn_priority_true_without_slot": len(skipped_without_slot),
        "spawn_priority_true_without_slot_ids": sorted(skipped_without_slot),
        "spawn_priority_true_without_coordinates": len(skipped_without_coordinates),
        "spawn_priority_true_without_coordinates_ids": sorted(skipped_without_coordinates),
        "maps": maps,
    }


def write_json(path, payload):
    """以 UTF-8、2 空格缩进、固定换行写 JSON，保证跨平台字节稳定。"""
    text = json.dumps(payload, ensure_ascii=False, indent=2) + "\n"
    path.write_text(text, encoding="utf-8", newline="\n")


def ensure_calibrations(output):
    """calibrations.json 不存在时创建空表；已存在绝不覆盖。返回是否新建。"""
    path = Path(output) / "calibrations.json"
    if path.exists():
        return False
    write_json(path, {"schema_version": SCHEMA_VERSION, "calibrations": {}})
    return True


@dataclass
class ImportResult:
    source: Path
    output: Path
    file_count: int
    entries: list
    summary: dict
    calibration_created: bool
    written: dict


def run_import(source, output, generated_at=None, active_anchors=None,
               plans_root=None):
    """执行一次完整导入并写盘，返回结果供摘要与测试使用。"""
    source_path = Path(source)
    output_path = Path(output)
    files = discover_source_files(source_path)
    raw = load_raw_entries(files)
    entries = build_entries(raw)
    active_stats = None
    if active_anchors:
        active_plan_anchors = load_active_anchors(active_anchors)
        plan_locations = load_plan_locations(plans_root) if plans_root else {}
        entries, active_stats = apply_active_references(
            entries, active_plan_anchors, plan_locations
        )
    entries = resolve_names(entries)
    stamp = generated_at or utc_timestamp()
    library = build_library(entries, source_path, stamp)
    anchors = build_anchors(entries)
    spawns, without_slot, without_coords, spawns_slots, no_slot_map, no_coord_map = build_spawns(entries)
    coverage = build_coverage(
        entries, spawns_slots, without_slot, without_coords, no_slot_map, no_coord_map,
        source_path, stamp,
    )
    coverage.update(build_collection_stats(
        entries,
        snapshot_source_files(files, entries),
        manifest_snapshot(source_path, entries),
        active_stats,
    ))
    output_path.mkdir(parents=True, exist_ok=True)
    written = {}
    for name, payload in (
        ("library.json", library),
        ("anchors.json", anchors),
        ("spawn_slots.json", spawns),
        ("coverage.json", coverage),
    ):
        path = output_path / name
        write_json(path, payload)
        written[name] = path.stat().st_size
    calibration_created = ensure_calibrations(output_path)
    if calibration_created:
        written["calibrations.json"] = (output_path / "calibrations.json").stat().st_size
    return ImportResult(
        source=source_path,
        output=output_path,
        file_count=len(files),
        entries=entries,
    summary={"library": library, "anchors": anchors, "spawn_slots": spawns, "coverage": coverage},
        calibration_created=calibration_created,
        written=written,
    )


def format_slot_list(slots):
    return ", ".join(str(slot) for slot in slots) if slots else "无"


def print_summary(result):
    """打印中文摘要：总数、类型、三态、每图号位、缺失地图与输出路径。"""
    library = result.summary["library"]
    coverage = result.summary["coverage"]
    totals = library["totals"]
    print(f"已导入 {result.file_count} 个地图数据文件，共 {totals['entries']} 条备用库条目。")
    print("类型计数：" + " / ".join(f"{name} {count}" for name, count in totals["utility_type"].items()))
    priority = totals["spawn_priority"]
    print(
        "spawn_priority 三态："
        f"true {priority['true']} / false {priority['false']} / null {priority['null']}"
        "（null 未计入 false）"
    )
    print("每图统计：")
    for map_name in coverage["present_maps"]:
        item = coverage["maps"][map_name]
        types = " / ".join(f"{name} {count}" for name, count in item["utility_type"].items())
        spawns_text = "；".join(
            f"{team} {format_slot_list(slots)}" for team, slots in item["spawns_slots"].items()
        ) or "无"
        print(
            f"  {map_name}: 条目 {item['entries']}（{types}）；"
            f"出现号位 [{format_slot_list(item['present_slots'])}]；spawns 号位 {spawns_text}"
        )
    missing = coverage["missing_maps"]
    print("缺失地图（相对 8 图基准）：" + (", ".join(missing) if missing else "无"))
    if coverage["unexpected_maps"]:
        print("基准外地图：" + ", ".join(coverage["unexpected_maps"]))
    print(
        "无效条目："
        f"{coverage['invalid_entries']}；无 setpos 条目：{coverage['no_setpos_entries']}；"
        f"spawn_priority=true 但无号位：{coverage['spawn_priority_true_without_slot']}"
    )
    if coverage["spawn_priority_true_without_slot_ids"]:
        print("  无号位跳过：" + ", ".join(coverage["spawn_priority_true_without_slot_ids"]))
    fields = coverage.get("fields", {})
    missing_fields = [
        f"{name} {item.get('missing', 0)}"
        for name, item in fields.items()
        if item.get("missing", 0)
    ]
    print("信息字段缺失：" + ("；".join(missing_fields) if missing_fields else "无"))
    duplicates = coverage.get("duplicates", {})
    print(
        "重复：id "
        f"{duplicates.get('by_id', {}).get('extra_rows', 0)} 额外行；URL "
        f"{duplicates.get('by_source_url', {}).get('extra_rows', 0)}；内容 "
        f"{duplicates.get('by_content', {}).get('extra_rows', 0)}"
    )
    verification = coverage.get("verification", {})
    print(
        f"未游戏验证：{verification.get('not_game_tested', 0)}；"
        f"游戏已测：{verification.get('game_tested', 0)}"
    )
    naming = coverage.get("naming", {})
    basis = naming.get("name_basis", {})
    print(
        f"英文命名：唯一 {naming.get('unique_names', 0)}；"
        f"现役参考 {basis.get('active_plan_reference', 0)}；"
        f"URL 变体消歧 {naming.get('resolved_with_variant', 0)}；"
        f"短 ID 兜底 {naming.get('resolved_with_short_id', 0)}"
    )
    active = coverage.get("active_reference", {})
    if active.get("active_anchor_count", 0):
        print(
            "现役参考：锚点 "
            f"{active.get('active_anchor_count', 0)}；匹配条目 "
            f"{active.get('matched_entries', 0)}；匹配方案 "
            f"{active.get('matched_plan_count', 0)}；未匹配方案 "
            f"{len(active.get('unmatched_plans', []))}"
        )
    print(f"输出目录：{result.output}")
    for name in ("library.json", "anchors.json", "spawn_slots.json", "coverage.json", "calibrations.json"):
        if name in result.written:
            print(f"  {name}  {result.written[name]} 字节")
        else:
            print(f"  {name}  已存在，未覆盖")


class SelfTestFailure(AssertionError):
    """自测断言失败。"""


def require(condition, message):
    if not condition:
        raise SelfTestFailure(message)


def _fixture_command(position, angles):
    return (
        f"setpos {position[0]} {position[1]} {position[2]}; "
        f"setang {angles[0]} {angles[1]} 0"
    )


def _fixture_entry(map_name, entry_id, *, side="t", utility="smoke", priority=None, slot=None,
                   position=(1.0, 2.0, 3.0), angles=(10.0, 20.0, 0.0), command=None,
                   destination="测试点"):
    """构造自测条目；command 缺省时按 position/angles 生成合法 setpos+setang。"""
    if command is None:
        command = _fixture_command(position, angles) if angles is not None else (
            f"setpos {position[0]} {position[1]} {position[2]}"
        )
    return {
        "map": map_name,
        "id": entry_id,
        "utility_type": utility,
        "utility_type_zh": "测试",
        "position": list(position),
        "angles": list(angles) if angles is not None else None,
        "command": command,
        "instructions": ["自测条目，不来自真实备用库。"],
        "movement": "原地投",
        "keys_text": "LMB",
        "source_url": "https://example.invalid/self-test/" + entry_id,
        "spawn_priority": priority,
        "side": side,
        "spawn_number_source": slot,
        "destination_name": destination,
        "verification": "source_read_not_game_tested",
        "input_timeline": None,
    }


def _snapshot(directory):
    return sorted(
        (path.name, path.stat().st_size, path.stat().st_mtime_ns)
        for path in Path(directory).glob("*.json")
    )


def _load_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def run_self_test():
    """在系统临时目录构造两张小地图，断言导入产物的内容与计数。"""
    with tempfile.TemporaryDirectory(prefix="xen_radar_import_") as root:
        root_path = Path(root)
        source = root_path / "source"
        output = root_path / "output"
        output_second = root_path / "output_second"
        source.mkdir()
        output.mkdir()
        ancient = [
            _fixture_entry("ancient", "a1", priority=True, slot=1,
                           position=(1.0, 2.0, 3.0), angles=(10.0, 20.0, 0.0)),
            _fixture_entry("ancient", "a2", priority=True, slot=1,
                           position=(3.0, 2.0, 3.0), angles=(30.0, 40.0, 0.0)),
            _fixture_entry("ancient", "a3", priority=True, slot=None,
                           position=(5.0, 6.0, 7.0), angles=(50.0, 60.0, 0.0)),
            _fixture_entry("ancient", "a4", priority=False, slot=None,
                           position=(8.0, 9.0, 10.0), angles=(70.0, 80.0, 0.0),
                           command="say 缺少 setpos"),
            _fixture_entry("ancient", "a5", side="ct", utility="flash", priority=None, slot=None,
                           position=(-1.0, -2.0, -3.0), angles=None,
                           command="setpos -1 -2 -3; setang 5 6 0"),
            _fixture_entry("ancient", "a6", side="ct", utility="flash", priority=None, slot=None,
                           position=(-4.0, -5.0, -6.0), angles=(7.0, 8.0, 0.0),
                           command="setpos -4 -5 -6"),
            _fixture_entry("ancient", "a7", utility="he", priority=None, slot=None,
                           position=(-7.0, -8.0, -9.0), angles=None,
                           command="setpos -7 -8 -9"),
            _fixture_entry("ancient", "a8", side="both", utility="molotov", priority=None,
                           slot=None, position=(11.0, 12.0, 13.0), angles=(1.0, 2.0, 0.0)),
        ]
        mirage = [
            _fixture_entry("mirage", "b1", side="ct", priority=True, slot=5,
                           position=(4.0, 5.0, 6.0), angles=(90.0, 0.0, 0.0)),
        ]
        write_path = source / "ancient.json"
        write_json(write_path, ancient)
        write_json(source / "mirage.json", mirage)
        write_json(source / MANIFEST_NAME, {"total_items": 999, "maps": [{"map": "ancient"}]})
        sentinel = {"schema_version": 1, "calibrations": {"sentinel": {"keep": True}}}
        write_json(output / "calibrations.json", sentinel)
        before = _snapshot(source)

        result = run_import(source, output, generated_at="2026-12-14T00:00:00Z")
        require(result.calibration_created is False, "已存在的 calibrations.json 被判定为新建")

        library = _load_json(output / "library.json")
        anchors = _load_json(output / "anchors.json")
        spawns = _load_json(output / "spawn_slots.json")
        coverage = _load_json(output / "coverage.json")

        # library.json：模式、来源、总数与排序
        require(library["schema_version"] == 1, "library.schema_version 不是 1")
        require(library["generated_at"] == "2026-12-14T00:00:00Z", "generated_at 未按要求固定")
        require(library["source"] == str(source), "library.source 与 --source 不一致")
        require(library["totals"]["entries"] == 9, "library 总数不是 9")
        require(library["totals"]["utility_type"] == {"smoke": 5, "flash": 2, "he": 1, "molotov": 1},
                f"类型计数不符合夹具：{library['totals']['utility_type']}")
        require(library["totals"]["spawn_priority"] == {"true": 4, "false": 1, "null": 4},
                f"三态计数不符合夹具：{library['totals']['spawn_priority']}")
        require(library["maps"] == {"ancient": 8, "mirage": 1}, "每图计数不符合夹具")
        ids = [entry["id"] for entry in library["entries"]]
        require(ids == ["a1", "a2", "a3", "a4", "a5", "a6", "a7", "a8", "b1"],
                "条目未按 (map, id) 排序或数量不符")

        by_id = {entry["id"]: entry for entry in library["entries"]}
        # command setang 优先，angles 回退，两者皆缺则 null + invalid
        require((by_id["a1"]["yaw"], by_id["a1"]["pitch"]) == (10.0, 20.0), "a1 未采用 angles/命令朝向")
        require((by_id["a5"]["yaw"], by_id["a5"]["pitch"]) == (5.0, 6.0), "a5 未采用 command setang")
        require((by_id["a6"]["yaw"], by_id["a6"]["pitch"]) == (7.0, 8.0), "a6 未回退到 angles")
        require(by_id["a7"]["yaw"] is None and by_id["a7"]["pitch"] is None,
                "a7 缺朝向时 yaw/pitch 不是 null")
        require(by_id["a4"]["valid"] is False, "缺 setpos 的 a4 未标记 invalid")
        require(by_id["a7"]["valid"] is False, "缺朝向的 a7 未标记 invalid")
        require(by_id["a6"]["valid"] is True, "angles 回退的 a6 未标记 valid")
        require(by_id["a3"]["spawn_slot"] is None, "a3 的缺失号位未保持 null")
        require(by_id["a4"]["spawn_priority"] is False, "false 三态被改写")
        require(by_id["a5"]["spawn_priority"] is None, "null 三态被改写")
        require(by_id["a8"]["team"] == "both", "both 队伍语义丢失")

        # 信息采集扩展：保留来源字段、英文标签与唯一英文名
        require(by_id["a1"]["source_file"] == "ancient.json"
                and by_id["a1"]["source_index"] == 0,
                "来源文件/序号未保留")
        require(by_id["a1"]["instructions"] == ["自测条目，不来自真实备用库。"],
                "instructions 未保留")
        require(by_id["a1"]["instructions_en"] is None,
                "未知指令模板不应猜测翻译")
        require(by_id["a1"]["keys_text_en"] == "LMB"
                and by_id["a1"]["movement_en"] == "Standing Throw"
                and by_id["a1"]["side_en"] == "T"
                and by_id["a1"]["utility_type_en"] == "Smoke",
                "英文标签不符合词表")
        require(by_id["a1"]["name_en"] == "T1 测试点 Smoke — A1",
                f"同名消歧或现役风格命名不符：{by_id['a1']['name_en']}")
        require(by_id["a1"]["active_reference"] == [],
                "未提供现役锚点时不应产生参考")
        require(all(anchor.get("name_en") for anchor in anchors["anchors"]),
                "anchors 缺少 name_en")
        require(coverage["fields"]["input_timeline"]["missing"] == 9,
                "input_timeline 缺失统计不符")
        require(coverage["fields"]["spawn_priority"]["missing"] == 4,
                "spawn_priority null 统计不符")
        require(coverage["duplicates"]["by_id"]["extra_rows"] == 0,
                "id 重复统计不符")
        require(coverage["naming"]["unique_names"] == 9
                and coverage["naming"]["duplicate_name_groups"] == 0,
                "英文名唯一性统计不符")
        require(coverage["verification"]["game_tested"] == 0
                and coverage["verification"]["not_game_tested"] == 9,
                "验证状态统计不符")
        require(len(coverage["source_files"]) == 2
                and all(item.get("sha256") for item in coverage["source_files"]),
                "源文件身份未记录")
        require(coverage["manifest"]["present"] is True
                and coverage["manifest"]["matches_total"] is False,
                "manifest 对照未如实记录")

        # anchors.json：全部条目带 valid，source 固定 by-map
        require(anchors["schema_version"] == 1, "anchors.schema_version 不是 1")
        require(len(anchors["anchors"]) == 9, "anchors 数量不是 9")
        require(all(anchor["source"] == "by-map" for anchor in anchors["anchors"]),
                "anchors.source 不是 by-map")
        require(sum(1 for anchor in anchors["anchors"] if anchor["valid"]) == 7,
                "anchors 有效条目数不是 7")

        # spawn_slots.json：只记录号位分布，不写坐标（position 是投掷站位）
        require(spawns["schema_version"] == 1, "spawn_slots.schema_version 不是 1")
        require(set(spawns["maps"]) == {"ancient", "mirage"}, "spawn_slots 地图集合不符")
        require(spawns["maps"]["ancient"]["teams"]["t"]["1"] == 2,
                "ancient/t/1 样本数不符")
        require("x" not in spawns["maps"]["ancient"], "spawn_slots 不应输出出生点坐标")
        require("3" not in spawns["maps"]["ancient"]["teams"]["t"],
                "无号位条目被错误计入 spawn_slots")

        # coverage.json：每图计数、号位、缺失地图与跳过清单
        require(coverage["expected_maps"] == list(EXPECTED_MAPS), "coverage 未报告 8 图基准")
        require(coverage["present_maps"] == ["ancient", "mirage"], "coverage 实际地图不符")
        require(coverage["missing_maps"] == ["anubis", "cache", "dust2", "inferno", "nuke", "overpass"],
                "coverage 缺失地图不符")
        require(coverage["unexpected_maps"] == [], "coverage 基准外地图应为空")
        require(coverage["no_setpos_entries"] == 1, "coverage 无 setpos 计数不是 1")
        require(coverage["invalid_entries"] == 2, "coverage 无效条目数不是 2")
        require(coverage["spawn_priority_true_without_slot"] == 1, "coverage 无号位计数不是 1")
        require(coverage["spawn_priority_true_without_slot_ids"] == ["a3"], "coverage 无号位 id 不符")
        ancient_cov = coverage["maps"]["ancient"]
        require(ancient_cov["entries"] == 8, "ancient 覆盖条目数不是 8")
        require(ancient_cov["present_slots"] == [1], "ancient 出现号位列表不符")
        require(ancient_cov["spawns_slots"] == {"t": [1]}, "ancient spawns 号位列表不符")
        require(ancient_cov["spawn_priority"] == {"true": 3, "false": 1, "null": 4},
                "ancient 三态计数不符")
        require(coverage["maps"]["mirage"]["spawn_priority"] == {"true": 1, "false": 0, "null": 0},
                "mirage 三态计数不符")

        # calibrations.json：已存在不覆盖，缺失时创建空表
        require(_load_json(output / "calibrations.json") == sentinel,
                "已存在的 calibrations.json 被覆盖")
        second = run_import(source, output_second, generated_at="2026-12-14T00:00:00Z")
        require(second.calibration_created is True, "缺失的 calibrations.json 未创建")
        require(_load_json(output_second / "calibrations.json") == {
            "schema_version": 1, "calibrations": {},
        }, "新建的 calibrations.json 内容不符")

        # 只读性：源目录文件集合、字节数与 mtime 均未变化
        require(_snapshot(source) == before, "自测改动了源目录")

    print(
        "自测通过：临时夹具 2 图 9 条，library/anchors/spawn_slots/coverage 计数、"
        "setang 优先与 angles 回退、缺 setpos、缺号位跳过、calibrations 不覆盖均符合预期。"
    )


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="只读导入 by-map 备用库，生成雷达索引、锚点、出生点表与覆盖报告。",
    )
    parser.add_argument("--source", default=DEFAULT_SOURCE, help="备用库目录（默认 by-map 所在桌面路径）")
    parser.add_argument("--output", default=DEFAULT_OUTPUT, help="输出目录（默认 cache/radar）")
    parser.add_argument("--active-anchors",
                        help="只读现役锚点 anchors.json（source=plan 用于命名参考）")
    parser.add_argument("--plans-root",
                        help="只读现役方案目录（读取英文 location 字段）")
    parser.add_argument("--self-test", action="store_true", dest="self_test",
                        help="仅在系统临时目录运行自测，不读写真实备用库")
    args = parser.parse_args(argv)
    if args.self_test:
        try:
            run_self_test()
        except SelfTestFailure as exc:
            print(f"自测失败：{exc}", file=sys.stderr)
            return 1
        except Exception as exc:  # 未预期异常同样按自测失败处理
            print(f"自测失败（未预期异常）：{type(exc).__name__}: {exc}", file=sys.stderr)
            return 1
        return 0
    try:
        result = run_import(
            args.source, args.output,
            active_anchors=args.active_anchors,
            plans_root=args.plans_root,
        )
    except (OSError, ValueError) as exc:
        print(f"导入失败：{exc}", file=sys.stderr)
        return 1
    print_summary(result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
