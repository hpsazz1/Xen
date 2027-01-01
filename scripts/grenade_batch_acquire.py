#!/usr/bin/env python3
"""CS2 私人训练场五图高频道具批量自动采集、KMBOX 画中画落点验证与复核发布脚本。

子阶段：
- capture      : 主机 CS2 保持辅机 Xen.exe 在线，逐条 setpos/setang/getpos 校验、采集雷达坐标、
                 主屏 aim.png（缺失时补采 noclip 第三人称 standing.png），落盘至本地暂存目录。
- throw-verify : 优雅停止辅机 Xen.exe，使用新版 kmbox_net_client.ps1 -Mode grenade_throw
                 有界试投 1 发真实物理投掷并截取画中画落点图；finally 自动优雅重启辅机 Xen.exe。
- publish      : 仅对采图成功且试投 cleanup_unknown=false 的条目打包、契约校验、增量同步辅机
                 references/packages/by-map-captures/station-radar.json，生成 review.html 复核页。
                 不在用户复核前自动将新条目写入 review-marks.json 为 keep。
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from datetime import datetime, timezone
import hashlib
import html
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import time
import urllib.request
import uuid
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
TOOLS_CAPTURE = ROOT / "tools" / "grenade_capture"
for p in (str(HERE), str(TOOLS_CAPTURE)):
    if p not in sys.path:
        sys.path.insert(0, p)

import auto_stop_host_guard as host_guard  # noqa: E402
import auxiliary_worker_ctl as aux_ctl  # noqa: E402
import cs2_f8_bridge as bridge  # noqa: E402
import cs2_practice_session as practice  # noqa: E402
import reference_assets as ref_assets  # noqa: E402
import screen_capture  # noqa: E402

DEFAULT_WORKDIR = ROOT / "temp" / "XEN-GRENADE-5MAP-EXPAND-20270102"
DEFAULT_AUX_HOST = "xen-aux"
DEFAULT_AUX_SMB_PKG = Path(r"\\192.168.3.20\XenLab$\releases\Xen-current")
DEFAULT_AUX_LOCAL_CFG = r"C:\XenLab\releases\Xen-current\config.ini"
DEFAULT_AUX_SMB_TEMP = Path(r"\\192.168.3.20\XenLab$\temp\grenade-verify")
DEFAULT_AUX_LOCAL_TEMP = r"C:\XenLab\temp\grenade-verify"
DEFAULT_AUX_URL = "http://192.168.3.20:5015"
KMBOX_CLIENT_PS1 = HERE / "kmbox_net_client.ps1"

WASD_BITS = {"W": 1, "A": 2, "S": 4, "D": 8}
SETTLE_SECONDS = {"smoke": 4.2, "molotov": 3.2, "flash": 2.0}
GRENADE_WEAPONS = {
    ("smoke", "T"): "weapon_smokegrenade",
    ("smoke", "CT"): "weapon_smokegrenade",
    ("flash", "T"): "weapon_flashbang",
    ("flash", "CT"): "weapon_flashbang",
    ("molotov", "T"): "weapon_molotov",
    ("molotov", "CT"): "weapon_incgrenade",
}


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).isoformat()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def angle_diff_deg(a: float, b: float) -> float:
    return abs(((a - b + 180.0) % 360.0) - 180.0)


def pos_dist(a: tuple[float, float, float] | list[float], b: dict) -> float:
    return math.sqrt((a[0] - b["x"]) ** 2 + (a[1] - b["y"]) ** 2 + (a[2] - b["z"]) ** 2)


def actions_to_kmbox_events(actions: list[dict], *, tail_ms: int = 120) -> tuple[list[dict], int]:
    """将方案 schema3 actions 数组转换为全状态快照事件序列。

    每个事件显式携带 {at_ms, left, right, wasd, space, ctrl, shift}，
    避免重叠按键（如蹲姿 Ctrl 与 W 跳投）在后发事件中互相覆盖。
    """
    if not isinstance(actions, list) or not actions:
        raise ValueError("actions 必须为非空数组")
    intervals: list[tuple[int, int, str, str]] = []
    for act in actions:
        if not isinstance(act, dict):
            raise ValueError("action 条目必须是对象")
        atype = str(act.get("type") or "")
        start = int(act.get("start_ms"))
        dur = int(act.get("duration_ms"))
        if start < 0 or dur <= 0:
            raise ValueError(f"非法动作时序: {act}")
        end = start + dur
        if atype == "button":
            btn = str(act.get("button") or "").lower()
            if btn not in ("left", "right"):
                raise ValueError(f"不支持的鼠标按钮: {btn}")
            intervals.append((start, end, "button", btn))
        elif atype == "key":
            key = str(act.get("key") or "").upper()
            if key in ("CTRL", "LCTRL", "LEFT_CTRL"):
                key = "CTRL"
            elif key in ("SHIFT", "LSHIFT", "LEFT_SHIFT"):
                key = "SHIFT"
            elif key not in ("W", "A", "S", "D", "SPACE"):
                raise ValueError(f"不支持的键盘键位: {key}")
            intervals.append((start, end, "key", key))
        else:
            raise ValueError(f"不支持的动作类型: {atype}")

    timestamps = sorted({t for s, e, _, _ in intervals for t in (s, e)})
    if not timestamps:
        raise ValueError("动作时间点为空")

    events: list[dict] = []
    for t in timestamps:
        left = False
        right = False
        wasd = 0
        space = False
        ctrl = False
        shift = False
        for s, e, kind, name in intervals:
            if s <= t < e:
                if kind == "button":
                    if name == "left":
                        left = True
                    elif name == "right":
                        right = True
                else:
                    if name in WASD_BITS:
                        wasd |= WASD_BITS[name]
                    elif name == "SPACE":
                        space = True
                    elif name == "CTRL":
                        ctrl = True
                    elif name == "SHIFT":
                        shift = True
        ev = {
            "at_ms": int(t),
            "left": left,
            "right": right,
            "wasd": int(wasd),
            "space": space,
            "ctrl": ctrl,
            "shift": shift,
        }
        if not events or any(events[-1][k] != ev[k] for k in ("left", "right", "wasd", "space", "ctrl", "shift")):
            events.append(ev)

    if len(events) > 32:
        raise ValueError(f"转换后事件过多: {len(events)} > 32")
    last_t = int(events[-1]["at_ms"])
    duration_ms = min(3500, last_t + max(60, int(tail_ms)))
    if duration_ms < last_t:
        raise ValueError(f"动作总时长超出上限: {last_t}ms")
    return events, duration_ms


def http_get_json(url: str, timeout: float = 2.5) -> dict:
    with urllib.request.urlopen(url, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


def http_post_json(url: str, body: dict, timeout: float = 3.0) -> tuple[int, dict]:
    data = json.dumps(body).encode("utf-8")
    req = urllib.request.Request(url, data=data, method="POST", headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8", errors="replace"))
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", errors="replace")
        try:
            return exc.code, json.loads(raw)
        except Exception:
            return exc.code, {"ok": False, "error": raw[:200]}


def get_radar_self_color(aux_url: str) -> tuple[str, str]:
    ctx = http_get_json(f"{aux_url}/context.json", timeout=2.5)
    color = str(ctx.get("radar_self_color") or "auto")
    gen = str(ctx.get("generation") or "")
    return color, gen


def set_radar_self_color(aux_url: str, color: str) -> bool:
    cur_color, gen = get_radar_self_color(aux_url)
    if cur_color == color:
        return True
    if not gen:
        return False
    code, resp = http_post_json(f"{aux_url}/radar/self-color.json", {"color": color, "generation": gen}, timeout=3.0)
    if code not in (200, 202) or resp.get("ok") is False:
        return False
    after, _ = get_radar_self_color(aux_url)
    return after == color


def align_practice_radar_color(aux_url: str, candidates: tuple[str, ...] = ("green", "yellow", "blue", "orange", "purple", "auto")) -> dict | None:
    try:
        rp = http_get_json(f"{aux_url}/radar/position.json", timeout=1.5)
        if rp.get("valid"):
            return rp
        # 若辅机未收到任何实时 OBS 雷达帧（age_ms == 0 且未检测到图标），直接跳过切色探测
        if int(rp.get("age_ms") or 0) == 0 and int(rp.get("circle_count") or 0) == 0:
            return None
    except Exception:
        return None
    for col in candidates:
        if not set_radar_self_color(aux_url, col):
            continue
        deadline = time.monotonic() + 1.4
        while time.monotonic() < deadline:
            try:
                rp = http_get_json(f"{aux_url}/radar/position.json", timeout=1.2)
                if rp.get("valid"):
                    return rp
            except Exception:
                pass
            time.sleep(0.15)
    return None


def sample_radar_position(aux_url: str, samples: int = 3, interval_s: float = 0.08) -> dict:
    valid_frames: list[dict] = []
    last_raw: dict = {}
    for i in range(samples):
        try:
            rp = http_get_json(f"{aux_url}/radar/position.json", timeout=1.5)
            last_raw = rp
            if rp.get("valid") and rp.get("radar_x") is not None and rp.get("radar_y") is not None:
                valid_frames.append(rp)
        except Exception as exc:
            last_raw = {"valid": False, "error": type(exc).__name__}
        if i + 1 < samples:
            time.sleep(interval_s)
    if not valid_frames:
        return {"valid": False, "reason": last_raw.get("reason", last_raw.get("error", "no_valid_frame")), "raw": last_raw}
    med = dict(valid_frames[len(valid_frames) // 2])
    for k in ("radar_x", "radar_y", "x", "y", "yaw_game"):
        vals = [float(f[k]) for f in valid_frames if f.get(k) is not None]
        if vals:
            med[k] = statistics.median(vals)
    med["valid"] = True
    med["captured_at"] = utc_now_iso()
    med["valid_samples"] = len(valid_frames)
    return med


def ensure_map_and_range(map_name: str) -> None:
    st = practice.cmd_status_dict() if hasattr(practice, "cmd_status_dict") else None
    cur_map = None
    if st and isinstance(st.get("context"), dict):
        cur_map = st["context"].get("map")
    hwnd = bridge.find_cs2_hwnd()
    if not hwnd:
        rc = practice.main(["ensure", "--map", map_name])
        if rc != 0:
            raise RuntimeError(f"启动 CS2 进入 {map_name} 失败 (rc={rc})")
    elif cur_map != map_name:
        rc = practice.main(["switch-map", "--map", map_name])
        if rc != 0:
            raise RuntimeError(f"切换地图至 {map_name} 失败 (rc={rc})")
    rc = practice.main(["setup-range", "--map", map_name, "--bots", "0"])
    if rc != 0:
        # 退化尝试直接下发练习参数
        practice.focus_force_or_noop() if hasattr(practice, "focus_force_or_noop") else None
    ok, _ = bridge.exec_cmds([
        "sv_cheats 1",
        "bot_kick",
        "mp_freezetime 0",
        "mp_roundtime_defuse 60",
        "mp_roundtime 60",
        "mp_buy_anywhere 1",
        "sv_infinite_ammo 1",
        "ammo_grenade_limit_total 5",
        "sv_grenade_trajectory_prac_pipreview 1",
        "sv_grenade_trajectory_prac_trailtime 8",
        "cl_drawhud_force_radar 1",
        "noclip 0",
    ])
    if not ok:
        raise RuntimeError(f"下发 {map_name} 训练场参数失败")
    time.sleep(0.5)


def pose_errors(target_pos: list[float], target_ang: list[float], actual: dict, *, crouch: bool = False) -> dict:
    d_xy = math.hypot(target_pos[0] - actual["x"], target_pos[1] - actual["y"])
    dz = actual["z"] - target_pos[2]
    # CS2 setpos 设置脚底坐标，getpos 返回眼高坐标（站姿 ~+64u，蹲姿 ~+46u）
    expected_eye = 46.0 if crouch else 64.0
    eye_err = min(abs(dz), abs(dz - expected_eye), abs(dz - 64.0), abs(dz - 46.0))
    d_pitch = abs(target_ang[0] - actual["pitch"])
    d_yaw = angle_diff_deg(target_ang[1], actual["yaw"])
    return {
        "ok": d_xy <= 2.5 and eye_err <= 14.0 and d_pitch <= 0.35 and d_yaw <= 0.35,
        "xy_err": round(d_xy, 3),
        "dz": round(dz, 3),
        "eye_err": round(eye_err, 3),
        "pitch_err": round(d_pitch, 3),
        "yaw_err": round(d_yaw, 3),
    }


def load_radar_calibrations(aux_smb_pkg: Path) -> dict[str, dict]:
    cal_path = aux_smb_pkg / "cache" / "radar" / "calibrations.json"
    if not cal_path.is_file():
        return {}
    try:
        doc = json.loads(cal_path.read_text(encoding="utf-8-sig"))
        return dict(doc.get("calibrations") or {})
    except Exception:
        return {}


def calibrated_radar_position(item: dict, calibrations: dict[str, dict]) -> dict | None:
    cal = calibrations.get(item["map"])
    if not cal or not cal.get("valid"):
        return None
    try:
        a, b, c, d = float(cal["a"]), float(cal["b"]), float(cal["c"]), float(cal["d"])
    except (KeyError, TypeError, ValueError):
        return None
    wx, wy = float(item["setpos"][0]), float(item["setpos"][1])
    rx = a * wx + b
    ry = c * wy + d
    return {
        "valid": True,
        "radar_x": rx,
        "radar_y": ry,
        "x": wx,
        "y": wy,
        "yaw_game": float(item["setang"][1]),
        "spawn_slot": 0,
        "source": "calibration_affine",
        "calibration_residual_px": float(cal.get("residual_px") or 0.0),
        "captured_at": utc_now_iso(),
    }


def ensure_map_simple(map_name: str) -> None:
    hwnd = bridge.find_cs2_hwnd()
    if not hwnd:
        args = ["ensure", "--preset", "mirage_practice", "--map", map_name, "--workshop-id", ""]
        res = subprocess.run([sys.executable, "-I", "-B", str(HERE / "cs2_practice_session.py"), *args], check=False)
        if res.returncode != 0:
            raise RuntimeError(f"cs2_practice_session ensure {map_name} 失败 rc={res.returncode}")
    else:
        # 校验当前地图
        ok, reply = bridge.exec_cmds(["status"])
        need_switch = (not ok) or (map_name not in reply)
        if need_switch:
            res = subprocess.run([sys.executable, "-I", "-B", str(HERE / "cs2_practice_session.py"), "switch-map", "--map", map_name], check=False)
            if res.returncode != 0:
                raise RuntimeError(f"cs2_practice_session switch-map {map_name} 失败 rc={res.returncode}")
    practice.force_focus_cs2()
    ok, _ = bridge.exec_cmds([
        "sv_cheats 1",
        "bot_quota 0",
        "bot_kick",
        "mp_autoteambalance 0",
        "mp_limitteams 0",
        "mp_freezetime 0",
        "mp_roundtime_defuse 60",
        "mp_roundtime 60",
        "mp_ignore_round_win_conditions 1",
        "mp_respawn_on_death_ct 1",
        "mp_respawn_on_death_t 1",
        "sv_infinite_ammo 1",
        "ammo_grenade_limit_total 5",
        "sv_grenade_trajectory_prac_pipreview 1",
        "sv_grenade_trajectory_prac_trailtime 8",
        "cl_drawhud_force_radar 1",
    ])
    if not ok:
        raise RuntimeError(f"下发 {map_name} 训练场配置失败")
    time.sleep(0.8)


def switch_team(team: str) -> None:
    cmd = "jointeam 2" if team == "T" else "jointeam 3"
    ok, _ = bridge.exec_cmds([cmd])
    if not ok:
        raise RuntimeError(f"切换阵营 {team} 失败")
    time.sleep(5.5)


def teleport_and_verify(item: dict, *, retries: int = 1) -> dict:
    weapon = GRENADE_WEAPONS[(item["utility"], item["team"])]
    pos = item["setpos"]
    ang = item["setang"]
    cmd = f"give {weapon}; use {weapon}; setpos {pos[0]:.6f} {pos[1]:.6f} {pos[2]:.6f}; setang {ang[0]:.6f} {ang[1]:.6f} 0.000000"
    last_err = ""
    for attempt in range(retries + 1):
        ok, _ = bridge.exec_cmds([cmd])
        if not ok:
            last_err = "EXEC_TELEPORT_FAILED"
            continue
        time.sleep(0.22)
        actual = bridge.get_pos(timeout_s=3.0)
        if not actual:
            last_err = "GETPOS_FAILED"
            continue
        err = pose_errors(pos, ang, actual, crouch=bool(item.get("crouch")))
        if err["ok"]:
            return {"ok": True, "pos_err": err["xy_err"], "dz": err["dz"], "eye_err": err["eye_err"], "pitch_err": err["pitch_err"], "yaw_err": err["yaw_err"], "attempt": attempt + 1, "actual": actual}
        last_err = f"POSE_ERR xy={err['xy_err']:.2f} dz={err['dz']:.2f} pitch={err['pitch_err']:.2f} yaw={err['yaw_err']:.2f}"
        time.sleep(0.15)
    return {"ok": False, "error": last_err}


def capture_standing_noclip(item: dict, dest_png: Path) -> bool:
    pos = item["setpos"]
    yaw_rad = math.radians(item["setang"][1])
    cam_x = pos[0] - 90.0 * math.cos(yaw_rad)
    cam_y = pos[1] - 90.0 * math.sin(yaw_rad)
    cam_z = pos[2] + 55.0
    dx, dy, dz = pos[0] - cam_x, pos[1] - cam_y, pos[2] - cam_z
    horiz = math.hypot(dx, dy)
    look_pitch = math.degrees(math.atan2(-dz, horiz))
    look_yaw = math.degrees(math.atan2(dy, dx))
    try:
        bridge.exec_cmds(["noclip 1"])
        time.sleep(0.08)
        bridge.exec_cmds([f"setpos {cam_x:.3f} {cam_y:.3f} {cam_z:.3f}; setang {look_pitch:.3f} {look_yaw:.3f} 0"])
        time.sleep(0.28)
        screen_capture.capture_primary(dest_png)
        return dest_png.is_file()
    finally:
        bridge.exec_cmds(["noclip 0"])
        time.sleep(0.08)
        teleport_and_verify(item, retries=0)


def filter_candidates(doc: dict, maps: list[str] | None, limit: int | None) -> list[dict]:
    items = list(doc["candidates"])
    if maps:
        allowed = set(maps)
        items = [x for x in items if x["map"] in allowed]
    if limit is not None and limit > 0:
        # 小批量试跑尽量兼顾不同道具类型
        by_u: dict[str, list[dict]] = defaultdict(list)
        for x in items:
            by_u[x["utility"]].append(x)
        picked: list[dict] = []
        order = ("smoke", "molotov", "flash")
        idx = 0
        while len(picked) < limit:
            progressed = False
            for u in order:
                if idx < len(by_u[u]) and len(picked) < limit:
                    picked.append(by_u[u][idx])
                    progressed = True
            if not progressed:
                break
            idx += 1
        items = picked
    return items


def load_json_safe(path: Path, default):
    if path.is_file():
        try:
            return json.loads(path.read_text(encoding="utf-8-sig"))
        except Exception:
            return default
    return default


def save_json(path: Path, value) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def run_capture_phase(args) -> int:
    workdir: Path = args.workdir
    candidates_doc = json.loads((workdir / "candidates.json").read_text(encoding="utf-8-sig"))
    items = filter_candidates(candidates_doc, args.maps, args.limit)
    if not items:
        print("没有匹配的候选点位")
        return 1

    results_path = workdir / "capture_results.json"
    existing_results: dict[str, dict] = {}
    if args.resume:
        prev = load_json_safe(results_path, {})
        existing_results = dict(prev.get("items") or {})

    orig_color, _ = get_radar_self_color(args.aux_url)
    calibrations = load_radar_calibrations(args.aux_smb_pkg)
    print(f"[capture] 辅机原雷达锁色: {orig_color}，已加载标定地图: {len(calibrations)}，计划采集 {len(items)} 条")

    grouped: dict[str, dict[str, list[dict]]] = defaultdict(lambda: defaultdict(list))
    for item in items:
        if args.resume and existing_results.get(item["plan_id"], {}).get("capture_ok"):
            continue
        grouped[item["map"]][item["team"]].append(item)

    aux_refs = args.aux_smb_pkg / "cache" / "grenade" / "references"
    stage_root = workdir / "stage"
    stage_refs = stage_root / "references"
    stage_caps = stage_root / "by-map-captures"

    try:
        for map_name, teams in grouped.items():
            print(f"[capture] 切换并初始化地图: {map_name}")
            ensure_map_simple(map_name)
            aligned = align_practice_radar_color(args.aux_url)
            print(f"[capture] {map_name} 雷达对齐: valid={bool(aligned and aligned.get('valid'))}")
            for team, t_items in teams.items():
                switch_team(team)
                for idx, item in enumerate(t_items, 1):
                    pid = item["plan_id"]
                    stem = item["plan_stem"]
                    practice.force_focus_cs2()
                    pose_res = teleport_and_verify(item, retries=1)
                    if not pose_res["ok"]:
                        print(f"  [{idx}/{len(t_items)}] FAIL pose {pid}: {pose_res['error']}")
                        existing_results[pid] = {"plan_id": pid, "map": map_name, "team": team, "utility": item["utility"], "capture_ok": False, "error": pose_res["error"]}
                        save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
                        continue
                    crouched = False
                    try:
                        if item.get("crouch"):
                            bridge.exec_cmds(["+duck"])
                            crouched = True
                            time.sleep(0.45)
                        radar_pos = sample_radar_position(args.aux_url, samples=3, interval_s=0.08)
                        if not radar_pos.get("valid"):
                            cal_rp = calibrated_radar_position(item, calibrations)
                            if cal_rp:
                                radar_pos = cal_rp
                        ref_dir = stage_refs / stem
                        ref_dir.mkdir(parents=True, exist_ok=True)
                        aim_png = ref_dir / "aim.png"
                        w, h = screen_capture.capture_primary(aim_png)
                        geom = ref_assets.geometry_for(w, h)

                        standing_src = aux_refs / stem / "standing.png"
                        standing_dst = ref_dir / "standing.png"
                        standing_mode = "missing"
                        if standing_src.is_file():
                            shutil.copy2(standing_src, standing_dst)
                            standing_mode = "existing_nades_ai"
                        else:
                            if crouched:
                                bridge.exec_cmds(["-duck"])
                                crouched = False
                                time.sleep(0.12)
                            if capture_standing_noclip(item, standing_dst):
                                standing_mode = "noclip_captured"

                        cap_dir = stage_caps / stem
                        cap_dir.mkdir(parents=True, exist_ok=True)
                        cap_doc = {
                            "plan_id": pid,
                            "map": map_name,
                            "team": team,
                            "candidate": {
                                "name": item["name"],
                                "notes": f"类型：{item['team']}/{item['utility']}\n{item['command']}",
                            },
                            "capture": {
                                "captured_at": utc_now_iso(),
                                "radar_position": radar_pos,
                            },
                        }
                        save_json(cap_dir / "capture.json", cap_doc)
                        # 保存暂存元信息（待阶段 B 通过后由 publish 写入最终 reference.json）
                        save_json(ref_dir / "stage_meta.json", {
                            "plan_id": pid,
                            "plan_stem": stem,
                            "map": map_name,
                            "team": team,
                            "utility": item["utility"],
                            "aim_width": w,
                            "aim_height": h,
                            "geometry": geom,
                            "aim_sha256": sha256_file(aim_png),
                            "has_standing": standing_dst.is_file(),
                            "standing_sha256": sha256_file(standing_dst) if standing_dst.is_file() else "",
                            "standing_mode": standing_mode,
                            "radar_valid": bool(radar_pos.get("valid")),
                            "pose": pose_res,
                            "captured_at": utc_now_iso(),
                        })
                        existing_results[pid] = {
                            "plan_id": pid,
                            "plan_stem": stem,
                            "map": map_name,
                            "team": team,
                            "utility": item["utility"],
                            "capture_ok": True,
                            "aim_size": [w, h],
                            "standing_mode": standing_mode,
                            "radar_valid": bool(radar_pos.get("valid")),
                            "radar_reason": radar_pos.get("reason", ""),
                            "pose_err": pose_res["pos_err"],
                        }
                        print(f"  [{idx}/{len(t_items)}] OK {map_name} {team} {item['utility']:7s} radar={bool(radar_pos.get('valid'))}({radar_pos.get('source','live')}) stand={standing_mode} xy={pose_res['pos_err']}u {item['name_zh']}")
                    finally:
                        if crouched:
                            bridge.exec_cmds(["-duck"])
                            time.sleep(0.12)
                    save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
    finally:
        restored = set_radar_self_color(args.aux_url, orig_color)
        after_color, _ = get_radar_self_color(args.aux_url)
        print(f"[capture] 恢复辅机雷达锁色 -> 目标={orig_color}, 实际={after_color}, ok={restored}")

    ok_cnt = sum(1 for v in existing_results.values() if v.get("capture_ok"))
    radar_cnt = sum(1 for v in existing_results.values() if v.get("radar_valid"))
    print(f"[capture] 完成: 采图成功={ok_cnt}/{len(existing_results)}, 雷达有效={radar_cnt}/{len(existing_results)}")
    return 0


def run_kmbox_throw(item: dict, *, aux_host: str, smb_temp: Path, local_temp: str, aux_cfg: str) -> dict:
    events, duration_ms = actions_to_kmbox_events(item["actions"], tail_ms=120)
    run_id = "gth_" + uuid.uuid4().hex[:12]
    smb_temp.mkdir(parents=True, exist_ok=True)
    events_name = f"events_{run_id}.json"
    events_smb = smb_temp / events_name
    events_smb.write_text(json.dumps({"events": events}, ensure_ascii=False), encoding="utf-8")

    guard = smb_temp / f"{run_id}.live"
    output = smb_temp / f"run_{run_id}.json"
    hwnd = bridge.find_cs2_hwnd()
    if not hwnd:
        raise RuntimeError("CS2 窗口不存在")
    practice.force_focus_cs2()
    if bridge.user32.GetForegroundWindow() != hwnd:
        return {"ok": False, "cleanup_unknown": False, "error": "CS2_NOT_FOCUSED"}
    if bridge.user32.GetAsyncKeyState(0x23) & 0x8000:
        return {"ok": False, "cleanup_unknown": False, "error": "HOST_END_PRESSED"}

    offset = bridge.LOG_PATH.stat().st_size if bridge.LOG_PATH.exists() else 0
    cmd = [
        "ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", "ConnectTimeout=5",
        "-o", "ServerAliveInterval=2", "-o", "ServerAliveCountMax=2", aux_host, "powershell.exe",
        "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
        local_temp + r"\kmbox_net_client.ps1",
        "-ConfigPath", aux_cfg,
        "-OutputPath", local_temp + "\\" + output.name,
        "-GuardFile", local_temp + "\\" + guard.name,
        "-Mode", "grenade_throw",
        "-EventsJson", local_temp + "\\" + events_name,
        "-DurationMs", str(duration_ms),
        "-AllowPhysicalOutput",
    ]
    start_t = time.monotonic()
    deadline_s = 12.0
    stopped_reason = ""
    guard.touch(exist_ok=False)
    try:
        with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            while proc.poll() is None:
                tail = b""
                if bridge.LOG_PATH.exists() and bridge.LOG_PATH.stat().st_size >= offset:
                    with bridge.LOG_PATH.open("rb") as lf:
                        lf.seek(offset)
                        tail = lf.read()
                        offset = lf.tell()
                snap = host_guard.evaluate_host_guard(
                    elapsed_s=time.monotonic() - start_t,
                    deadline_s=deadline_s,
                    foreground_hwnd=int(bridge.user32.GetForegroundWindow() or 0),
                    cs2_hwnd=hwnd,
                    end_down=bool(bridge.user32.GetAsyncKeyState(0x23) & 0x8000),
                    log_tail=tail,
                )
                if snap.should_stop:
                    stopped_reason = snap.primary_reason
                    break
                guard.touch()
                time.sleep(0.012)
            guard.unlink(missing_ok=True)
            out_b, err_b = proc.communicate(timeout=12)
            rc = proc.returncode
    finally:
        guard.unlink(missing_ok=True)

    raw_report = None
    wait_until = time.monotonic() + 6.0
    while True:
        if output.is_file():
            raw_report = output.read_text(encoding="utf-8-sig")
            break
        if time.monotonic() >= wait_until:
            break
        time.sleep(0.1)

    events_smb.unlink(missing_ok=True)
    if not raw_report:
        return {
            "ok": False,
            "cleanup_unknown": True,
            "error": stopped_reason or f"NO_REPORT rc={rc}",
            "stderr": err_b.decode("gbk", errors="replace").strip()[:200] if err_b else "",
        }
    rep = json.loads(raw_report)
    output.unlink(missing_ok=True)
    return {
        "ok": bool(rep.get("success")) and not bool(rep.get("cleanup_unknown")) and rc == 0 and not stopped_reason,
        "cleanup_unknown": bool(rep.get("cleanup_unknown")),
        "rc": rc,
        "stopped_reason": stopped_reason,
        "commands_count": len(rep.get("commands") or []),
        "error": rep.get("error") or "",
        "duration_ms": duration_ms,
        "events_count": len(events),
    }


def run_throw_verify_phase(args) -> int:
    workdir: Path = args.workdir
    candidates_doc = json.loads((workdir / "candidates.json").read_text(encoding="utf-8-sig"))
    items = filter_candidates(candidates_doc, args.maps, args.limit)
    if not items:
        print("没有匹配的候选点位")
        return 1

    results_path = workdir / "throw_results.json"
    existing_results: dict[str, dict] = {}
    if args.resume:
        prev = load_json_safe(results_path, {})
        existing_results = dict(prev.get("items") or {})

    grouped: dict[str, dict[str, list[dict]]] = defaultdict(lambda: defaultdict(list))
    for item in items:
        if args.resume and existing_results.get(item["plan_id"], {}).get("throw_ok"):
            continue
        grouped[item["map"]][item["team"]].append(item)

    if not grouped:
        print("[throw-verify] 全部目标已完成，无需重试")
        return 0

    print("[throw-verify] 优雅停止辅机 Xen.exe ...")
    aux_ctl.graceful_stop_worker(ssh_host=args.aux_host)
    args.aux_smb_temp.mkdir(parents=True, exist_ok=True)
    ps1_text = KMBOX_CLIENT_PS1.read_text(encoding="utf-8-sig")
    (args.aux_smb_temp / "kmbox_net_client.ps1").write_text(ps1_text, encoding="utf-8-sig", newline="\r\n")

    verify_root = workdir / "verify"
    hard_abort = False
    try:
        for map_name, teams in grouped.items():
            print(f"[throw-verify] 切换并初始化地图: {map_name}")
            ensure_map_simple(map_name)
            for team, t_items in teams.items():
                switch_team(team)
                for idx, item in enumerate(t_items, 1):
                    pid = item["plan_id"]
                    stem = item["plan_stem"]
                    practice.force_focus_cs2()
                    pose_res = teleport_and_verify(item, retries=1)
                    if not pose_res["ok"]:
                        print(f"  [{idx}/{len(t_items)}] FAIL pose {pid}: {pose_res['error']}")
                        existing_results[pid] = {"plan_id": pid, "map": map_name, "team": team, "utility": item["utility"], "throw_ok": False, "cleanup_unknown": False, "error": pose_res["error"]}
                        save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
                        continue
                    time.sleep(0.25)
                    res = run_kmbox_throw(
                        item,
                        aux_host=args.aux_host,
                        smb_temp=args.aux_smb_temp,
                        local_temp=args.aux_local_temp,
                        aux_cfg=args.aux_local_cfg,
                    )
                    if res.get("cleanup_unknown"):
                        hard_abort = True
                        existing_results[pid] = {"plan_id": pid, "map": map_name, "team": team, "utility": item["utility"], "throw_ok": False, **res}
                        save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
                        raise RuntimeError(f"KMBOX cleanup_unknown 硬阻断 ({pid}): {res}")
                    if not res["ok"]:
                        print(f"  [{idx}/{len(t_items)}] FAIL throw {pid}: {res}")
                        existing_results[pid] = {"plan_id": pid, "map": map_name, "team": team, "utility": item["utility"], "throw_ok": False, **res}
                        save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
                        if res.get("stopped_reason") == "HOST_END":
                            raise RuntimeError("收到 HOST_END 急停，中止整批试投")
                        continue
                    wait_s = SETTLE_SECONDS.get(item["utility"], 3.0)
                    time.sleep(wait_s)
                    land_dir = verify_root / map_name
                    land_dir.mkdir(parents=True, exist_ok=True)
                    land_png = land_dir / f"{stem}_landing.png"
                    screen_capture.capture_primary(land_png)
                    existing_results[pid] = {
                        "plan_id": pid,
                        "plan_stem": stem,
                        "map": map_name,
                        "team": team,
                        "utility": item["utility"],
                        "throw_ok": True,
                        "cleanup_unknown": False,
                        "landing_image": str(land_png.relative_to(workdir).as_posix()),
                        "commands_count": res["commands_count"],
                        "duration_ms": res["duration_ms"],
                        "events_count": res["events_count"],
                        "verified_at": utc_now_iso(),
                    }
                    save_json(results_path, {"updated_at": utc_now_iso(), "items": existing_results})
                    print(f"  [{idx}/{len(t_items)}] OK {map_name} {team} {item['utility']:7s} cmds={res['commands_count']} {item['name_zh']}")
                    time.sleep(0.30)
    finally:
        print("[throw-verify] 优雅重启辅机 Xen.exe ...")
        aux_ctl.start_worker(ssh_host=args.aux_host)
        if hard_abort:
            print("[throw-verify] 警告：因 cleanup_unknown 已硬阻断，请人工核实硬件输入归零！")

    ok_cnt = sum(1 for v in existing_results.values() if v.get("throw_ok"))
    print(f"[throw-verify] 完成: 试投成功={ok_cnt}/{len(existing_results)}")
    return 0


def build_station_radar_from_dir(captures_root: Path, out_path: Path) -> dict:
    def parse_utility(notes: str, name: str) -> str:
        m = re.search(r"类型：([^/；\n]+)/([a-zA-Z]+)", notes or "")
        if m:
            return m.group(2).lower()
        text = (name or "").lower()
        if "smoke" in text:
            return "smoke"
        if "flash" in text:
            return "flash"
        if "molotov" in text or "incendiary" in text:
            return "molotov"
        if "he grenade" in text:
            return "he"
        if "decoy" in text:
            return "decoy"
        return ""

    def vec(notes: str, key: str):
        m = re.search(key + r"\s+([-0-9.]+)\s+([-0-9.]+)\s+([-0-9.]+)", notes or "")
        return [float(x) for x in m.groups()] if m else None

    plans: dict[str, dict] = {}
    latest: dict[str, str] = {}
    # 保留现有 station-radar.json 中全部历史条目（含早期无 capture.json 的 5 图/de_anubis 记录）
    if out_path.is_file():
        try:
            existing_doc = json.loads(out_path.read_text(encoding="utf-8-sig"))
            for _m, _teams in (existing_doc.get("maps") or {}).items():
                if not isinstance(_teams, dict):
                    continue
                for _t, _body in _teams.items():
                    if not isinstance(_body, dict):
                        continue
                    for _pid, _entry in (_body.get("plans") or {}).items():
                        if isinstance(_entry, dict):
                            plans[_pid] = dict(_entry)
                            latest[_pid] = str(_entry.get("captured_at") or "")
        except Exception:
            pass
    for f in captures_root.rglob("capture.json"):
        try:
            d = json.loads(f.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        cap = d.get("capture") or {}
        rp = cap.get("radar_position") or {}
        if not rp.get("valid") or rp.get("radar_x") is None or rp.get("radar_y") is None:
            continue
        plan_id = d.get("plan_id") or f.parent.name + ".json"
        cand = d.get("candidate") or {}
        notes = cand.get("notes") or ""
        utility = parse_utility(notes, cand.get("name") or "")
        if not utility:
            continue
        captured = cap.get("captured_at") or ""
        if plan_id in latest and latest[plan_id] >= captured:
            continue
        latest[plan_id] = captured
        plans[plan_id] = {
            "plan_id": plan_id,
            "map": d.get("map", ""),
            "team": d.get("team", ""),
            "utility": utility,
            "radar_x": float(rp["radar_x"]),
            "radar_y": float(rp["radar_y"]),
            "world_x": float(rp.get("x", 0)),
            "world_y": float(rp.get("y", 0)),
            "yaw": float(rp.get("yaw_game", 0)),
            "spawn_slot": int(rp.get("spawn_slot", 0) or 0),
            "setpos": vec(notes, "setpos"),
            "setang": vec(notes, "setang"),
            "captured_at": captured,
            "source": "capture",
        }
    maps: dict[str, dict[str, dict]] = defaultdict(lambda: defaultdict(lambda: {"plans": {}}))
    for pid, entry in plans.items():
        maps[entry["map"]][entry["team"]]["plans"][pid] = entry
    doc = {"schema": 1, "source": "by-map-captures/capture.json radar_position", "maps": {}}
    for m, teams in sorted(maps.items()):
        doc["maps"][m] = {t: {"plans": dict(sorted(v["plans"].items()))} for t, v in sorted(teams.items())}
    if out_path.is_file():
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        shutil.copy2(out_path, out_path.with_name(f"station-radar.before-{stamp}.json"))
    tmp = out_path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, out_path)
    return {"total_plans": len(plans), "maps": {m: {t: len(v["plans"]) for t, v in teams.items()} for m, teams in doc["maps"].items()}}


def generate_review_html(workdir: Path, rows: list[dict]) -> Path:
    by_map: dict[str, list[dict]] = defaultdict(list)
    for r in rows:
        by_map[r["map"]].append(r)

    map_buttons = "\n".join(
        f'<button class="tab" data-map="{html.escape(m)}">{html.escape(m)} ({len(items)})</button>'
        for m, items in sorted(by_map.items())
    )
    cards = []
    for r in rows:
        pid = html.escape(r["plan_id"])
        stem = r["plan_stem"]
        stand_rel = f"stage/references/{stem}/standing.png"
        aim_rel = f"stage/references/{stem}/aim.png"
        land_rel = r.get("landing_image", "")
        radar_badge = '<span class="ok">雷达OK</span>' if r.get("radar_valid") else '<span class="warn">雷达待补</span>'
        pub_badge = '<span class="ok">已同步辅机</span>' if r.get("published") else '<span class="warn">未发布</span>'
        cards.append(f"""
        <div class="card" data-map="{html.escape(r['map'])}">
          <div class="head">
            <label><input type="checkbox" class="approve" value="{pid}" checked> <strong>{html.escape(r['name_zh'])}</strong></label>
            <div class="meta">{html.escape(r['map'])} · {html.escape(r['team'])} · {html.escape(r['utility'])} · {html.escape(r['movement'])} · 热度 {r['usage_count_3m']} · {radar_badge} · {pub_badge}</div>
          </div>
          <div class="imgs">
            <figure><figcaption>站位图</figcaption><img loading="lazy" src="{html.escape(stand_rel)}" alt="standing"></figure>
            <figure><figcaption>瞄点图</figcaption><img loading="lazy" src="{html.escape(aim_rel)}" alt="aim"></figure>
            <figure><figcaption>画中画落点图</figcaption><img loading="lazy" src="{html.escape(land_rel)}" alt="landing"></figure>
          </div>
        </div>""")

    html_doc = f"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>五图高频道具增量复核页 (XEN-GRENADE-5MAP-EXPAND-20270102)</title>
<style>
body{{font-family:system-ui,sans-serif;background:#11161d;color:#e6edf3;margin:0;padding:16px}}
.bar{{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-bottom:16px;position:sticky;top:0;background:#11161d;padding:10px 0;border-bottom:1px solid #2b3544}}
button{{background:#1f6feb;color:#fff;border:0;border-radius:6px;padding:7px 12px;cursor:pointer}}
button.tab{{background:#212936}}button.tab.active{{background:#1f6feb}}
.card{{background:#18202c;border:1px solid #2b3544;border-radius:8px;padding:12px;margin-bottom:12px}}
.meta{{font-size:12px;color:#9fb0c4;margin-top:4px}}
.imgs{{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:8px}}
figure{{margin:0}}figcaption{{font-size:12px;color:#9fb0c4;margin-bottom:4px}}
img{{width:100%;border-radius:4px;border:1px solid #303a4b;background:#0c1015}}
.ok{{color:#3fb950}}.warn{{color:#d29922}}
</style>
</head>
<body>
<div class="bar">
  <button class="tab active" data-map="ALL">全部 ({len(rows)})</button>
  {map_buttons}
  <button id="export-btn">导出已勾选 approved_ids.json</button>
  <span id="count"></span>
</div>
{''.join(cards)}
<script>
const cards=[...document.querySelectorAll('.card')];
const tabs=[...document.querySelectorAll('.tab')];
function updateCount(){{
  const checked=document.querySelectorAll('.approve:checked').length;
  document.getElementById('count').textContent=`已勾选 ${{checked}} / {len(rows)}`;
}}
tabs.forEach(t=>t.onclick=()=>{{
  tabs.forEach(x=>x.classList.remove('active'));t.classList.add('active');
  const m=t.dataset.map;
  cards.forEach(c=>c.style.display=(m==='ALL'||c.dataset.map===m)?'':'none');
}});
document.querySelectorAll('.approve').forEach(cb=>cb.onchange=updateCount);
document.getElementById('export-btn').onclick=()=>{{
  const ids=[...document.querySelectorAll('.approve:checked')].map(x=>x.value);
  const blob=new Blob([JSON.stringify({{approved_plan_ids:ids}},null,2)+'\\n'],{{type:'application/json'}});
  const a=document.createElement('a');a.href=URL.createObjectURL(blob);a.download='approved_ids.json';a.click();
}};
updateCount();
</script>
</body>
</html>
"""
    out = workdir / "review.html"
    out.write_text(html_doc, encoding="utf-8")
    return out


