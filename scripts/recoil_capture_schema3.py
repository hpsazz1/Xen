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
CAPACITY = {"ak47": 30, "m4a4": 30, "m4a1_s": 20, "famas": 25, "galil": 35, "mp9": 30, "mac10": 30}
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
    require(canonical in CAPACITY, "仅支持 AK-47、M4A1-S、M4A4、FAMAS、Galil AR、MP9、MAC-10 的明确武器名")
    gsi = next(alias for alias, key in names.items() if key == canonical and alias.startswith("weapon_"))
    return canonical, gsi


def cycle_for(path, canonical, gsi, measured_cycle_ms=None):
    raw, catalog = read(path, 262144)
    weapons = catalog.get("weapons") or {}
    if gsi in weapons:
        row = weapons[gsi]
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
    require(type(measured_cycle_ms) is int and 40 <= measured_cycle_ms <= 2000,
            "周期表未收录该武器且缺少有效实测周期 measured_cycle_ms")
    return measured_cycle_ms, f"measured:{measured_cycle_ms}"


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


def _robust_center(traces):
    """多趟弹孔聚合：<=3 趟沿用严格中位数；>=5 趟采用 20% 截尾均值平滑随机散布。"""
    arr = np.asarray(traces, dtype=float)
    if arr.shape[0] < 5:
        return np.median(arr, axis=0)
    ordered = np.sort(arr, axis=0)
    trim = max(1, int(math.floor(arr.shape[0] * 0.2)))
    return np.mean(ordered[trim:-trim], axis=0)


def _pchip_slopes(t, y):
    """Fritsch-Carlson 保形三次 Hermite 样条节点导数，保证区间单调无过冲。"""
    n = len(t)
    if n < 2:
        return np.zeros_like(y, dtype=float)
    h = np.diff(t)
    delta = np.diff(y) / h
    d = np.zeros(n, dtype=float)
    if n == 2:
        d[0] = d[1] = delta[0]
        return d
    for k in range(1, n - 1):
        if delta[k - 1] * delta[k] > 0.0:
            w1 = 2.0 * h[k] + h[k - 1]
            w2 = h[k] + 2.0 * h[k - 1]
            d[k] = (w1 + w2) / (w1 / delta[k - 1] + w2 / delta[k])
        else:
            d[k] = 0.0
    # 端点非中心三点公式并按保形限幅
    d0 = ((2.0 * h[0] + h[1]) * delta[0] - h[0] * delta[1]) / (h[0] + h[1])
    if d0 * delta[0] <= 0.0:
        d0 = 0.0
    elif delta[0] * delta[1] <= 0.0 and abs(d0) > abs(3.0 * delta[0]):
        d0 = 3.0 * delta[0]
    dn = ((2.0 * h[-1] + h[-2]) * delta[-1] - h[-1] * delta[-2]) / (h[-1] + h[-2])
    if dn * delta[-1] <= 0.0:
        dn = 0.0
    elif delta[-1] * delta[-2] <= 0.0 and abs(dn) > abs(3.0 * delta[-1]):
        dn = 3.0 * delta[-1]
    d[0], d[-1] = d0, dn
    return d


def _eval_pchip(t_nodes, y_nodes, d_nodes, t_query):
    """在单调节点上求值三次 Hermite 样条。"""
    t_q = np.asarray(t_query, dtype=float)
    idx = np.clip(np.searchsorted(t_nodes, t_q, side="right") - 1, 0, len(t_nodes) - 2)
    h = t_nodes[idx + 1] - t_nodes[idx]
    s = (t_q - t_nodes[idx]) / h
    h00 = (2.0 * s - 3.0) * s * s + 1.0
    h10 = ((s - 2.0) * s + 1.0) * s
    h01 = (-2.0 * s + 3.0) * s * s
    h11 = (s - 1.0) * s * s
    return h00 * y_nodes[idx] + h10 * h * d_nodes[idx] + h01 * y_nodes[idx + 1] + h11 * h * d_nodes[idx + 1]


