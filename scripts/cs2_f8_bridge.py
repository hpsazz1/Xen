#!/usr/bin/env python3
"""CS2 私人训练场 F8 + exec xen_cmd + -condebug 无损调试桥。

复用 docs/agents/aim-physical-acceptance.md 已验证机制：
- 写 cfg/xen_cmd.cfg
- 前台聚焦 CS2 窗口
- 发送硬件扫描码 F8 (sc=0x42, KEYEVENTF_SCANCODE)
- 轮询 console.log 确认 [InputService] execing xen_cmd 回执
"""
from __future__ import annotations

import argparse
import ctypes
import json
import os
import re
import subprocess
import sys
import time
from ctypes import wintypes
from pathlib import Path

CFG_PATH = Path(r"D:\SteamLibrary\steamapps\common\Counter-Strike Global Offensive\game\csgo\cfg\xen_cmd.cfg")
LOG_PATH = Path(r"D:\SteamLibrary\steamapps\common\Counter-Strike Global Offensive\game\csgo\console.log")

user32 = ctypes.WinDLL("user32", use_last_error=True)

INPUT_KEYBOARD = 1
KEYEVENTF_SCANCODE = 0x0008
KEYEVENTF_KEYUP = 0x0002
SC_F8 = 0x42


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [
        ("wVk", wintypes.WORD),
        ("wScan", wintypes.WORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class INPUT_UNION(ctypes.Union):
    _fields_ = [("ki", KEYBDINPUT), ("pad", ctypes.c_byte * 32)]


class INPUT(ctypes.Structure):
    _fields_ = [("type", wintypes.DWORD), ("u", INPUT_UNION)]


user32.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
user32.FindWindowW.restype = wintypes.HWND
user32.SetForegroundWindow.argtypes = [wintypes.HWND]
user32.SetForegroundWindow.restype = wintypes.BOOL
user32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
user32.ShowWindow.restype = wintypes.BOOL
user32.GetForegroundWindow.restype = wintypes.HWND
user32.SendInput.argtypes = [wintypes.UINT, ctypes.POINTER(INPUT), ctypes.c_int]
user32.SendInput.restype = wintypes.UINT


def find_cs2_hwnd() -> int:
    return int(user32.FindWindowW(None, "Counter-Strike 2") or 0)


def focus_cs2(timeout_s: float = 3.0) -> int:
    hwnd = find_cs2_hwnd()
    if not hwnd:
        return 0
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if user32.GetForegroundWindow() == hwnd:
            return hwnd
        user32.ShowWindow(hwnd, 9)  # SW_RESTORE
        user32.SetForegroundWindow(hwnd)
        time.sleep(0.05)
    return hwnd if user32.GetForegroundWindow() == hwnd else 0


def press_scancode(scan: int, hold_s: float = 0.03) -> None:
    down = INPUT(type=INPUT_KEYBOARD)
    down.u.ki = KEYBDINPUT(wVk=0, wScan=scan, dwFlags=KEYEVENTF_SCANCODE, time=0, dwExtraInfo=0)
    up = INPUT(type=INPUT_KEYBOARD)
    up.u.ki = KEYBDINPUT(wVk=0, wScan=scan, dwFlags=KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP, time=0, dwExtraInfo=0)
    if user32.GetAsyncKeyState(0x23) & 0x8000 or not find_cs2_hwnd() or user32.GetForegroundWindow() != find_cs2_hwnd():
        raise RuntimeError("急停或失焦")
    if not user32.SendInput(1, ctypes.byref(down), ctypes.sizeof(INPUT)):
        raise RuntimeError("F8 按下失败")
    try:
        time.sleep(hold_s)
    finally:
        if not user32.SendInput(1, ctypes.byref(up), ctypes.sizeof(INPUT)):
            raise RuntimeError("F8 释放未知")


def exec_cmds(commands: list[str], timeout_s: float = 4.0) -> tuple[bool, str]:
    hwnd = focus_cs2()
    if not hwnd:
        return False, "CS2_WINDOW_NOT_FOUND"
    offset = LOG_PATH.stat().st_size if LOG_PATH.exists() else 0
    previous = CFG_PATH.read_bytes() if CFG_PATH.exists() else None
    payload = ("\n".join(commands) + "\n").encode()
    CFG_PATH.write_bytes(payload)
    try:
        time.sleep(0.04)
        press_scancode(SC_F8)
        want_end = any(cmd.strip().split()[0].lower() == "status" for cmd in commands if cmd.strip())
        return wait_receipt(offset, timeout_s, wait_for_status_end=want_end)
    finally:
        if CFG_PATH.exists() and CFG_PATH.read_bytes() == payload:
            if previous is None:
                CFG_PATH.unlink()
            else:
                CFG_PATH.write_bytes(previous)


def wait_receipt(offset: int, timeout_s: float, *, wait_for_status_end: bool = False) -> tuple[bool, str]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if LOG_PATH.exists() and LOG_PATH.stat().st_size > offset:
            with LOG_PATH.open("rb") as f:
                f.seek(offset)
                chunk = f.read().decode("utf-8", errors="replace")
            if "[InputService] execing xen_cmd" in chunk or "execing xen_cmd" in chunk:
                tail_deadline = min(deadline, time.monotonic() + (0.8 if wait_for_status_end else 0.06))
                while True:
                    time.sleep(0.04)
                    with LOG_PATH.open("rb") as f:
                        f.seek(offset)
                        chunk = f.read().decode("utf-8", errors="replace")
                    if not wait_for_status_end or "[Client] #end" in chunk or time.monotonic() >= tail_deadline:
                        break
                return True, chunk
        time.sleep(0.04)
    return False, "EXEC_ACK_TIMEOUT"


_GETPOS_RE = re.compile(
    r"setpos\s+([-\d.]+)\s+([-\d.]+)\s+([-\d.]+);\s*setang\s+([-\d.]+)\s+([-\d.]+)\s+([-\d.]+)"
)


def get_pos(timeout_s: float = 3.0) -> dict | None:
    ok, text = exec_cmds(["getpos"], timeout_s=timeout_s)
    if not ok:
        return None
    m = _GETPOS_RE.search(text)
    if not m:
        return None
    return {
        "x": float(m.group(1)),
        "y": float(m.group(2)),
        "z": float(m.group(3)),
        "pitch": float(m.group(4)),
        "yaw": float(m.group(5)),
        "roll": float(m.group(6)),
    }


def private_status(*, allow_training_bot: bool = False) -> bool:
    """默认要求空场。带靶检查只接受同一次完整回执中的单人回环和至多一个 BOT。"""
    ok, reply = exec_cmds(["status"])
    if not ok:
        return False
    if not allow_training_bot:
        return bool(re.search(r"Client:\s+Connected \[loopback:\d+\]", reply)
                    and re.search(r"players\s*:\s*1 humans?, 0 bots?\b", reply))

    # 不跨回执拼接连接类型和人数，也不接收已经转场的状态。
    if re.search(r"Loading map|Disconnected|Disconnecting|Changelevel|Connected to|Client connected", reply, re.I):
        return False
    prefix = r"^(?:\d{1,2}/\d{1,2} \d{2}:\d{2}:\d{2} )?"
    events = re.findall(prefix + r"(\[InputService\] execing xen_cmd\b.*|Client:.*|"
                        r"\[Client\] (?:players[ \t]*:.*|#end\b.*))", reply, re.M)
    if len(events) != 4:
        return False
    ack, connection, players, end = events
    return bool(ack.startswith("[InputService] execing xen_cmd")
                and re.match(r"Client:[ \t]+Connected \[loopback:\d+\](?:\s|$)", connection)
                and re.match(r"\[Client\] players[ \t]*:[ \t]*1 humans?,[ \t]*[01] bots?(?:\s|$)", players)
                and end.strip() == "[Client] #end")


def watch_probe(root, local, run_id, params, aux="xen-aux",
                config=r"C:\XenLab\releases\Xen-current\config.ini", timeout=16,
                *, allow_training_bot: bool = False):
    """由主机更新监护文件，辅助端负责在心跳丢失时独立清理。"""
    if (aux.startswith("-") or not re.fullmatch(r"[a-zA-Z0-9_-]+", run_id) or not re.fullmatch(r"[\w.-]+", aux)
            or not re.fullmatch(r"C:\\XenLab\\temp\\[A-Za-z0-9_-]+", local)
            or not re.fullmatch(r"C:\\XenLab\\releases\\[A-Za-z0-9_-]+\\config\.ini", config)
            or any(not re.fullmatch(r"[-a-zA-Z0-9_.]+", str(x)) for x in params)):
        raise ValueError("探针参数非法")
    guard = root / (run_id + ".live")
    output = root / ("run_" + run_id + ".json")
    existing = set(os.listdir(root)) if root.exists() else set()
    if output.name in existing or guard.name in existing:
        raise ValueError("拒绝重放同一批次")
    hwnd = find_cs2_hwnd()
    if (not hwnd or hwnd != user32.GetForegroundWindow()
            or not private_status(allow_training_bot=allow_training_bot)
            or user32.GetAsyncKeyState(0x23) & 0x8000):
        raise RuntimeError("未确认本地单人训练场")
    offset = LOG_PATH.stat().st_size
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", "ConnectTimeout=4",
           "-o", "ServerAliveInterval=2", "-o", "ServerAliveCountMax=2", aux, "powershell.exe",
           "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
           local + r"\kmbox_net_client.ps1", "-ConfigPath", config, "-OutputPath", local + "\\" + output.name,
           "-GuardFile", local + "\\" + guard.name, "-AllowPhysicalOutput", *map(str, params)]
    deadline = time.monotonic() + timeout
    stopped = False
    out_text = ""
    err_text = ""
    guard.touch(exist_ok=False)
    try:
        with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            while proc.poll() is None:
                if (user32.GetForegroundWindow() != hwnd or user32.GetAsyncKeyState(0x23) & 0x8000
                        or time.monotonic() >= deadline or LOG_PATH.stat().st_size < offset):
                    stopped = True
                    break
                with LOG_PATH.open("rb") as log:
                    log.seek(offset)
                    tail = log.read()
                    offset = log.tell()
                if re.search(rb"(?i)Loading map|CL:  (?:Disconnected|Connected to)|Disconnecting|Changelevel|Client connected", tail):
                    stopped = True
                    break
                guard.touch()
                time.sleep(.012)
            guard.unlink(missing_ok=True)
            out_bytes, err_bytes = proc.communicate(timeout=12)
            code = proc.returncode
            if out_bytes:
                out_text = out_bytes.decode("utf-8", errors="replace").strip().splitlines()[-1][:120]
            if err_bytes:
                err_text = err_bytes.decode("gbk", errors="replace").strip().splitlines()[0][:120]
    finally:
        guard.unlink(missing_ok=True)
    raw_report = None
    wait_until = time.monotonic() + 6.5
    while True:
        try:
            raw_report = output.read_text(encoding="utf-8-sig")
            break
        except FileNotFoundError:
            if time.monotonic() >= wait_until:
                break
            try:
                os.listdir(root)
            except OSError:
                pass
            time.sleep(0.08)
    if raw_report is None:
        detail = f" (code={code}, stopped={stopped}, out={out_text}, err={err_text})"
        raise RuntimeError("未回收原批次报告，停止后续动作" + detail)
    report = json.loads(raw_report)
    if any((report.get("cleanup") or {}).get(k, {}).get("ack_ok") is not True
           or report["cleanup"][k]["value"] != 0 for k in ("left", "wasd")):
        raise RuntimeError("cleanup_unknown")
    if (code or stopped or not report.get("success") or not report.get("commands")
            or not all(c.get("ack_ok") for c in report["commands"])):
        raise RuntimeError("批次中止，已确认释放")
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description="CS2 F8 + exec xen_cmd bridge")
    ap.add_argument("cmd", nargs="*", help="console commands separated by args")
    ap.add_argument("--getpos", action="store_true")
    ap.add_argument("--focus-only", action="store_true")
    ap.add_argument("--check-private", action="store_true")
    ap.add_argument("--allow-training-bot", action="store_true",
                    help="只与 --check-private 配合，允许私人单人回环中有一个训练 BOT")
    ap.add_argument("--guard-root", type=Path)
    ap.add_argument("--aux-host")
    ap.add_argument("--aux-directory")
    ap.add_argument("--aux-config")
    ap.add_argument("--run-id")
    ap.add_argument("--guard-weapon")
    ap.add_argument("--tap", nargs=3, type=int)
    ap.add_argument("--allow-physical-output", action="store_true")
    args = ap.parse_args()
    if args.allow_training_bot and (not args.check_private or args.tap or args.cmd
                                    or args.focus_only or args.getpos or args.allow_physical_output):
        ap.error("--allow-training-bot 只能用于独立的 --check-private 查询")
    if args.check_private:
        return 0 if private_status(allow_training_bot=args.allow_training_bot) else 2
    if args.tap:
        if not args.allow_physical_output or not args.guard_weapon or not args.guard_root:
            ap.error("需要监护路径、武器和设备授权开关")
        if not re.fullmatch(r"weapon_[a-z0-9_]+", args.guard_weapon):
            ap.error("武器名非法")
        shots, interval, hold = args.tap
        watch_probe(args.guard_root, args.aux_directory, args.run_id,
                    ["-Mode", "tap", "-Shots", shots, "-IntervalMs", interval, "-HoldMs", hold],
                    args.aux_host, args.aux_config)
        return 0
    if args.focus_only:
        hwnd = focus_cs2()
        print(f"hwnd={hwnd}")
        return 0 if hwnd else 1
    if args.getpos:
        pos = get_pos()
        if pos is None:
            print("GETPOS_FAILED", file=sys.stderr)
            return 1
        print(json.dumps(pos))
        return 0
    if not args.cmd:
        ap.error("need commands or --getpos")
    ok, text = exec_cmds(args.cmd)
    if not ok:
        print(f"FAILED: {text}", file=sys.stderr)
        return 1
    print("已收到 F8 执行回执")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