def run_publish_phase(args) -> int:
    workdir: Path = args.workdir
    candidates_doc = json.loads((workdir / "candidates.json").read_text(encoding="utf-8-sig"))
    cap_res = load_json_safe(workdir / "capture_results.json", {}).get("items") or {}
    thr_res = load_json_safe(workdir / "throw_results.json", {}).get("items") or {}
    items = filter_candidates(candidates_doc, args.maps, args.limit)

    aux_grenade = args.aux_smb_pkg / "cache" / "grenade"
    aux_plans = aux_grenade / "plans"
    aux_refs = aux_grenade / "references"
    aux_pkgs = aux_grenade / "packages"
    aux_ref_backups = aux_grenade / "reference-backups"
    aux_radar_caps = args.aux_smb_pkg / "cache" / "radar" / "by-map-captures"

    stage_refs = workdir / "stage" / "references"
    stage_caps = workdir / "stage" / "by-map-captures"

    published = 0
    radar_synced = 0
    review_rows: list[dict] = []
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")

    for item in items:
        pid = item["plan_id"]
        stem = item["plan_stem"]
        c = cap_res.get(pid) or {}
        t = thr_res.get(pid) or {}
        ok = bool(c.get("capture_ok")) and bool(t.get("throw_ok")) and not bool(t.get("cleanup_unknown"))
        if not ok:
            continue

        plan_file = aux_plans / pid
        plan = json.loads(plan_file.read_text(encoding="utf-8-sig"))
        local_ref = stage_refs / stem
        meta = json.loads((local_ref / "stage_meta.json").read_text(encoding="utf-8-sig"))
        manifest = {
            "schema_version": 1,
            "plan_id": pid,
            "reference_id": stem,
            "manual_throw_verified": True,
            "standing_note": "",
            "target_x": 160,
            "target_y": 160,
            "image_sha256": {
                "aim_image": meta["aim_sha256"],
            },
            "geometry": meta["geometry"],
            "plan": plan,
            "aim_plan": plan,
            "aim_image": "aim.png",
            "display_name": item["name_zh"],
            "capture_complete": bool(meta.get("has_standing")),
            "verified_at_utc": t.get("verified_at") or utc_now_iso(),
            "verification_source": "kmbox_grenade_throw_pipreview",
        }
        if meta.get("has_standing"):
            manifest["standing_image"] = "standing.png"
            manifest["standing_source"] = meta.get("standing_mode") or "existing_nades_ai"
            manifest["image_sha256"]["standing_image"] = meta["standing_sha256"]
        manifest["reference_revision"] = ref_assets.manifest_revision(manifest)
        (local_ref / "reference.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

        # 严格校验契约
        ref_assets.load_reference(stage_refs, stem, pid, allow_partial=True)

        # 生成短名 ZIP 包
        zip_dir = workdir / "stage" / "packages" / item["map"]
        zip_dir.mkdir(parents=True, exist_ok=True)
        zip_path = zip_dir / f"{stem}.zip"
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for fname in ref_assets.resource_files(manifest):
                zf.write(local_ref / fname, arcname=f"{stem}/{fname}")

        # 同步至辅机（先备份已有 ref 目录）
        dst_ref = aux_refs / stem
        if dst_ref.exists():
            bkp = aux_ref_backups / stem / f"expand-{stamp}"
            bkp.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(dst_ref, bkp, dirs_exist_ok=True)
        dst_ref.mkdir(parents=True, exist_ok=True)
        for fname in ref_assets.resource_files(manifest):
            shutil.copy2(local_ref / fname, dst_ref / fname)
        dst_pkg_dir = aux_pkgs / item["map"]
        dst_pkg_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(zip_path, dst_pkg_dir / zip_path.name)
        published += 1

        # 同步雷达采样
        cap_json = stage_caps / stem / "capture.json"
        if cap_json.is_file() and c.get("radar_valid"):
            dst_cap = aux_radar_caps / stem
            dst_cap.mkdir(parents=True, exist_ok=True)
            shutil.copy2(cap_json, dst_cap / "capture.json")
            radar_synced += 1

        review_rows.append({
            **item,
            "radar_valid": bool(c.get("radar_valid")),
            "landing_image": t.get("landing_image", ""),
            "published": True,
        })

    sr_summary = None
    if radar_synced > 0:
        sr_out = args.aux_smb_pkg / "cache" / "radar" / "station-radar.json"
        sr_summary = build_station_radar_from_dir(aux_radar_caps, sr_out)

    html_path = generate_review_html(workdir, review_rows)
    summary = {
        "published": published,
        "radar_synced": radar_synced,
        "station_radar": sr_summary,
        "review_html": str(html_path),
    }
    save_json(workdir / "publish_summary.json", summary)
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", required=True, choices=("capture", "throw-verify", "publish"))
    parser.add_argument("--workdir", type=Path, default=DEFAULT_WORKDIR)
    parser.add_argument("--maps", nargs="+", default=None)
    parser.add_argument("--limit", type=int, default=None)
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--aux-host", default=DEFAULT_AUX_HOST)
    parser.add_argument("--aux-smb-pkg", type=Path, default=DEFAULT_AUX_SMB_PKG)
    parser.add_argument("--aux-local-cfg", default=DEFAULT_AUX_LOCAL_CFG)
    parser.add_argument("--aux-smb-temp", type=Path, default=DEFAULT_AUX_SMB_TEMP)
    parser.add_argument("--aux-local-temp", default=DEFAULT_AUX_LOCAL_TEMP)
    parser.add_argument("--aux-url", default=DEFAULT_AUX_URL)
    args = parser.parse_args(argv)

    if args.phase == "capture":
        return run_capture_phase(args)
    if args.phase == "throw-verify":
        return run_throw_verify_phase(args)
    return run_publish_phase(args)


if __name__ == "__main__":
    raise SystemExit(main())