def resample_pchip_events(rounded_cum, ms, lead_ms=0, substep_ms=10):
    """按保形三次样条将逐发累计 counts 重采样为高密度连续子步，硬保证每发累计位移精确守恒。"""
    require(type(substep_ms) is int and 4 <= substep_ms <= ms, "substep_ms 须在 [4, min_cycle_ms] 之间")
    n_shots = len(rounded_cum)
    t_nodes = np.array([0.0] + [float(i * ms - lead_ms) for i in range(1, n_shots)], dtype=float)
    x_nodes = rounded_cum[:, 0].astype(float)
    y_nodes = rounded_cum[:, 1].astype(float)
    dx_slopes = _pchip_slopes(t_nodes, x_nodes)
    dy_slopes = _pchip_slopes(t_nodes, y_nodes)

    events = []
    for k in range(1, n_shots):
        t0, t1 = float(t_nodes[k - 1]), float(t_nodes[k])
        span = t1 - t0
        steps = max(1, int(round(span / float(substep_ms))))
        ts = [round(t0 + span * j / steps, 3) for j in range(1, steps)] + [round(t1, 3)]
        xs = _eval_pchip(t_nodes, x_nodes, dx_slopes, ts)
        ys = _eval_pchip(t_nodes, y_nodes, dy_slopes, ts)
        # 在本发区间内强制起止端精确锚定于 (x_nodes[k-1], y_nodes[k-1]) -> (x_nodes[k], y_nodes[k])
        prev_x, prev_y = float(x_nodes[k - 1]), float(y_nodes[k - 1])
        target_dx = float(x_nodes[k] - x_nodes[k - 1])
        target_dy = float(y_nodes[k] - y_nodes[k - 1])
        acc_dx, acc_dy = 0.0, 0.0
        for j, (tj, xj, yj) in enumerate(zip(ts, xs, ys)):
            if j < len(ts) - 1:
                sdx = round(float(xj - prev_x), 4)
                sdy = round(float(yj - prev_y), 4)
                prev_x += sdx
                prev_y += sdy
                acc_dx += sdx
                acc_dy += sdy
            else:
                sdx = round(target_dx - acc_dx, 4)
                sdy = round(target_dy - acc_dy, 4)
            events.append([float(tj), float(sdx), float(sdy)])
    return events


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
        core_n = min(10, capacity)
        metrics.append({"video_sha256": key, "relative_visible_ms": (times - times[0]).tolist(),
                        "gap_median_ms": float(np.median(gaps)), "offset_px": offsets.tolist(),
                        "rms_from_first_px": float(np.sqrt(np.mean(np.sum(offsets ** 2, axis=1)))),
                        "rms_1_10_px": float(np.sqrt(np.mean(np.sum(offsets[:core_n] ** 2, axis=1)))),
                        "range_xy_px": np.ptp(offsets, axis=0).tolist()})
    return _robust_center(traces), metrics


def _build_from_counts(canonical, gsi, sensitivity, revision, ms, table_hash, response, residual,
                       counts, offsets, runs, doc, lead_ms=0, substep_ms=0, ilc_meta=None):
    require(np.isfinite(counts).all() and np.max(np.abs(counts)) <= 1e7, "累计补偿越界")
    counts = np.array(counts, dtype=float, copy=True)
    counts[0] = [0.0, 0.0]
    rounded = np.rint(counts).astype(np.int64)
    deltas = np.diff(rounded, axis=0)
    require(np.any(deltas) and np.max(np.abs(deltas)) <= 32767, "无可用补偿或单发位移越界")
    if substep_ms and substep_ms > 0:
        events = resample_pchip_events(rounded, ms, lead_ms=lead_ms, substep_ms=substep_ms)
        resample_mode = "pchip"
    else:
        events = [[i * ms - lead_ms, int(dx), int(dy)] for i, (dx, dy) in enumerate(deltas, 1)]
        resample_mode = "none"
    require(1 <= len(events) <= 4095 and events[-1][0] <= 60000, "计划时长或事件数量越界")
    profile = {"schema_version": 3, "id": "wall_" + canonical, "revision": revision, "weapon_id": canonical,
               "sensitivity": sensitivity, "verified": False, "unit": "device_counts",
               "sample_semantics": "discrete_delta", "events": events}
    report = {"schema_version": 1, "weapon_id": gsi, "min_cycle_ms": ms, "lead_ms": lead_ms,
              "substep_ms": int(substep_ms), "resample_mode": resample_mode,
              "environment_fingerprint": doc.get("environment_fingerprint"),
              "shot_timing_available": False, "physical_output_started": False, "intervals_sha256": table_hash,
              "pixel_response": response.tolist(), "relative_residual": residual, "runs": runs,
              "median_offset_px": offsets.tolist(), "shot_delta_px": np.diff(offsets, axis=0).tolist(),
              "cumulative_counts": counts.tolist(), "rounded_cumulative_counts": rounded.tolist(),
              "confirmation_sha256": confirmation_sha256(profile, gsi)}
    if ilc_meta is not None:
        report["ilc"] = ilc_meta
    return profile, report


