"""从同一墙面配准的全弹匣测量生成离散候选。无设备接口，只有显式采用才写活动索引。"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys
import uuid
from pathlib import Path

import numpy as np

from import_recoil_profiles import load_weapon_names
from migrate_legacy_recoil_profiles import child, confirmation_sha256, digest, encoded, index_lock, redirected


ROOT = Path(__file__).resolve().parents[1]
INTERVALS = ROOT / "assets/weapon_fire_intervals.json"
CAPACITY = {"ak47": 30, "m4a4": 30, "m4a1_s": 20, "famas": 25, "galil": 35}
MAX_REVISION = (1 << 64) - 1


def require(ok, message):
    if not ok:
        raise ValueError(message)


def finite(value):
    return type(value) in (int, float) and math.isfinite(value)


def unique_object(items):
    result = dict(items)
    require(len(result) == len(items), "JSON 对象含重复字段")
    return result


def read(path, limit=16 * 1024 * 1024):
    require(not redirected(path) and path.is_file() and path.stat().st_size <= limit, "文件类型或大小无效")
    with path.open("rb") as stream:
        raw = stream.read(limit + 1)
    require(len(raw) <= limit, "文件超出限制")
    obj = json.loads(raw.decode("utf-8-sig"), object_pairs_hook=unique_object)
    require(isinstance(obj, dict), "JSON 顶层需要对象")
    return raw, obj


def atomic(path, data, *, replace=False):
    """新文件使用同目录硬链接独占发布，已有曲线永不覆盖。"""
    temp = path.with_name(".capture-" + uuid.uuid4().hex + ".tmp")
    try:
        with temp.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if replace:
            os.replace(temp, path)
        else:
            os.link(temp, path)
    finally:
        temp.unlink(missing_ok=True)
    if path.read_bytes() != data:
        raise OSError("写入回读失败")


def identity(name):
    names = load_weapon_names(ROOT)
    canonical = names.get(name.casefold())
    require(canonical in CAPACITY, "仅支持 AK-47、M4A1-S、M4A4、FAMAS、Galil AR 的明确武器名")
    gsi = next(alias for alias, key in names.items() if key == canonical and alias.startswith("weapon_"))
    return canonical, gsi


def cycle_for(path, canonical, gsi):
    raw, catalog = read(path, 262144)
    row = catalog["weapons"][gsi]
    require(catalog["schema_version"] == 1 and row["weapon_id"] == gsi and row["canonical_id"] == canonical,
            "周期表武器身份不匹配")
    ms = row["min_cycle_ms"]
    require(type(ms) is int and 20 <= ms <= 2000 and finite(row["min_cycle_swallow_rate"]) and
            row["min_cycle_swallow_rate"] == 0 and
            type(row["retest_sample_count"]) is int and row["retest_sample_count"] > 6 and
            row["retest_sample_count"] == row["retest_shots_commanded"] and
            finite(row["retest_swallow_rate"]) and row["retest_swallow_rate"] == 0 and
            re.fullmatch(r"[0-9a-fA-F]{64}", row["retest_video_sha256"]) and
            any(step["commanded_interval_ms"] == ms and step["video_sha256"] == row["retest_video_sha256"]
                and step["shots_commanded"] == step["ammo_events_detected"] == row["retest_sample_count"]
                and step["swallow_rate"] == 0 for step in row["retest_steps"]),
            "缺少同间隔长序列零吞枪复测")
    return ms, digest(raw)


def matrix(rows, size):
    require(isinstance(rows, list) and all(isinstance(row, list) and len(row) == size and
            all(finite(x) and abs(x) <= 1e7 for x in row) for row in rows), "坐标或时间格式无效")
    return np.asarray(rows, dtype=float)


def fit(samples):
    """与 fit_wall_calibration 一致。测量 H 是静止墙面纹理对设备两轴输入的响应。"""
    require(isinstance(samples, list) and 2 <= len(samples) <= 1000, "需要两轴独立标定")
    ids = set()
    for sample in samples:
        key = sample["evidence_id"]
        require(isinstance(key, str) and key.strip() and key not in ids and sample["acknowledged"] is True,
                "标定样本缺少唯一证据或有效回执")
        ids.add(key)
    counts = matrix([s["counts"] for s in samples], 2)
    pixels = matrix([s["pixel_delta"] for s in samples], 2)
    require(np.all(np.trunc(counts) == counts) and np.max(np.abs(counts)) <= 32767 and
            np.linalg.cond(counts) <= 20, "标定 counts 超界或缺少两轴独立激励")
    transpose, _, rank, _ = np.linalg.lstsq(counts, pixels, rcond=None)
    require(rank == 2 and np.linalg.cond(transpose) <= 20, "像素响应秩不足或病态")
    residual = float(np.linalg.norm(counts @ transpose - pixels) / np.linalg.norm(pixels))
    require(residual <= 0.15, "标定归一化残差超过 15%")
    return transpose.T, residual


def measure(doc, ms, capacity):
    """每组以本组首发为零点。时序来自首见帧，只用于核对弹序与间隔。"""
    runs = doc["runs"]
    require(isinstance(runs, list) and 1 <= len(runs) <= 128, "缺少有效全弹匣序列")
    hashes, traces, metrics = set(), [], []
    for run in runs:
        key = run["video_sha256"].lower()
        require(re.fullmatch("[0-9a-f]{64}", key) and key not in hashes, "重复或无效的录像摘要")
        hashes.add(key)
        require(len(run["impacts"]) == capacity, "弹孔数量与满弹匣不一致，拒绝插补")
        points = matrix(run["impacts"], 3)
        times = points[:, 0]
        gaps = np.diff(times)
        require(times[0] >= 0 and np.all(np.abs(gaps - ms) < ms / 2), "弹孔首见时序与周期不匹配")
        offsets = points[:, 1:] - points[0, 1:]
        traces.append(offsets)
        metrics.append({"video_sha256": key, "relative_visible_ms": (times - times[0]).tolist(),
                        "gap_median_ms": float(np.median(gaps)), "offset_px": offsets.tolist(),
                        "rms_from_first_px": float(np.sqrt(np.mean(np.sum(offsets ** 2, axis=1)))),
                        "range_xy_px": np.ptp(offsets, axis=0).tolist()})
    return np.median(traces, axis=0), metrics


def build(doc, intervals, revision, lead_ms=0):
    canonical, gsi = identity(doc["weapon_id"])
    sensitivity = doc["sensitivity"]
    require(finite(sensitivity) and sensitivity > 0, "灵敏度应为正有限数")
    require(type(revision) is int and 1 <= revision <= MAX_REVISION, "曲线版本号无效")
    ms, table_hash = cycle_for(intervals, canonical, gsi)
    require(type(lead_ms) is int and 0 <= lead_ms < ms, "提前量须为小于周期的非负整数毫秒")
    response, residual = fit(doc["calibration"])
    offsets, runs = measure(doc, ms, CAPACITY[canonical])
    # 沿用墙面弹孔模式 H⁻¹ offset。先量化累计位置再差分，避免逐发取整导致尾端漂移。
    counts = np.linalg.solve(response, offsets.T).T
    require(np.isfinite(counts).all() and np.max(np.abs(counts)) <= 1e7, "累计补偿越界")
    rounded = np.rint(counts).astype(np.int64)
    deltas = np.diff(rounded, axis=0)
    require(np.any(deltas) and np.max(np.abs(deltas)) <= 32767, "无可用补偿或单发位移越界")
    events = [[i * ms - lead_ms, int(dx), int(dy)] for i, (dx, dy) in enumerate(deltas, 1)]
    require(events[-1][0] <= 60000, "计划时长越界")
    profile = {"schema_version": 3, "id": "wall_" + canonical, "revision": revision, "weapon_id": canonical,
               "sensitivity": sensitivity, "verified": False, "unit": "device_counts",
               "sample_semantics": "discrete_delta", "events": events}
    report = {"schema_version": 1, "weapon_id": gsi, "min_cycle_ms": ms, "lead_ms": lead_ms,
              "environment_fingerprint": doc.get("environment_fingerprint"),
              "shot_timing_available": False, "physical_output_started": False, "intervals_sha256": table_hash,
              "pixel_response": response.tolist(), "relative_residual": residual, "runs": runs,
              "median_offset_px": offsets.tolist(), "shot_delta_px": np.diff(offsets, axis=0).tolist(),
              "cumulative_counts": counts.tolist(), "rounded_cumulative_counts": rounded.tolist(),
              "confirmation_sha256": confirmation_sha256(profile, gsi)}
    return profile, report


def directory(path):
    require(not redirected(path) and path.is_dir(), "需要已存在且未重定向的目录")
    return path.resolve(strict=True)


def load_index(store):
    path = store / "active.json"
    require(not redirected(path), "拒绝重定向活动索引")
    raw, index = read(path, 65536) if path.exists() else (b"", {"schema_version": 1, "active": {}})
    require(type(index["schema_version"]) is int and index["schema_version"] == 1 and
            isinstance(index["active"], dict) and len(index["active"]) <= 512,
            "活动索引格式无效")
    for key, row in index["active"].items():
        require(re.fullmatch("[a-zA-Z0-9_-]{1,128}", key) and isinstance(row, dict), "活动武器条目无效")
        require(isinstance(row.get("previous", ""), str), "历史版本名无效")
        for name in [row["file"]] + ([row["previous"]] if row.get("previous") else []):
            require(name.casefold() != "active.json" and len(name) <= 133, "活动文件名无效")
            child(store, name)
    return raw, index


def old_profile(store, name, gsi):
    raw, profile = read(child(store, name))
    schema = profile["schema_version"]
    require(schema in (2, 3) and identity(profile["weapon_id"])[1] == gsi and profile["verified"] is True and
            finite(profile["sensitivity"]) and profile["sensitivity"] > 0 and
            type(profile["revision"]) is int and 1 <= profile["revision"] <= MAX_REVISION and
            isinstance(profile["id"], str) and 1 <= len(profile["id"].encode()) <= 128,
            "旧版需为本武器已确认的 schema2 或 schema3")
    if schema == 3:
        require(profile["sample_semantics"] == "discrete_delta" and profile.get("unit", "device_counts") == "device_counts"
                and 1 <= len(profile["events"]) <= 4095, "旧离散曲线格式无效")
        points = matrix(profile["events"], 3)
        require(points[0, 0] > 0 and np.max(np.abs(points[:, 1:].cumsum(axis=0))) <= 1e7, "旧离散累计越界")
    else:
        require(2 <= len(profile["points"]) <= 100000, "旧累计曲线格式无效")
        points = matrix(profile["points"], 3)
        require(np.all(points[0] == 0), "旧累计曲线没有原点")
    require(np.all(np.diff(points[:, 0]) > 0) and points[-1, 0] <= 60000, "旧曲线时间无效")
    if "confirmation_sha256" in profile:
        require(profile["confirmation_sha256"] == confirmation_sha256(profile, gsi), "旧版确认摘要不符")
    return digest(raw), profile


def baseline(store, canonical, gsi):
    before, index = load_index(store)
    names = load_weapon_names(ROOT)
    keys = [k for k in index["active"] if names.get(k.casefold()) == canonical]
    require(not keys or keys == [canonical] or keys == [gsi], "活动武器别名冲突")
    name = index["active"][keys[0]]["file"] if keys else ""
    old_hash, old = old_profile(store, name, gsi) if name else ("", {})
    revision, size, number = 0, 0, 0
    for n, p in enumerate(store.iterdir(), 1):
        require(n <= 1021, "曲线库目录项没有预留新版本、备份与锁的位置")
        if p.suffix != ".json":
            continue
        if p.name == "active.json":
            continue
        number += 1
        size += p.stat().st_size
        require(number < 512 and size < 64 * 1024 * 1024, "已达曲线库容量上限")
        _, row = read(child(store, p.name))
        if names.get(row["weapon_id"].casefold()) == canonical or row["id"] == "wall_" + canonical:
            require(type(row["revision"]) is int and 1 <= row["revision"] < MAX_REVISION, "版本号非法或耗尽")
            revision = max(revision, row["revision"])
    return {"active_sha256": digest(before), "previous": name, "previous_sha256": old_hash,
            "sensitivity": old.get("sensitivity"), "revision": revision + 1, "size": size}


def generate(source, output, intervals=INTERVALS, profiles=None, lead_ms=0):
    raw, doc = read(source)
    canonical, gsi = identity(doc["weapon_id"])
    require(not output.exists() and not redirected(output), "候选输出目录已存在，请另存")
    require(not any((p / "active.json").exists() for p in output.resolve().parents), "候选目录须与活动库分离")
    base = None
    if profiles is not None:
        store = directory(profiles)
        require(not output.resolve().is_relative_to(store), "候选目录须与活动库分离")
        base = baseline(store, canonical, gsi)
    profile, report = build(doc, intervals, base["revision"] if base else 1, lead_ms)
    data = encoded(profile)
    probe = {"events": [{"at_ms": t, "dx": x, "dy": y} for t, x, y in profile["events"]]}
    report.update(source_sha256=digest(raw), candidate_sha256=digest(data), baseline=base,
                  probe_sha256=digest(encoded(probe)))
    output.mkdir(parents=True)
    atomic(output / "candidate.json", data)
    atomic(output / "probe.json", encoded(probe))
    atomic(output / "report.json", encoded(report))
    return report


def compare(source, output):
    """对比独立复测和未压枪样本。仅量化实际输入，不代替现场验收。"""
    folder = directory(output)
    _, report = read(folder / "report.json")
    candidate_data, candidate = read(folder / "candidate.json")
    raw, doc = read(source)
    canonical, gsi = identity(doc["weapon_id"])
    require(digest(candidate_data) == report["candidate_sha256"] == doc["candidate_sha256"] and
            gsi == report["weapon_id"] and canonical == candidate["weapon_id"] and
            finite(doc["sensitivity"]) and doc["sensitivity"] == candidate["sensitivity"],
            "复测候选、武器或灵敏度不一致")
    fingerprint = doc["environment_fingerprint"]
    require(isinstance(fingerprint, str) and fingerprint.strip() and
            fingerprint == report["environment_fingerprint"], "同条件环境指纹缺失或不一致")
    _, trials = measure(doc, report["min_cycle_ms"], CAPACITY[canonical])
    base = report["runs"]
    require({r["video_sha256"] for r in base}.isdisjoint(r["video_sha256"] for r in trials),
            "复测不能复用拟合录像")
    before, after = [float(np.median([run["rms_from_first_px"] for run in rows])) for rows in (base, trials)]
    require(before > 0, "未压枪基线散布为零")
    result = {"candidate_sha256": digest(candidate_data), "measurement_sha256": digest(raw),
              "baseline_runs": len(base), "trial_runs": trials, "baseline_rms_px": before,
              "trial_rms_px": after, "relative_reduction": 1 - after / before}
    atomic(folder / "comparison.json", encoded(result))
    return {k: v for k, v in result.items() if k != "trial_runs"}


def backup_folder(store, confirm):
    require(re.fullmatch("[a-f0-9]{64}", confirm), "确认摘要格式错误")
    root = store / "capture-backups"
    require(not redirected(root) and not redirected(root / confirm), "拒绝重定向备份路径")
    return root / confirm


def switch(store, index):
    after = encoded(index)
    require(len(index["active"]) <= 512 and len(after) <= 65536, "活动索引超出限制")
    atomic(store / "active.json", after, replace=True)
    return digest(after)


def adopt(output, profiles, confirm, intervals=INTERVALS):
    folder, store = directory(output), directory(profiles)
    require(not folder.is_relative_to(store), "候选目录须与活动库分离")
    _, report = read(folder / "report.json")
    data, candidate = read(folder / "candidate.json")
    canonical, gsi = identity(candidate["weapon_id"])
    require(candidate["schema_version"] == 3 and candidate["verified"] is False and
            candidate["unit"] == "device_counts" and candidate["sample_semantics"] == "discrete_delta" and
            candidate["id"] == "wall_" + canonical and candidate["weapon_id"] == canonical and
            finite(candidate["sensitivity"]) and candidate["sensitivity"] > 0 and
            type(candidate["revision"]) is int and report["weapon_id"] == gsi and
            digest(data) == report["candidate_sha256"] and confirmation_sha256(candidate, gsi) ==
            report["confirmation_sha256"] == confirm, "候选或显式确认摘要不符")
    ms, table_hash = cycle_for(intervals, canonical, gsi)
    lead = report["lead_ms"]
    require(table_hash == report["intervals_sha256"] and type(lead) is int and 0 <= lead < ms and
            len(candidate["events"]) == CAPACITY[canonical] - 1, "候选周期表或弹序不符")
    for i, (t, x, y) in enumerate(candidate["events"], 1):
        require(all(type(n) is int for n in (t, x, y)) and t == i * ms - lead and
                max(abs(x), abs(y)) <= 32767, "候选离散事件无效")
    with index_lock(store):
        base = baseline(store, canonical, gsi)
        require(base == report["baseline"] and candidate["revision"] == base["revision"],
                "未绑定活动库或库内版本已变，需重新生成")
        require(base["sensitivity"] is None or candidate["sensitivity"] == base["sensitivity"], "与原活动灵敏度不符")
        before, index = load_index(store)
        require(digest(before) == base["active_sha256"], "索引已变化")
        name = f"{gsi}-r{base['revision']}.json"
        destination = child(store, name)
        require(not destination.exists(), "目标版本已存在")
        data = encoded(dict(candidate, verified=True, confirmation_sha256=confirm))
        require(len(data) + base["size"] <= 64 * 1024 * 1024, "超出曲线总量限制")
        index["active"].pop(canonical, None)
        index["active"][gsi] = {"file": name, "previous": base["previous"]}
        require(len(index["active"]) <= 512 and len(encoded(index)) <= 65536, "活动索引超出限制")
        backup = backup_folder(store, confirm)
        backup.mkdir(parents=True)
        atomic(backup / "active-before.json", before or encoded({"schema_version": 1, "active": {}}))
        receipt = {"weapon_id": gsi, "file": name, "file_sha256": digest(data), "previous": base["previous"],
                   "previous_sha256": base["previous_sha256"], "confirmation_sha256": confirm,
                   "before_sha256": digest((backup / "active-before.json").read_bytes())}
        atomic(backup / "receipt.json", encoded(receipt))
        atomic(destination, data)
        require(old_profile(store, name, gsi)[0] == receipt["file_sha256"], "新版本回读失败")
        require(load_index(store)[0] == before, "索引在保存期间已变化")
        return dict(receipt, active_sha256=switch(store, index))


def rollback(output, profiles):
    folder, store = directory(output), directory(profiles)
    _, report = read(folder / "report.json")
    confirm = report["confirmation_sha256"]
    backup = backup_folder(store, confirm)
    with index_lock(store):
        _, receipt = read(backup / "receipt.json")
        original, old_index = read(backup / "active-before.json", 65536)
        canonical, gsi = identity(report["weapon_id"])
        require(receipt["confirmation_sha256"] == confirm and receipt["weapon_id"] == gsi and
                digest(original) == receipt["before_sha256"], "采用备份不匹配")
        before, index = load_index(store)
        name, previous = receipt["file"], receipt["previous"]
        require(canonical not in index["active"] and index["active"].get(gsi) == {"file": name, "previous": previous},
                "当前活动版本已经变化")
        current_hash, current = old_profile(store, name, gsi)
        require(current_hash == receipt["file_sha256"] and current["confirmation_sha256"] == confirm,
                "当前曲线已变化")
        if previous:
            old_hash, old = old_profile(store, previous, gsi)
            require(old_hash == receipt["previous_sha256"] and old["sensitivity"] == current["sensitivity"] and
                    old_index["active"].get(gsi, old_index["active"].get(canonical))["file"] == previous,
                    "回退曲线与采用前不匹配")
            index["active"][gsi] = {"file": previous, "previous": name}
        else:
            require(gsi not in old_index["active"] and canonical not in old_index["active"], "采用前已有活动条目")
            del index["active"][gsi]
        require(load_index(store)[0] == before, "索引在回退期间已变化")
        return {"weapon_id": gsi, "file": previous, "active_sha256": switch(store, index)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for mode in ("generate", "compare", "adopt", "rollback"):
        sub = commands.add_parser(mode)
        sub.add_argument("--output", type=Path, required=True, help="候选包目录")
        if mode == "compare":
            sub.add_argument("--input", type=Path, required=True, help="同条件独立复测 JSON")
            continue
        sub.add_argument("--profiles-directory", type=Path, required=mode != "generate", help="曲线库目录")
        if mode != "rollback":
            sub.add_argument("--intervals", type=Path, default=INTERVALS, help="阶段一实测表")
        if mode == "generate":
            sub.add_argument("--input", type=Path, required=True, help="标定和全弹匣序列 JSON")
            sub.add_argument("--lead-ms", type=int, default=0, help="距下一发名义时点的提前毫秒数")
        elif mode == "adopt":
            sub.add_argument("--confirm-sha256", required=True, help="明确核对后采用的候选确认摘要")
    args = parser.parse_args()
    try:
        if args.command == "generate":
            report = generate(args.input, args.output, args.intervals, args.profiles_directory, args.lead_ms)
            result = {key: report[key] for key in ("weapon_id", "min_cycle_ms", "candidate_sha256", "confirmation_sha256")}
        elif args.command == "compare":
            result = compare(args.input, args.output)
        elif args.command == "adopt":
            result = adopt(args.output, args.profiles_directory, args.confirm_sha256, args.intervals)
        else:
            result = rollback(args.output, args.profiles_directory)
        print(json.dumps(result, ensure_ascii=False))
        return 0
    except (ValueError, OSError, KeyError, AttributeError, TypeError, OverflowError, RecursionError, np.linalg.LinAlgError) as exc:
        print(f"离散候选操作失败，{exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
