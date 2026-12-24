#!/usr/bin/env python3
"""主机 CS2 私人回环训练场正式可复用生命周期入口。

覆盖能力（供所有智能体直接复用，无需询问人工确认，不修改用户永久配置）：
1. status      : 检查 cs2.exe 进程/窗口/焦点、本地私人回环状态、玩家坐标及辅机 5015 GSI 状态。
2. ensure      : 幂等启动 CS2（若未运行）并进入目标官方地图或创意工坊地图，自动等待回环就绪。
3. switch-map  : 通过 F8 + exec xen_cmd 无损切换官方地图或创意工坊地图并等待进图完成。
4. setup-range : 一键初始化训练场（作弊开关、无限弹药 1/2、0 或 1 个冻结侧置训练 BOT、站位、配枪、HUD）。
5. exec        : 执行一条或多条 F8 控制台指令并校验 console.log 回执。
6. stop        : 优雅关闭主机 CS2 窗口（WM_CLOSE），不强杀、不调用 host_writeconfig。
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import json
import os
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import cs2_f8_bridge as bridge  # noqa: E402

STEAM_EXE = Path(r"C:\Program Files (x86)\Steam\steam.exe")
CSGO_CFG_DIR = bridge.CFG_PATH.parent
PRACTICE_CFG_PATH = CSGO_CFG_DIR / "xen_practice.cfg"
DEFAULT_CONTEXT_URL = "http://192.168.3.20:5015/context.json"

PRESETS: dict[str, dict[str, object]] = {
    "dust2_af": {
        "map": "de_dust2",
        "workshop_id": "3806280725",
        "pose": (1181.0, 535.0, 71.648842, 0.689392, 178.953552, 0.0),
        "bot_pose": (1181.0, 360.0, 71.648842),
        "movement_hud": True,
    },
    "dust2_wall": {
        "map": "de_dust2",
        "workshop_id": "3806280725",
        "pose": (1148.721924, 374.961273, 71.154861, 0.689392, 178.953552, 0.0),
        "bot_pose": (1181.0, 260.0, 71.648842),
        "movement_hud": True,
    },
    "dust2_vanilla": {
        "map": "de_dust2",
        "workshop_id": "",
        "pose": None,
        "bot_pose": None,
        "movement_hud": False,
    },
    "mirage_practice": {
        "map": "de_mirage",
        "workshop_id": "",
        "pose": None,
        "bot_pose": None,
        "movement_hud": False,
    },
}

PRACTICE_CFG_CONTENT = """sv_cheats 1
bot_kick
mp_autoteambalance 0
mp_limitteams 0
mp_give_player_c4 0
mp_roundtime_defuse 60
mp_roundtime 60
mp_freezetime 0
mp_buy_anywhere 1
mp_buytime 99999
mp_startmoney 65535
sv_infinite_ammo 1
ammo_grenade_limit_total 5
sv_grenade_trajectory_prac_pipreview 1
sv_grenade_trajectory_prac_trailtime 8
bind "F8" "exec xen_cmd"
"""

WM_CLOSE = 0x0010

_FOCUS_READY = False


def force_focus_cs2() -> int:
    """在非物理输出准备阶段将 CS2 恢复到前台焦点。"""
    global _FOCUS_READY
    u = bridge.user32
    if not _FOCUS_READY:
        u.SetWindowPos.argtypes = [
            wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, wintypes.UINT,
        ]
        u.SetWindowPos.restype = wintypes.BOOL
        u.BringWindowToTop.argtypes = [wintypes.HWND]
        u.AttachThreadInput.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.BOOL]
        u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
        u.GetWindowThreadProcessId.restype = wintypes.DWORD
        u.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        u.PostMessageW.restype = wintypes.BOOL
        _FOCUS_READY = True
    hwnd = bridge.find_cs2_hwnd()
    if not hwnd:
        return 0
    if int(u.GetForegroundWindow() or 0) == hwnd:
        return hwnd
    k32 = ctypes.windll.kernel32
    k32.GetCurrentThreadId.restype = wintypes.DWORD
    fg = u.GetForegroundWindow()
    pid = wintypes.DWORD()
    fg_tid = u.GetWindowThreadProcessId(fg, ctypes.byref(pid)) if fg else 0
    cur_tid = k32.GetCurrentThreadId()
    attached = bool(fg_tid and fg_tid != cur_tid and u.AttachThreadInput(cur_tid, fg_tid, True))
    try:
        u.ShowWindow(hwnd, 9)
        u.SetWindowPos(hwnd, wintypes.HWND(-1), 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0040)
        u.SetWindowPos(hwnd, wintypes.HWND(-2), 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0040)
        u.SetForegroundWindow(hwnd)
        u.BringWindowToTop(hwnd)
    finally:
        if attached:
            u.AttachThreadInput(cur_tid, fg_tid, False)
    time.sleep(0.06)
    return hwnd if int(u.GetForegroundWindow() or 0) == hwnd else 0


def ensure_practice_cfg() -> Path:
    CSGO_CFG_DIR.mkdir(parents=True, exist_ok=True)
    if not PRACTICE_CFG_PATH.exists() or "bind \"F8\" \"exec xen_cmd\"" not in PRACTICE_CFG_PATH.read_text("utf-8", errors="ignore"):
        PRACTICE_CFG_PATH.write_text(PRACTICE_CFG_CONTENT, encoding="utf-8", newline="\n")
    return PRACTICE_CFG_PATH


def get_cs2_pids() -> list[int]:
    proc = subprocess.run(
        ["tasklist", "/FI", "IMAGENAME eq cs2.exe", "/FO", "CSV", "/NH"],
        capture_output=True, text=True, errors="replace", check=False,
    )
    pids: list[int] = []
    for line in proc.stdout.splitlines():
        parts = [x.strip('"') for x in line.split('","')]
        if len(parts) >= 2 and parts[0].lower() == "cs2.exe" and parts[1].isdigit():
            pids.append(int(parts[1]))
    return pids


def fetch_aux_context(url: str = DEFAULT_CONTEXT_URL, timeout_s: float = 2.5) -> dict:
    try:
        raw = urllib.request.urlopen(url, timeout=timeout_s).read().decode("utf-8", errors="replace")
        return json.loads(raw)
    except Exception as exc:
        return {"reachable": False, "error": type(exc).__name__}


def parse_console_tail(max_bytes: int = 2_000_000) -> dict:
    if not bridge.LOG_PATH.exists():
        return {"exists": False}
    size = bridge.LOG_PATH.stat().st_size
    with bridge.LOG_PATH.open("rb") as f:
        f.seek(max(0, size - max_bytes))
        lines = f.read().decode("utf-8", errors="replace").splitlines()
    maps = [ln for ln in lines if "[Client] Map:" in ln]
    addons = [ln for ln in lines if re.search(r"Loading custom game|Unmounting addon|Mounting addon", ln)]
    conns = [ln for ln in lines if re.search(r"CL:\s+Connected to|Disconnecting from|CL:\s+Disconnected|Loading map \"", ln)]
    last_map = ""
    if maps:
        m = re.search(r'\[Client\] Map:\s+"([^"]+)"', maps[-1])
        if m:
            last_map = m.group(1)
    return {
        "exists": True,
        "last_map": last_map,
        "last_addon_line": addons[-1] if addons else "",
        "last_conn_line": conns[-1] if conns else "",
        "loopback": bool(conns and "loopback" in conns[-1].lower()),
    }


def exec_robust(commands: list[str], retries: int = 6, timeout_s: float = 4.0) -> tuple[bool, str]:
    last_text = ""
    for _ in range(retries):
        if bridge.user32.GetAsyncKeyState(0x23) & 0x8000:
            raise RuntimeError("检测到主机 End 急停键，立即中止操作")
        force_focus_cs2()
        ok, text = bridge.exec_cmds(commands, timeout_s=timeout_s)
        if ok:
            return True, text
        last_text = text
        time.sleep(0.25)
    return False, last_text


def query_status_text() -> dict:
    ok, reply = exec_robust(["status"], retries=4, timeout_s=3.5)
    if not ok:
        return {"ok": False, "reason": reply}
    map_match = re.search(r'\[Client\] Map:\s+"([^"]+)"', reply)
    sg1_match = re.search(r"loaded spawngroup\(\s*1\)\s*:\s*SV:\s*\[\d+:\s*([^\s|\]]+)", reply)
    spawngroups = re.findall(r"loaded spawngroup\(\s*\d+\)\s*:\s*SV:\s*\[\d+:\s*([^\s|\]]+)", reply)
    players_match = re.search(r"\[Client\] players\s*:\s*(\d+)\s+humans?,\s*(\d+)\s+bots?", reply)
    loopback = bool(re.search(r"Client:\s+Connected \[loopback:\d+\]", reply))
    resolved_map = map_match.group(1) if map_match else (sg1_match.group(1) if sg1_match else "")
    return {
        "ok": True,
        "loopback": loopback,
        "map": resolved_map,
        "spawngroups": spawngroups,
        "humans": int(players_match.group(1)) if players_match else -1,
        "bots": int(players_match.group(2)) if players_match else -1,
    }


def collect_status(context_url: str = DEFAULT_CONTEXT_URL, allow_training_bot: bool = True, query_f8: bool = True) -> dict:
    pids = get_cs2_pids()
    hwnd = bridge.find_cs2_hwnd()
    fg = int(bridge.user32.GetForegroundWindow() or 0)
    info: dict[str, object] = {
        "cs2_running": bool(pids),
        "cs2_pids": pids,
        "hwnd": hwnd,
        "foreground": bool(hwnd and fg == hwnd),
        "console_tail": parse_console_tail(),
        "aux_context": fetch_aux_context(context_url),
    }
    if hwnd and query_f8:
        force_focus_cs2()
        info["private_loopback_ok"] = bridge.private_status(allow_training_bot=allow_training_bot)
        info["status_detail"] = query_status_text()
        info["pos"] = bridge.get_pos()
    else:
        info["private_loopback_ok"] = False
        info["status_detail"] = None
        info["pos"] = None
    return info


def _workshop_addon_loaded(st: dict, tail: dict, workshop_id: str) -> bool:
    if not workshop_id:
        return True
    last_addon = str(tail.get("last_addon_line", ""))
    if workshop_id in last_addon and "Unmounting" not in last_addon:
        return True
    for sg in st.get("spawngroups") or []:
        if sg not in ("<none>", str(st.get("map") or "")) and not str(sg).startswith(("maps/", "prefabs/")):
            return True
    return False


def wait_for_map_ready(target_map: str, workshop_id: str = "", timeout_s: float = 110.0) -> dict:
    deadline = time.monotonic() + timeout_s
    joined_team = False
    last_detail: dict = {}
    while time.monotonic() < deadline:
        if bridge.user32.GetAsyncKeyState(0x23) & 0x8000:
            raise RuntimeError("检测到主机 End 急停键，中止等待进图")
        hwnd = bridge.find_cs2_hwnd()
        if not hwnd:
            time.sleep(1.0)
            continue
        force_focus_cs2()
        st = query_status_text()
        last_detail = st
        if st.get("ok") and st.get("loopback"):
            cur_map = str(st.get("map") or "")
            tail = parse_console_tail()
            addon_ok = _workshop_addon_loaded(st, tail, workshop_id)
            if cur_map == target_map and addon_ok:
                pos = bridge.get_pos()
                ctx = fetch_aux_context()
                team = str(ctx.get("team") or "") if isinstance(ctx, dict) else ""
                if not joined_team and (not team or pos is None):
                    exec_robust(["jointeam 3 1", "spec_mode 0"], retries=2)
                    joined_team = True
                    time.sleep(1.2)
                    pos = bridge.get_pos()
                if pos is not None:
                    return collect_status(allow_training_bot=True, query_f8=True)
        time.sleep(1.5)
    raise RuntimeError(f"等待 CS2 进入地图 {target_map} (workshop={workshop_id or 'none'}) 超时: {last_detail}")


def ensure_session(target_map: str, workshop_id: str = "", timeout_s: float = 120.0) -> dict:
    ensure_practice_cfg()
    pids = get_cs2_pids()
    map_cmd = f"map_workshop {workshop_id} {target_map}" if workshop_id else f"map {target_map}"
    if not pids:
        if not STEAM_EXE.exists():
            raise FileNotFoundError(f"未找到 Steam 客户端: {STEAM_EXE}")
        map_args = ["+map_workshop", workshop_id, target_map] if workshop_id else ["+map", target_map]
        launch_args = [
            str(STEAM_EXE),
            "-applaunch", "730",
            "-novid",
            "-condebug",
            "+exec", "xen_practice",
            *map_args,
        ]
        subprocess.Popen(launch_args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return wait_for_map_ready(target_map, workshop_id=workshop_id, timeout_s=timeout_s)

    # CS2 已在运行：检查当前地图与 addon 是否已匹配，不匹配则通过 F8 切图
    st = query_status_text()
    tail = parse_console_tail()
    addon_ok = _workshop_addon_loaded(st, tail, workshop_id)
    if not (st.get("ok") and st.get("loopback") and st.get("map") == target_map and addon_ok):
        ok, text = exec_robust(["exec xen_practice", map_cmd], retries=6, timeout_s=5.0)
        if not ok:
            raise RuntimeError(f"发送切图指令 {map_cmd} 失败: {text}")
        time.sleep(3.0)
    return wait_for_map_ready(target_map, workshop_id=workshop_id, timeout_s=timeout_s)


def weapon_slot(weapon_raw: str) -> str:
    pistols = {
        "weapon_deagle", "weapon_usp_silencer", "weapon_glock", "weapon_p250",
        "weapon_fiveseven", "weapon_tec9", "weapon_cz75a", "weapon_elite", "weapon_hkp2000", "weapon_revolver",
    }
    return "slot2" if weapon_raw in pistols else "slot1"


def setup_range(
    *,
    bot_count: int = 1,
    infinite_ammo: int = 1,
    show_impacts: int = 1,
    weapon: str = "weapon_ak47",
    pose: tuple[float, float, float, float, float, float] | None = None,
    bot_pose: tuple[float, float, float] | None = None,
    movement_hud: bool = False,
) -> dict:
    if bot_count not in (0, 1):
        raise ValueError("私人回环训练场仅支持 0 或 1 个训练 BOT")
    if infinite_ammo not in (0, 1, 2):
        raise ValueError("sv_infinite_ammo 仅支持 0 / 1 / 2")

    base_cmds = [
        "sv_cheats 1",
        "mp_autoteambalance 0",
        "mp_limitteams 0",
        "mp_freezetime 0",
        "mp_roundtime_defuse 60",
        "mp_roundtime 60",
        "mp_buy_anywhere 1",
        "mp_buytime 99999",
        "mp_startmoney 65535",
        "mp_respawn_on_death_ct 1",
        "mp_respawn_on_death_t 1",
        f"sv_infinite_ammo {infinite_ammo}",
        "cl_showpos 1",
        f"sv_showimpacts {show_impacts}",
        "sv_showimpacts_time 1.5",
        "weapon_accuracy_nospread 0",
        "bot_stop 1",
        "bot_dont_shoot 1",
        "bot_freeze 1",
    ]
    ok, txt = exec_robust(base_cmds)
    if not ok:
        raise RuntimeError(f"训练场基础 CVar 设置失败: {txt}")

    # 确保玩家已在 CT 存活
    ctx = fetch_aux_context()
    if isinstance(ctx, dict) and ctx.get("valid") and not ctx.get("team"):
        exec_robust(["jointeam 3 1"])
        time.sleep(1.0)

    if movement_hud:
        exec_robust(["say .movement on"])
        time.sleep(0.25)

    # 精确收敛 BOT 数量为 0 或 1（注意：bot_quota 1 会自动生成 1 名 BOT，叠用 bot_add_t 会变成 2 名）
    st = query_status_text()
    cur_bots = int(st.get("bots", -1))
    if bot_count == 0:
        if cur_bots != 0:
            exec_robust(["bot_quota 0", "bot_kick"])
            time.sleep(0.5)
    else:
        if cur_bots != 1:
            exec_robust(["bot_quota 0", "bot_kick"])
            time.sleep(0.5)
            exec_robust(["bot_stop 1", "bot_dont_shoot 1", "bot_quota_mode normal", "bot_quota 1"])
            time.sleep(0.8)
            st2 = query_status_text()
            if int(st2.get("bots", -1)) == 0:
                exec_robust(["bot_add_t"])
                time.sleep(0.6)
            elif int(st2.get("bots", -1)) > 1:
                exec_robust(["bot_quota 1"])
                time.sleep(0.6)
        if bot_pose is not None:
            bx, by, bz = bot_pose
            exec_robust([f"setpos {bx} {by} {bz}; setang 0 0 0"])
            time.sleep(0.18)
            exec_robust(["bot_place", "bot_stop 1", "bot_dont_shoot 1"])
            time.sleep(0.25)

    if weapon:
        # 在偏离瞄点处丢弃旧主副武器，避免地上枪械进入墙面视野
        if pose is not None:
            exec_robust(["setpos -880 -808 169.938", "setang 0 180 0", "slot1", "drop"])
            time.sleep(0.18)
            exec_robust(["slot2", "drop"])
            time.sleep(0.18)
        else:
            exec_robust(["slot1", "drop"])
            time.sleep(0.15)
            exec_robust(["slot2", "drop"])
            time.sleep(0.15)
        slot = weapon_slot(weapon)
        exec_robust([f"give {weapon}"])
        time.sleep(0.35)
        exec_robust([slot, "r_cleardecals"])
        time.sleep(0.35)

    if pose is not None:
        x, y, z, pitch, yaw, roll = pose
        exec_robust([f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}", "r_cleardecals"])
        time.sleep(0.45)

    force_focus_cs2()
    time.sleep(0.35)
    final_status = collect_status(allow_training_bot=(bot_count > 0), query_f8=True)
    if not final_status.get("private_loopback_ok"):
        raise RuntimeError(f"训练场回环人数/连接核验未通过: {final_status.get('status_detail')}")
    return final_status


def stop_cs2(timeout_s: float = 20.0) -> dict:
    hwnd = bridge.find_cs2_hwnd()
    pids_before = get_cs2_pids()
    if not pids_before:
        return {"stopped": True, "was_running": False}
    force_focus_cs2()
    if hwnd:
        bridge.user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if not get_cs2_pids():
            return {"stopped": True, "was_running": True, "closed_pids": pids_before}
        time.sleep(0.4)
    raise RuntimeError(f"CS2 收到 WM_CLOSE 后在 {timeout_s}s 内未退出，保留现场未强杀: {get_cs2_pids()}")


def parse_pose_arg(raw: str | None) -> tuple[float, float, float, float, float, float] | None:
    if not raw:
        return None
    nums = [float(x) for x in re.split(r"[\s,;]+", raw.strip()) if x]
    if len(nums) != 6:
        raise ValueError("--pose 需要 6 个浮点数: 'x y z pitch yaw roll'")
    return (nums[0], nums[1], nums[2], nums[3], nums[4], nums[5])


def main() -> int:
    ap = argparse.ArgumentParser(description="CS2 私人训练场启动、切图、靶场初始化与状态核验正式入口")
    sub = ap.add_subparsers(dest="subcmd", required=True)

    p_st = sub.add_parser("status", help="核对主机 CS2 与辅机 5015 context.json 实时状态")
    p_st.add_argument("--context-url", default=DEFAULT_CONTEXT_URL)
    p_st.add_argument("--no-f8", action="store_true", help="仅做进程/窗口与 HTTP 只读探测，不发送 F8")
    p_st.add_argument("--disallow-bot", action="store_true")

    p_en = sub.add_parser("ensure", help="幂等启动主机 CS2 并进入指定私人训练地图（可选一并初始化靶场）")
    p_en.add_argument("--preset", choices=sorted(PRESETS.keys()), default="dust2_af")
    p_en.add_argument("--map", dest="map_name", default="")
    p_en.add_argument("--workshop-id", default=None)
    p_en.add_argument("--timeout", type=float, default=120.0)
    p_en.add_argument("--setup", action="store_true", help="进图后一并按参数完成训练场初始化")
    p_en.add_argument("--bot", type=int, choices=[0, 1], default=1)
    p_en.add_argument("--infinite-ammo", type=int, choices=[0, 1, 2], default=1)
    p_en.add_argument("--show-impacts", type=int, choices=[0, 1, 2], default=1)
    p_en.add_argument("--weapon", default="weapon_ak47")
    p_en.add_argument("--pose", default="")

    p_sw = sub.add_parser("switch-map", help="通过 F8 无损切换 CS2 地图并等待回环就绪")
    p_sw.add_argument("--map", dest="map_name", required=True)
    p_sw.add_argument("--workshop-id", default="")
    p_sw.add_argument("--timeout", type=float, default=110.0)

    p_sr = sub.add_parser("setup-range", help="在已进图的私人训练场一键设置 BOT/弹药/武器/点位")
    p_sr.add_argument("--preset", choices=sorted(PRESETS.keys()), default="dust2_af")
    p_sr.add_argument("--bot", type=int, choices=[0, 1], default=1)
    p_sr.add_argument("--infinite-ammo", type=int, choices=[0, 1, 2], default=1)
    p_sr.add_argument("--show-impacts", type=int, choices=[0, 1, 2], default=1)
    p_sr.add_argument("--weapon", default="weapon_ak47")
    p_sr.add_argument("--pose", default="")
    p_sr.add_argument("--no-preset-pose", action="store_true")

    p_ex = sub.add_parser("exec", help="通过 F8 执行控制台命令")
    p_ex.add_argument("commands", nargs="+")

    p_sp = sub.add_parser("stop", help="优雅关闭主机 CS2（WM_CLOSE）")
    p_sp.add_argument("--timeout", type=float, default=20.0)

    args = ap.parse_args()

    if args.subcmd == "status":
        res = collect_status(
            context_url=args.context_url,
            allow_training_bot=not args.disallow_bot,
            query_f8=not args.no_f8,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    if args.subcmd == "ensure":
        preset = PRESETS[args.preset]
        target_map = args.map_name or str(preset["map"])
        workshop_id = str(preset["workshop_id"]) if args.workshop_id is None else args.workshop_id
        res = ensure_session(target_map=target_map, workshop_id=workshop_id, timeout_s=args.timeout)
        if args.setup:
            pose = parse_pose_arg(args.pose) or preset.get("pose")  # type: ignore[assignment]
            res = setup_range(
                bot_count=args.bot,
                infinite_ammo=args.infinite_ammo,
                show_impacts=args.show_impacts,
                weapon=args.weapon,
                pose=pose,  # type: ignore[arg-type]
                bot_pose=preset.get("bot_pose"),  # type: ignore[arg-type]
                movement_hud=bool(preset.get("movement_hud")),
            )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    if args.subcmd == "switch-map":
        res = ensure_session(target_map=args.map_name, workshop_id=args.workshop_id, timeout_s=args.timeout)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    if args.subcmd == "setup-range":
        preset = PRESETS[args.preset]
        pose = None if args.no_preset_pose else (parse_pose_arg(args.pose) or preset.get("pose"))
        res = setup_range(
            bot_count=args.bot,
            infinite_ammo=args.infinite_ammo,
            show_impacts=args.show_impacts,
            weapon=args.weapon,
            pose=pose,  # type: ignore[arg-type]
            bot_pose=None if args.no_preset_pose else preset.get("bot_pose"),  # type: ignore[arg-type]
            movement_hud=bool(preset.get("movement_hud")),
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    if args.subcmd == "exec":
        ok, text = exec_robust(args.commands)
        if not ok:
            print(json.dumps({"ok": False, "error": text}, ensure_ascii=False), file=sys.stderr)
            return 1
        print(json.dumps({"ok": True, "receipt_tail": text[-600:]}, ensure_ascii=False, indent=2))
        return 0

    if args.subcmd == "stop":
        res = stop_cs2(timeout_s=args.timeout)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