def build(doc, intervals, revision, lead_ms=0, substep_ms=0):
    canonical, gsi = identity(doc["weapon_id"])
    sensitivity = doc["sensitivity"]
    require(finite(sensitivity) and sensitivity > 0, "灵敏度应为正有限数")
    require(type(revision) is int and 1 <= revision <= MAX_REVISION, "曲线版本号无效")
    ms, table_hash = cycle_for(intervals, canonical, gsi, doc.get("measured_cycle_ms"))
    require(type(lead_ms) is int and 0 <= lead_ms < ms, "提前量须为小于周期的非负整数毫秒")
    require(type(substep_ms) is int and (substep_ms == 0 or 4 <= substep_ms <= ms), "重采样步长无效")
    response, residual = fit(doc["calibration"])
    offsets, runs = measure(doc, ms, CAPACITY[canonical])
    # 沿用墙面弹孔模式 H⁻¹ offset。先量化累计位置再差分，避免逐发取整导致尾端漂移。
    counts = np.linalg.solve(response, offsets.T).T
    return _build_from_counts(canonical, gsi, sensitivity, revision, ms, table_hash, response, residual,
                              counts, offsets, runs, doc, lead_ms=lead_ms, substep_ms=substep_ms)


def ilc_update(parent_dir, residual_source, output, gamma=0.60, core_deadzone_px=4.5, tail_deadzone_px=7.5,
               lead_ms=None, substep_ms=None):
    """基于上一轮候选的挂压枪实测残差执行阻尼 ILC 闭环更新，仅修正超出自然散布死区的系统漂移。"""
    p_dir = directory(parent_dir)
    _, p_report = read(p_dir / "report.json")
    p_cand_raw, p_cand = read(p_dir / "candidate.json")
    raw_res, res_doc = read(residual_source)
    canonical, gsi = identity(res_doc["weapon_id"])
    require(gsi == p_report["weapon_id"] and canonical == p_cand["weapon_id"] and
            digest(p_cand_raw) == p_report["candidate_sha256"] == res_doc["candidate_sha256"] and
            finite(res_doc["sensitivity"]) and res_doc["sensitivity"] == p_cand["sensitivity"],
            "ILC 残差样本与父候选武器/摘要/灵敏度不一致")
    require(isinstance(res_doc.get("environment_fingerprint"), str) and
            res_doc["environment_fingerprint"] == p_report["environment_fingerprint"],
            "ILC 残差样本环境指纹不一致")
    require(0.1 <= gamma <= 1.0 and core_deadzone_px >= 0 and tail_deadzone_px >= 0, "ILC 超参无效")
    require(not output.exists() and not redirected(output), "ILC 新候选目录已存在，请另存")
    require(not any((p / "active.json").exists() for p in output.resolve().parents), "候选目录须与活动库分离")

    ms = int(p_report["min_cycle_ms"])
    new_lead = int(p_report["lead_ms"]) if lead_ms is None else int(lead_ms)
    new_substep = int(p_report.get("substep_ms", 0)) if substep_ms is None else int(substep_ms)
    require(0 <= new_lead < ms and (new_substep == 0 or 4 <= new_substep <= ms), "ILC 时序参数无效")

    res_offsets, res_runs = measure(res_doc, ms, CAPACITY[canonical])
    base_hashes = {r["video_sha256"] for r in p_report["runs"]}
    require(base_hashes.isdisjoint(r["video_sha256"] for r in res_runs), "ILC 残差录像不能与基线拟合录像重复")

    response = np.asarray(p_report["pixel_response"], dtype=float)
    prev_counts = np.asarray(p_report["cumulative_counts"], dtype=float)
    delta_counts = np.linalg.solve(response, res_offsets.T).T

    updated_counts = np.array(prev_counts, dtype=float, copy=True)
    updated_shots = []
    skipped_deadzone_shots = []
    for k in range(1, CAPACITY[canonical]):
        err_px = res_offsets[k]
        err_mag = float(math.hypot(float(err_px[0]), float(err_px[1])))
        dz = core_deadzone_px if k < 10 else tail_deadzone_px
        if err_mag <= dz:
            skipped_deadzone_shots.append(k + 1)
            continue
        # 平滑软阈值：只修正超出自然散布死区的有效漂移分量，避免把随机散布过拟合进曲线
        scale = gamma * ((err_mag - dz * 0.5) / err_mag)
        step = delta_counts[k] * scale
        updated_counts[k] = prev_counts[k] + step
        updated_shots.append({
            "shot": k + 1,
            "residual_px": [round(float(err_px[0]), 3), round(float(err_px[1]), 3)],
            "residual_mag_px": round(err_mag, 3),
            "applied_counts_delta": [round(float(step[0]), 3), round(float(step[1]), 3)],
        })

    prev_round = int((p_report.get("ilc") or {}).get("round", 0))
    ilc_meta = {
        "round": prev_round + 1,
        "parent_candidate_sha256": p_report["candidate_sha256"],
        "residual_measurement_sha256": digest(raw_res),
        "gamma": float(gamma),
        "core_deadzone_px": float(core_deadzone_px),
        "tail_deadzone_px": float(tail_deadzone_px),
        "residual_rms_1_10_px": float(np.median([r["rms_1_10_px"] for r in res_runs])),
        "residual_rms_full_px": float(np.median([r["rms_from_first_px"] for r in res_runs])),
        "updated_shot_count": len(updated_shots),
        "skipped_deadzone_shots": skipped_deadzone_shots,
        "updated_shots": updated_shots,
    }
    profile, report = _build_from_counts(
        canonical, gsi, p_cand["sensitivity"], int(p_cand["revision"]), ms, p_report["intervals_sha256"],
        response, float(p_report["relative_residual"]), updated_counts,
        np.asarray(p_report["median_offset_px"], dtype=float), p_report["runs"], res_doc,
        lead_ms=new_lead, substep_ms=new_substep, ilc_meta=ilc_meta,
    )
    data = encoded(profile)
    probe = {"events": [{"at_ms": t, "dx": x, "dy": y} for t, x, y in profile["events"]]}
    report.update(source_sha256=p_report["source_sha256"], candidate_sha256=digest(data),
                  baseline=p_report.get("baseline"), probe_sha256=digest(encoded(probe)))
    output.mkdir(parents=True)
    atomic(output / "candidate.json", data)
    atomic(output / "probe.json", encoded(probe))
    atomic(output / "report.json", encoded(report))
    return report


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


def generate(source, output, intervals=INTERVALS, profiles=None, lead_ms=0, substep_ms=0):
    raw, doc = read(source)
    canonical, gsi = identity(doc["weapon_id"])
    require(not output.exists() and not redirected(output), "候选输出目录已存在，请另存")
    require(not any((p / "active.json").exists() for p in output.resolve().parents), "候选目录须与活动库分离")
    base = None
    if profiles is not None:
        store = directory(profiles)
        require(not output.resolve().is_relative_to(store), "候选目录须与活动库分离")
        base = baseline(store, canonical, gsi)
    profile, report = build(doc, intervals, base["revision"] if base else 1, lead_ms, substep_ms)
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
    before_10 = float(np.median([
        run.get("rms_1_10_px", float(np.sqrt(np.mean(np.sum(np.asarray(run["offset_px"])[:10] ** 2, axis=1)))))
        for run in base
    ]))
    after_10 = float(np.median([run["rms_1_10_px"] for run in trials]))
    require(before > 0, "未压枪基线散布为零")
    result = {"candidate_sha256": digest(candidate_data), "measurement_sha256": digest(raw),
              "baseline_runs": len(base), "trial_runs": trials, "baseline_rms_px": before,
              "trial_rms_px": after, "relative_reduction": 1 - after / before,
              "baseline_rms_1_10_px": before_10, "trial_rms_1_10_px": after_10,
              "relative_reduction_1_10": (1 - after_10 / before_10) if before_10 > 0 else 0.0}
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
    measured_ms = report["min_cycle_ms"] if str(report.get("intervals_sha256", "")).startswith("measured:") else None
    ms, table_hash = cycle_for(intervals, canonical, gsi, measured_ms)
    lead = report["lead_ms"]
    substep_ms = int(report.get("substep_ms", 0))
    resample_mode = report.get("resample_mode", "none")
    require(table_hash == report["intervals_sha256"] and type(lead) is int and 0 <= lead < ms,
            "候选周期表或提前量不符")
    if substep_ms == 0 and resample_mode == "none":
        require(len(candidate["events"]) == CAPACITY[canonical] - 1, "候选弹序数量不符")
        for i, (t, x, y) in enumerate(candidate["events"], 1):
            require(all(type(n) is int for n in (t, x, y)) and t == i * ms - lead and
                    max(abs(x), abs(y)) <= 32767, "候选离散事件无效")
    else:
        require(resample_mode == "pchip" and 4 <= substep_ms <= ms and
                1 <= len(candidate["events"]) <= 4095, "重采样候选元数据或事件数量无效")
        prev_t = 0.0
        sum_x, sum_y = 0.0, 0.0
        for ev in candidate["events"]:
            require(isinstance(ev, list) and len(ev) == 3 and all(finite(n) for n in ev), "重采样事件格式无效")
            t, x, y = float(ev[0]), float(ev[1]), float(ev[2])
            require(prev_t < t <= 60000.0 and max(abs(x), abs(y)) <= 32767.0, "重采样事件时间或位移越界")
            prev_t = t
            sum_x += x
            sum_y += y
        expected_end = report["rounded_cumulative_counts"][-1]
        require(abs(sum_x - float(expected_end[0])) <= 1e-3 and abs(sum_y - float(expected_end[1])) <= 1e-3,
                "重采样候选累计位移不守恒")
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
    for mode in ("generate", "ilc-update", "compare", "adopt", "rollback"):
        sub = commands.add_parser(mode)
        sub.add_argument("--output", type=Path, required=True, help="候选包目录")
        if mode == "compare":
            sub.add_argument("--input", type=Path, required=True, help="同条件独立复测 JSON")
            continue
        if mode == "ilc-update":
            sub.add_argument("--parent", type=Path, required=True, help="上一轮候选包目录")
            sub.add_argument("--input", type=Path, required=True, help="挂父候选压枪复测 JSON")
            sub.add_argument("--gamma", type=float, default=0.60, help="ILC 阻尼更新系数")
            sub.add_argument("--core-deadzone-px", type=float, default=4.5, help="前10发自然散布死区(px)")
            sub.add_argument("--tail-deadzone-px", type=float, default=7.5, help="中后段自然散布死区(px)")
            sub.add_argument("--lead-ms", type=int, default=None, help="覆盖提前毫秒数")
            sub.add_argument("--substep-ms", type=int, default=None, help="覆盖 PCHIP 子步毫秒数")
            continue
        sub.add_argument("--profiles-directory", type=Path, required=mode != "generate", help="曲线库目录")
        if mode != "rollback":
            sub.add_argument("--intervals", type=Path, default=INTERVALS, help="阶段一实测表")
        if mode == "generate":
            sub.add_argument("--input", type=Path, required=True, help="标定和全弹匣序列 JSON")
            sub.add_argument("--lead-ms", type=int, default=0, help="距下一发名义时点的提前毫秒数")
            sub.add_argument("--substep-ms", type=int, default=0, help="PCHIP 连续重采样步长毫秒数(0=单发整数)")
        elif mode == "adopt":
            sub.add_argument("--confirm-sha256", required=True, help="明确核对后采用的候选确认摘要")
    args = parser.parse_args()
    try:
        if args.command == "generate":
            report = generate(args.input, args.output, args.intervals, args.profiles_directory, args.lead_ms, args.substep_ms)
            result = {key: report[key] for key in ("weapon_id", "min_cycle_ms", "candidate_sha256", "confirmation_sha256")}
        elif args.command == "ilc-update":
            report = ilc_update(args.parent, args.input, args.output, args.gamma,
                                args.core_deadzone_px, args.tail_deadzone_px, args.lead_ms, args.substep_ms)
            result = {key: report[key] for key in ("weapon_id", "min_cycle_ms", "candidate_sha256", "confirmation_sha256", "ilc")}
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
