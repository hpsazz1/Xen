#!/usr/bin/env python3
"""双机有界 KMBOX 实机验证与 SIFT/HUD 自动测量正式复用入口。

支持两类标准实机闭环模式（已获持续全量授权，保留全部硬件安全防线）：
1. counterpulse : 部署并运行 C++ auto_stop_counterpulse.exe（支持 --allow-monitor-waiting 双路径契约，
                  零伪造 monitor 遥测），配合主机 auto_stop_host_guard.py 四原因独立监护与 120fps 录像。
2. cycle-fire   : 面向 AK-47 / M4A1-S / Deagle 等武器执行“站定首发 → 横移 → 急停开火”有界实机批次，
                  自动核验辅机 5013 GSI 逐发弹匣递减、命令 ACK 与零报告释放，自动完成 120fps 录像的
                  SIFT 墙面单应弹道测量（Y_range / |slope|）与逐发 HUD 红绿/移速拼图提取。

收尾保证：默认在 finally 中恢复训练场 sv_infinite_ammo 1 并重启辅机生产 Xen Worker。
"""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys

try:
    import cv2
    import numpy as np
    from PIL import Image, ImageGrab
except ModuleNotFoundError:
    _py312 = Path(r"C:\Program Files\Python312\python.exe")
    if _py312.exists() and Path(sys.executable).resolve() != _py312.resolve() and not os.environ.get("XEN_PY312_REEXEC"):
        _env = dict(os.environ, XEN_PY312_REEXEC="1")
        raise SystemExit(subprocess.call([str(_py312), "-I", "-B", __file__, *sys.argv[1:]], env=_env))
    raise

import argparse
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import pickle
import re
import shutil
import tempfile
import threading
import time
import uuid

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import auto_stop_host_guard as host_guard  # noqa: E402
import auxiliary_worker_ctl as aux_ctl  # noqa: E402
import cs2_f8_bridge as bridge  # noqa: E402
import cs2_practice_session as cs2_sess  # noqa: E402

RECORDER_EXE = ROOT / "cache" / "tools" / "recorder" / "XenRecorder.exe"
KMBOX_CLIENT_PS1 = HERE / "kmbox_net_client.ps1"
INVOKE_COUNTERPULSE_PS1 = HERE / "invoke_auto_stop_counterpulse.ps1"
INVOKE_AUX_PS1 = HERE / "invoke_auxiliary_powershell.ps1"
COUNTERPULSE_EXE_DEFAULT = ROOT / "build" / "nvidia" / "Release" / "auto_stop_counterpulse.exe"
OCR_TEMPLATES_PKL = (
    ROOT / "docs" / "evidence" / "XEN-AUTO-STOP-THRESHOLD-20261222-001" / "round2" / "ocr_templates.pkl"
)

AUX_SMB_TEMP_ROOT = Path(r"\\192.168.3.20\XenLab$\temp")
AUX_LOCAL_TEMP_ROOT = r"C:\XenLab\temp"
AUX_CONFIG_LOCAL = r"C:\XenLab\releases\Xen-current\config.ini"
AUX_NVIDIA_DIR_LOCAL = r"C:\XenLab\releases\Xen-current\runtimes\nvidia"

AF_POSE = (1181.0, 535.0, 71.648842, 0.689392, 178.953552, 0.0)
BOT_SAFE_POSE = (1181.0, 360.0, 71.648842)

WEAPON_DEFAULTS: dict[str, dict[str, object]] = {
    "ak47": {
        "raw": "weapon_ak47",
        "slot": "slot1",
        "interval_ms": 300,
        "hold_ms": 25,
        "recovery_wait_ms": 0,
        "move_ms": 150,
        "cycle_move_ms": 170,
        "counter_hold_ms": 48,
        "shot_delay_ms": 20,
        "first_counter_hold_ms": 48,
        "first_shot_delay_ms": 20,
    },
    "m4a1_s": {
        "raw": "weapon_m4a1_silencer",
        "slot": "slot1",
        "interval_ms": 260,
        "hold_ms": 25,
        "recovery_wait_ms": 0,
        "move_ms": 150,
        "cycle_move_ms": 136,
        "counter_hold_ms": 46,
        "shot_delay_ms": 18,
        "first_counter_hold_ms": 34,
        "first_shot_delay_ms": 18,
    },
    "deagle": {
        "raw": "weapon_deagle",
        "slot": "slot2",
        "interval_ms": 600,
        "hold_ms": 35,
        "recovery_wait_ms": 295,
        "move_ms": 150,
        "cycle_move_ms": 150,
        "counter_hold_ms": 47,
        "shot_delay_ms": 20,
        "first_counter_hold_ms": 47,
        "first_shot_delay_ms": 20,
    },
}

GUARDED_VKS = (1, 2, 4, 5, 6, 16, 17, 32, 35, 65, 68, 87, 83)


def sha256_hex(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while b := f.read(1 << 20):
            h.update(b)
    return h.hexdigest()


def assert_no_host_keys_pressed() -> None:
    pressed = [vk for vk in GUARDED_VKS if bridge.user32.GetAsyncKeyState(vk) & 0x8000]
    if pressed:
        raise RuntimeError(f"主机存在按下状态的物理/虚拟按键 {pressed}，拒绝启动实机输出")


def assert_training_scene_ready(allow_training_bot: bool = True) -> None:
    cs2_sess.force_focus_cs2()
    assert_no_host_keys_pressed()
    if not bridge.private_status(allow_training_bot=allow_training_bot):
        raise RuntimeError("主机 CS2 未处于有效本地私人回环训练场（1 human, 0..1 bot）")


def read_aux_gsi_once(ssh_host: str = "xen-aux", expected_map: str = "de_dust2") -> dict:
    """当辅机 Xen 已停止时，在辅机 192.168.3.20:5013 临时接收单包 CS2 GSI 报文以核对武器与弹匣。"""
    ps = f"""
if (Get-Process -Name Xen -ErrorAction SilentlyContinue) {{ throw 'Xen 仍在运行，不能抢占 5013 端口' }}
$server = [Net.HttpListener]::new()
$server.Prefixes.Add('http://192.168.3.20:5013/')
try {{
    $server.Start()
    $until = [DateTime]::UtcNow.AddSeconds(7)
    while ([DateTime]::UtcNow -lt $until) {{
        $next = $server.GetContextAsync()
        if (-not $next.Wait(6500)) {{ break }}
        $ctx = $next.Result
        $req = $ctx.Request
        $ok = ($req.HttpMethod -eq 'POST' -and $req.ContentLength64 -gt 0 -and $req.ContentLength64 -lt 131072)
        $body = ''
        if ($ok) {{
            $reader = [IO.StreamReader]::new($req.InputStream)
            $body = $reader.ReadToEnd()
            $reader.Dispose()
        }}
        $ctx.Response.StatusCode = 200
        $ctx.Response.Close()
        if (-not $ok) {{ continue }}
        $doc = $body | ConvertFrom-Json
        $active = @($doc.player.weapons.PSObject.Properties.Value | Where-Object {{ $_.state -eq 'active' }})
        if ($active.Count -eq 1 -and $doc.map.name -eq '{expected_map}') {{
            [ordered]@{{
                map = [string]$doc.map.name
                phase = [string]$doc.round.phase
                raw = [string]$active[0].name
                clip = [int]$active[0].ammo_clip
            }} | ConvertTo-Json -Compress
            return
        }}
    }}
    throw '等待 CS2 GSI 5013 推送超时'
}} finally {{
    if ($server.IsListening) {{ $server.Stop() }}
    $server.Close()
}}
"""
    return json.loads(aux_ctl.run_ssh_ps(ps, ssh_host=ssh_host, timeout_s=15.0))


def verify_probe_receipt(report: dict, expected_shots: int | None = None) -> None:
    if report.get("cleanup_unknown") is not False:
        raise RuntimeError(f"cleanup_unknown 非 False: {report.get('cleanup_unknown')}")
    cleanup = report.get("cleanup") or {}
    for key in ("left", "wasd"):
        item = cleanup.get(key) or {}
        if item.get("ack_ok") is not True or item.get("value") != 0:
            raise RuntimeError(f"清理回执未确认归零 ({key}): {item}")
    cmds = report.get("commands") or []
    if not report.get("success") or not cmds or not all(c.get("ack_ok") is True for c in cmds):
        raise RuntimeError("探针命令未全部成功或缺少 ACK")
    if expected_shots is not None:
        downs = [c for c in cmds if c.get("kind") == "left_button" and c.get("value") == 1]
        ups = [c for c in cmds if c.get("kind") == "left_button" and c.get("value") == 0]
        if len(downs) != expected_shots or len(ups) != expected_shots:
            raise RuntimeError(f"左键按下/抬起次数 ({len(downs)}/{len(ups)}) 与预期发数 {expected_shots} 不一致")


# ---------------- SIFT + HUD 离线测量 ----------------

def _load_ocr_refs() -> dict | None:
    if OCR_TEMPLATES_PKL.exists():
        return pickle.loads(OCR_TEMPLATES_PKL.read_bytes())
    return None


def _hud_color_and_ocr(hud_bgr: np.ndarray, refs: dict | None) -> tuple[str, str | None]:
    h = hud_bgr.astype(np.int16)
    green = ((h[:, :, 1] > 120) & (h[:, :, 1] - h[:, :, 2] > 20)).astype(np.uint8)
    redm = ((h[:, :, 2] > 145) & (h[:, :, 2] - h[:, :, 1] > 32)).astype(np.uint8)
    color = "G" if int(green.sum()) >= int(redm.sum()) else "R"
    if refs is None:
        return color, None
    m = green | redm
    stats = cv2.connectedComponentsWithStats(m)[2][1:]
    bits = sorted(
        (x, y, w, hh, n)
        for x, y, w, hh, n in stats
        if n > 50 and 6 <= w <= 16 and 16 <= hh <= 24 and x > 18
    )
    if not 1 <= len(bits) <= 3:
        return color, None
    digits = ""
    for x, y, w, hi, _ in bits:
        glyph = cv2.resize(m[y : y + hi, x : x + w].astype("float32"), (14, 21))
        dist = sorted(
            (min(float(np.mean(np.abs(glyph - tpl))) for tpl in bank), digit)
            for digit, bank in refs.items()
        )
        if dist[0][0] > 0.14 or dist[1][0] - dist[0][0] < 0.025:
            return color, None
        digits += dist[0][1]
    if int(digits) > 250 or (len(digits) > 1 and digits[0] == "0"):
        return color, None
    return color, digits + color


def _wall_red_mask(frame: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    roi = frame[540:850, 300:2260]
    b, g, r = cv2.split(roi)
    red = cv2.inRange(cv2.subtract(r, cv2.max(g, b)), 65, 255)
    mask = cv2.inRange(roi, (0, 0, 155), (160, 166, 255)) & red
    return roi, mask


def _extract_wall_components(frame: np.ndarray) -> list[tuple[float, float, int, int, int]]:
    _, m = _wall_red_mask(frame)
    dilated = cv2.dilate(m, np.ones((3, 7), np.uint8))
    st = cv2.connectedComponentsWithStats(dilated)[2][1:]
    comps = [(int(x), int(y), int(w), int(h), int(n)) for x, y, w, h, n in st if n >= 200 and y < 240]
    normal = [c for c in comps if 18 <= c[2] <= 44 and 18 <= c[3] <= 29]
    out: list[tuple[float, float, int, int, int]] = [
        (float(x + w / 2), float(y + h / 2), w, h, n) for x, y, w, h, n in normal
    ]
    if normal:
        tx, ty, tw, th, _ = max(normal, key=lambda c: c[2])
        tpl = (m[ty : ty + th, tx : tx + tw] > 0).astype(np.float32)
        if tpl.sum() >= 150:
            for x, y, w, h, n in comps:
                if not (w > 44 or h > 29):
                    continue
                pad = 20
                rx0, ry0 = max(0, x - pad), max(0, y - pad)
                rx1, ry1 = min(m.shape[1], x + w + pad), min(m.shape[0], y + h + pad)
                reg = (m[ry0:ry1, rx0:rx1] > 0).astype(np.float32)
                if reg.shape[0] < th or reg.shape[1] < tw:
                    continue
                rr = cv2.matchTemplate(reg, tpl, cv2.TM_CCORR).copy()
                peaks = []
                for _ in range(2):
                    _, mx, _, mxl = cv2.minMaxLoc(rr)
                    peaks.append((mx, (rx0 + mxl[0], ry0 + mxl[1])))
                    cv2.circle(rr, mxl, 6, -1, -1)
                if min(p[0] for p in peaks) >= float(tpl.sum()) * 0.85:
                    for _, (px, py) in peaks:
                        out.append((float(px + tw / 2), float(py + th / 2), tw, th, n))
                else:
                    out.append((float(x + w / 2), float(y + h / 2), w, h, n))
    return out


def analyze_cycle_video(folder: Path, rounds_spec: list[dict], tap_interval_ms: int, weapon_raw: str) -> list[dict]:
    mkv = next(folder.glob("*.mkv"))
    jsonl = next(folder.glob("*.jsonl"))
    sync_lines = [json.loads(ln) for ln in jsonl.read_text(encoding="utf-8").splitlines() if ln.strip()]
    mark = sync_lines[1]
    video_unix_offset = int(mark["render_begin_system_unix_ns"]) / 1e9 - float(mark["video_seconds"])

    sift = cv2.SIFT_create(nfeatures=3000, contrastThreshold=0.01, edgeThreshold=15)
    refs = _load_ocr_refs()
    cap = cv2.VideoCapture(str(mkv))
    fps = float(cap.get(cv2.CAP_PROP_FPS) or 120.0)
    results: list[dict] = []

    try:
        for idx, rspec in enumerate(rounds_spec):
            kk = f"{idx:02d}"
            pend = json.loads((folder / f"pending{kk}.json").read_text(encoding="utf-8-sig"))
            probe = json.loads((folder / f"probe{kk}.json").read_text(encoding="utf-8-sig"))
            downs = [int(c["submit_ns"]) for c in probe["commands"] if c["kind"] == "left_button" and c["value"] == 1]
            offsets = [round((t - downs[0]) * fps / 1e9) for t in downs]
            gaps_ms = [round((downs[j] - downs[j - 1]) / 1e6, 3) for j in range(1, len(downs))]

            lo_frame = max(0, round(fps * (int(pend["start_unix_ns"]) / 1e9 - video_unix_offset)) - 12)
            cap.set(cv2.CAP_PROP_POS_FRAMES, lo_frame)
            cur = lo_frame - 1
            hit_frame = -1
            while cur - lo_frame < 650:
                ok, frm = cap.read()
                if not ok:
                    break
                cur += 1
                center_wall = frm[535:852, 990:1570]
                b, g, r = cv2.split(center_wall)
                red_cnt = int(cv2.countNonZero(cv2.inRange(cv2.subtract(r, cv2.max(g, b)), 65, 255)))
                if red_cnt > 50:
                    hit_frame = cur
                    break
            if hit_frame < 10:
                raise RuntimeError(f"轮次 {kk} 未能在录像中定位首红弹着点 (lo={lo_frame})")

            cap.set(cv2.CAP_PROP_POS_FRAMES, hit_frame - 10)
            needed_rel = {-10}
            for off in offsets:
                for d in range(7, 33):
                    needed_rel.add(off + d)
            frames: dict[int, np.ndarray] = {}
            for rel in range(-10, offsets[-1] + 34):
                ok, frm = cap.read()
                if not ok:
                    break
                if rel in needed_rel:
                    frames[rel] = frm

            # 保存逐发 4 行时间窗 HUD 拼图供核验
            hud_rows = []
            for row_off in (16, 21, 26, 30):
                row_imgs = [frames[min(max(frames.keys()), x + row_off)][970:1014, 285:401] for x in offsets]
                hud_rows.append(np.hstack(row_imgs))
            grid = np.vstack(hud_rows)
            Image.fromarray(cv2.cvtColor(grid, cv2.COLOR_BGR2RGB)).resize(
                (grid.shape[1] * 2, grid.shape[0] * 2)
            ).save(folder / f"grid{kk}.png")

            # 逐发 HUD 颜色与 OCR 识别
            shot_huds = []
            shot_colors = []
            for x in offsets:
                ocr_votes = []
                col_votes = []
                for d in range(18, 32):
                    if x + d in frames:
                        crop = frames[x + d][974:1012, 287:365]
                        c, val = _hud_color_and_ocr(crop, refs)
                        col_votes.append(c)
                        if val:
                            ocr_votes.append(val)
                maj_col = Counter(col_votes).most_common(1)[0][0] if col_votes else "?"
                maj_ocr = Counter(ocr_votes).most_common(1)[0][0] if ocr_votes else None
                shot_colors.append(maj_col)
                shot_huds.append(maj_ocr or f"?{maj_col}")

            # SIFT 单应变换测量墙面弹孔未取整坐标
            base_gray = cv2.cvtColor(frames[-10][540:850, 300:2260], cv2.COLOR_BGR2GRAY)
            kp0, des0 = sift.detectAndCompute(base_gray, None)
            pts: list[list[float]] = []
            probe_frames = (16, 21, 26) if weapon_raw == "weapon_deagle" else (7, 11, 16)
            direction = rspec["direction"]
            for x in offsets:
                cands = []
                for d in probe_frames:
                    if x + d not in frames:
                        continue
                    frm = frames[x + d]
                    g1 = cv2.cvtColor(frm[540:850, 300:2260], cv2.COLOR_BGR2GRAY)
                    kp1, des1 = sift.detectAndCompute(g1, None)
                    if des0 is None or des1 is None:
                        continue
                    matches = cv2.BFMatcher().knnMatch(des0, des1, k=2)
                    good = [m for pair in matches if len(pair) == 2 for m, nn in [pair] if m.distance < 0.75 * nn.distance]
                    if len(good) < 8:
                        continue
                    src = np.float32([kp0[m.queryIdx].pt for m in good]).reshape(-1, 1, 2)
                    dst = np.float32([kp1[m.trainIdx].pt for m in good]).reshape(-1, 1, 2)
                    H, mask = cv2.findHomography(dst, src, cv2.RANSAC, 3.0)
                    if H is None or int(mask.sum()) < 8:
                        continue
                    cs = _extract_wall_components(frm)
                    if not cs:
                        continue
                    raw_pts = np.float32([[c[0], c[1]] for c in cs]).reshape(-1, 1, 2)
                    mapped = cv2.perspectiveTransform(raw_pts, H).reshape(-1, 2)
                    mlist = [(float(p[0]), float(p[1])) for p in mapped]
                    cands.append(sorted(mlist, reverse=(direction == "A"))[-1])
                if len(cands) >= 2:
                    pts.append(np.median(np.array(cands), axis=0).tolist())

            y_range = None
            slope = None
            if len(pts) == len(downs) and len(pts) >= 3:
                xs = np.array([p[0] for p in pts], dtype=float)[1:]
                ys = np.array([p[1] for p in pts], dtype=float)[1:]
                y_range = float(ys.max() - ys.min())
                xc = xs - xs.mean()
                denom = float((xc * xc).sum())
                slope = float((xc * (ys - ys.mean())).sum() / denom) if denom > 0 else 0.0

            all_green = all(c == "G" for c in shot_colors)
            cadence_ok = bool(
                gaps_ms
                and gaps_ms[0] <= tap_interval_ms + 35.0
                and all(tap_interval_ms - 5.0 <= g <= tap_interval_ms + 10.0 for g in gaps_ms[1:])
            )
            ballistics_ok = bool(y_range is not None and slope is not None and y_range <= 10.0 and abs(slope) <= 0.050)
            deagle_nonzero_ok = True
            if weapon_raw == "weapon_deagle":
                for h_val in shot_huds[1:]:
                    if h_val.startswith("0"):
                        deagle_nonzero_ok = False

            results.append(
                {
                    "round": kk,
                    "direction": direction,
                    "hit_frame": hit_frame,
                    "intervals_ms": gaps_ms,
                    "hud": shot_huds,
                    "hud_colors": shot_colors,
                    "all_green": all_green,
                    "points": pts,
                    "y_range_px": y_range,
                    "slope_px_per_px": slope,
                    "cadence_ok": cadence_ok,
                    "ballistics_ok": ballistics_ok,
                    "deagle_nonzero_ok": deagle_nonzero_ok,
                    "pass_gate": bool(all_green and cadence_ok and ballistics_ok and deagle_nonzero_ok),
                }
            )
    finally:
        cap.release()

    (folder / "analysis.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
    return results


# ---------------- 子命令 1：双路径 counterpulse ----------------

def run_counterpulse_mode(args: argparse.Namespace) -> dict:
    exe_path = args.executable.resolve()
    id_path = exe_path.with_name(exe_path.name + ".identity.json")
    if not exe_path.exists() or not id_path.exists():
        raise FileNotFoundError(f"未找到 counterpulse 可执行文件或 identity: {exe_path}")

    assert_training_scene_ready(allow_training_bot=True)
    cs2_sess.exec_robust(["sv_cheats 1", "sv_infinite_ammo 1", "cl_showpos 1", "sv_showimpacts 2", "r_cleardecals"])

    run_tag = args.label or ("cp-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:6])
    out_dir = (args.output_root / run_tag).resolve()
    out_dir.mkdir(parents=True, exist_ok=False)

    remote_name = "harness-" + run_tag
    remote_smb = AUX_SMB_TEMP_ROOT / remote_name
    remote_local = AUX_LOCAL_TEMP_ROOT + "\\" + remote_name
    (remote_smb / "tools").mkdir(parents=True, exist_ok=False)

    shutil.copy2(exe_path, remote_smb / "tools" / exe_path.name)
    shutil.copy2(id_path, remote_smb / "tools" / id_path.name)
    # 写入 UTF-8 BOM 兼容辅机 Windows PowerShell 5.1
    cp_ps1_text = INVOKE_COUNTERPULSE_PS1.read_text(encoding="utf-8-sig")
    (remote_smb / "tools" / INVOKE_COUNTERPULSE_PS1.name).write_text(cp_ps1_text, encoding="utf-8-sig", newline="\r\n")

    aux_ctl.graceful_stop_worker(ssh_host=args.ssh_host)
    restored = False
    try:
        prep_ps = f"""
$global:LASTEXITCODE = 0
$env:PATH = '{AUX_NVIDIA_DIR_LOCAL};' + $env:PATH
& '{remote_local}\\tools\\invoke_auto_stop_counterpulse.ps1' -Mode Prepare `
  -RunDirectory '{remote_local}\\run' `
  -Executable '{remote_local}\\tools\\{exe_path.name}' `
  -ConfigPath '{AUX_CONFIG_LOCAL}' `
  -Baseline {args.baseline} -Shots {args.shots} `
  -FireDelayMs {args.fire_delay_ms} -FireIntervalMs {args.fire_interval_ms} `
  -MoveDuringFireDelay (${str(bool(args.move_during_fire_delay)).lower()}) `
  -Direction {args.direction} -MoveMs {args.move_ms} `
  -CounterHoldMs {args.counter_hold_ms} -CounterDelayMs {args.counter_delay_ms} `
  -ShotAfterReleaseMs {args.shot_after_release_ms} -ShotHoldMs {args.shot_hold_ms}
if (-not $? -or ($null -ne $LASTEXITCODE -and $LASTEXITCODE -ne 0)) {{ throw "PREPARE_FAILED:$LASTEXITCODE" }}
$s = '{remote_local}\\run\\sampling-settings.json'
$txt = [IO.File]::ReadAllText($s)
$txt = [regex]::Replace($txt, '"hud_enabled"\\s*:\\s*true', '"hud_enabled": false')
[IO.File]::WriteAllText($s, $txt, [Text.UTF8Encoding]::new($false))
'PREPARED'
"""
        aux_ctl.run_ssh_ps(prep_ps, ssh_host=args.ssh_host)

        allow_wait_flag = "-AllowMonitorWaiting" if args.allow_monitor_waiting else ""
        launch_payload = f"""
$ErrorActionPreference = 'Stop'
$global:LASTEXITCODE = 0
$env:PATH = '{AUX_NVIDIA_DIR_LOCAL};' + $env:PATH
if (@(Get-Process -Name Xen,XenLauncher,auto_stop_counterpulse -ErrorAction SilentlyContinue).Count -gt 0) {{
    throw 'OTHER_DEVICE_OWNER_ACTIVE'
}}
& '{remote_local}\\tools\\invoke_auto_stop_counterpulse.ps1' -Mode Launch `
  -RunDirectory '{remote_local}\\run' `
  -AllowPhysicalOutput {allow_wait_flag} -Confirm AUTO_STOP_COUNTERPULSE
if (-not $? -or ($null -ne $LASTEXITCODE -and $LASTEXITCODE -ne 0)) {{ exit 1 }}
exit 0
"""
        with tempfile.NamedTemporaryFile("w", suffix=".ps1", encoding="utf-8-sig", delete=False) as tf:
            tf.write(launch_payload)
            payload_path = Path(tf.name)

        rec_duration = max(18, int(args.shots * max(args.fire_interval_ms, 300) / 1000) + 14)
        rec = subprocess.Popen(
            [
                str(RECORDER_EXE), "--no-audio", "--fps", "120",
                "--duration", str(rec_duration), "--aux-url", "none",
                "--output", str(out_dir),
            ],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        time.sleep(1.5)
        if rec.poll() is not None:
            raise RuntimeError(f"XenRecorder 启动失败 (exit={rec.returncode})")

        assert_training_scene_ready(allow_training_bot=True)
        log_offset = bridge.LOG_PATH.stat().st_size if bridge.LOG_PATH.exists() else 0
        started = time.monotonic()
        stop_events: list[host_guard.HostGuardSnapshot] = []
        done_evt = threading.Event()

        def host_watch() -> None:
            nonlocal log_offset
            while not done_evt.is_set():
                cs2_hwnd = bridge.find_cs2_hwnd()
                fg_hwnd = int(bridge.user32.GetForegroundWindow() or 0)
                end_down = bool(bridge.user32.GetAsyncKeyState(0x23) & 0x8000)
                tail = b""
                if bridge.LOG_PATH.exists():
                    with bridge.LOG_PATH.open("rb") as f:
                        f.seek(log_offset)
                        tail = f.read()
                        log_offset = f.tell()
                decision = host_guard.evaluate_host_guard(
                    elapsed_s=time.monotonic() - started,
                    deadline_s=float(rec_duration + 12),
                    foreground_hwnd=fg_hwnd,
                    cs2_hwnd=cs2_hwnd,
                    end_down=end_down,
                    log_tail=tail,
                )
                if decision.should_stop:
                    stop_events.append(decision)
                    stop_payload = host_guard.format_stop_payload(decision)
                    for sp in (remote_smb / "run" / "result" / "STOP", remote_smb / "exec" / ".auxiliary" / "STOP"):
                        sp.parent.mkdir(parents=True, exist_ok=True)
                        sp.write_text(stop_payload, encoding="utf-8")
                    return
                time.sleep(0.012)

        watcher = threading.Thread(target=host_watch, daemon=True)
        watcher.start()
        try:
            subprocess.run(
                [
                    "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-File", str(INVOKE_AUX_PS1),
                    "-SshHost", args.ssh_host,
                    "-RequireAdministrator",
                    "-Mode", "Start",
                    "-RunDirectory", remote_local + r"\exec",
                    "-ScriptPath", str(payload_path),
                    "-TimeoutSeconds", str(rec_duration + 15),
                ],
                check=True, capture_output=True, text=True, encoding="utf-8", errors="replace",
            )
            aux_res = None
            while time.monotonic() - started < rec_duration + 18:
                rf = remote_smb / "exec" / ".auxiliary" / "result.json"
                if rf.exists():
                    try:
                        st = json.loads(rf.read_text(encoding="utf-8-sig"))
                    except Exception:
                        st = {}
                    if st.get("child_exit_confirmed"):
                        aux_res = st
                        break
                time.sleep(0.1)
            if aux_res is None:
                raise RuntimeError("等待辅机 counterpulse 子进程退出确认超时")

            cs2_sess.force_focus_cs2()
            snap = ImageGrab.grab()
            snap.crop((295, 970, 401, 1014)).save(out_dir / "hud_end.png")
            snap.crop((1060, 490, 1500, 810)).save(out_dir / "wall_end.png")
        finally:
            done_evt.set()
            watcher.join(timeout=2.0)
            payload_path.unlink(missing_ok=True)
            subprocess.run(
                [
                    "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-File", str(INVOKE_AUX_PS1),
                    "-SshHost", args.ssh_host,
                    "-RequireAdministrator",
                    "-Mode", "Recover",
                    "-RunDirectory", remote_local + r"\exec",
                ],
                check=False, capture_output=True, text=True, encoding="utf-8", errors="replace",
            )
            rec.wait(timeout=25)

        if (remote_smb / "run").exists():
            shutil.copytree(remote_smb / "run", out_dir / "counterpulse_run")

        res_dir = out_dir / "counterpulse_run" / "result"
        report_file = res_dir / "result.json"
        if not report_file.exists():
            report_file = res_dir / "report.json"
        report_data = json.loads(report_file.read_text(encoding="utf-8-sig")) if report_file.exists() else None
        startup_file = res_dir / "startup.json"
        startup_data = json.loads(startup_file.read_text(encoding="utf-8-sig")) if startup_file.exists() else None
        guard_summary = host_guard.summarize_stop_events(stop_events)
        vids = list(out_dir.glob("*.mkv"))
        summary = {
            "label": run_tag,
            "mode": "counterpulse",
            "allow_monitor_waiting": bool(args.allow_monitor_waiting),
            "auxiliary_task": aux_res,
            "host_guard": guard_summary,
            "video": {"file": vids[0].name, "sha256": sha256_hex(vids[0]), "exit_code": rec.returncode} if vids else None,
            "report_success": report_data.get("success") if isinstance(report_data, dict) else False,
            "failure_reason": (
                report_data.get("failure_reason") or report_data.get("reason") or report_data.get("failure")
            ) if isinstance(report_data, dict) else "MISSING_REPORT",
            "key_state_path": (
                (report_data.get("monitor_evidence") or {}).get("key_state_path")
                or report_data.get("key_state_path")
                or ((startup_data or {}).get("readiness") or {}).get("key_state_path")
            ) if isinstance(report_data, dict) else None,
            "monitor_evidence": report_data.get("monitor_evidence") if isinstance(report_data, dict) else None,
            "output_directory": str(out_dir),
        }
        (out_dir / "harness_summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
        if not args.leave_worker_stopped:
            aux_ctl.start_worker(ssh_host=args.ssh_host)
            restored = True
            summary["worker_restored"] = True
        return summary
    finally:
        shutil.rmtree(remote_smb, ignore_errors=True)
        if not args.leave_worker_stopped and not restored:
            try:
                aux_ctl.start_worker(ssh_host=args.ssh_host)
            except Exception:
                pass


# ---------------- 子命令 2：多武器 cycle-fire ----------------

def equip_and_reset_pose(weapon_raw: str, slot: str, pose: tuple[float, float, float, float, float, float],
                         ssh_host: str) -> dict:
    x, y, z, pitch, yaw, roll = pose
    cs2_sess.exec_robust(["setpos -880 -808 169.938", "setang 0 180 0", "slot1", "drop"])
    time.sleep(0.18)
    cs2_sess.exec_robust(["slot2", "drop"])
    time.sleep(0.20)
    cs2_sess.exec_robust([
        f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}",
        "sv_infinite_ammo 2",
        "weapon_accuracy_nospread 0",
        "sv_showimpacts 2",
        "sv_showimpacts_time 1.5",
        "cl_showpos 1",
        f"give {weapon_raw}",
    ])
    time.sleep(0.45)
    cs2_sess.exec_robust([slot, "r_cleardecals"])
    time.sleep(0.95)
    gsi = read_aux_gsi_once(ssh_host=ssh_host)
    if gsi.get("raw") != weapon_raw or int(gsi.get("clip", 0)) <= 1:
        raise RuntimeError(f"配枪核验失败 ({weapon_raw}): {gsi}")
    return gsi


def run_cycle_fire_mode(args: argparse.Namespace) -> dict:
    spec = dict(WEAPON_DEFAULTS[args.weapon])
    for field in (
        "interval_ms", "hold_ms", "recovery_wait_ms", "move_ms", "cycle_move_ms",
        "counter_hold_ms", "shot_delay_ms", "first_counter_hold_ms", "first_shot_delay_ms",
    ):
        val = getattr(args, field)
        if val is not None:
            spec[field] = val

    weapon_raw = str(spec["raw"])
    slot = str(spec["slot"])
    interval_ms = int(spec["interval_ms"])
    hold_ms = int(spec["hold_ms"])
    recovery_wait_ms = int(spec["recovery_wait_ms"])
    directions = [d.strip().upper() for d in args.directions.split(",") if d.strip()]
    if not directions or any(d not in ("A", "D") for d in directions):
        raise ValueError("--directions 仅支持由 A/D 组成的逗号分隔列表，如 'D,A'")

    assert_training_scene_ready(allow_training_bot=True)
    cs2_sess.exec_robust(["say .movement on"])
    time.sleep(0.25)

    run_tag = args.label or (
        f"cf-{args.weapon}-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:4]
    )
    out_dir = (args.output_root / run_tag).resolve()
    out_dir.mkdir(parents=True, exist_ok=False)

    remote_name = "cf-" + re.sub(r"[^A-Za-z0-9_-]", "_", run_tag)
    remote_smb = AUX_SMB_TEMP_ROOT / remote_name
    remote_local = AUX_LOCAL_TEMP_ROOT + "\\" + remote_name
    remote_smb.mkdir(parents=True, exist_ok=False)

    # 写入 UTF-8 BOM 的正式 kmbox_net_client.ps1
    kmbox_ps1_text = KMBOX_CLIENT_PS1.read_text(encoding="utf-8-sig")
    (remote_smb / "kmbox_net_client.ps1").write_text(kmbox_ps1_text, encoding="utf-8-sig", newline="\r\n")

    aux_ctl.graceful_stop_worker(ssh_host=args.ssh_host)
    restored = False
    try:
        gsi_init = equip_and_reset_pose(weapon_raw, slot, AF_POSE, ssh_host=args.ssh_host)
        clip_expected = int(gsi_init["clip"])
        if args.shots >= clip_expected:
            raise ValueError(f"单轮发数 {args.shots} 超过当前弹匣容量 {clip_expected} - 1")

        rounds_spec = [
            {
                "direction": d,
                "shots": args.shots,
                "move_ms": int(spec["move_ms"]),
                "cycle_move_ms": int(spec["cycle_move_ms"]),
                "counter_hold_ms": int(spec["counter_hold_ms"]),
                "shot_delay_ms": int(spec["shot_delay_ms"]),
                "first_counter_hold_ms": int(spec["first_counter_hold_ms"]),
                "first_shot_delay_ms": int(spec["first_shot_delay_ms"]),
                "recovery_wait_ms": recovery_wait_ms,
            }
            for d in directions
        ]
        duration_s = 15 + 13 * len(rounds_spec)
        (out_dir / "run.json").write_text(
            json.dumps(
                {
                    "label": run_tag,
                    "mode": "cycle_fire",
                    "weapon": weapon_raw,
                    "tap_interval_ms": interval_ms,
                    "hold_ms": hold_ms,
                    "clip_start": clip_expected,
                    "pose": AF_POSE,
                    "rounds": rounds_spec,
                    "created_utc": datetime.now(timezone.utc).isoformat(),
                },
                ensure_ascii=False,
                indent=2,
            ),
            encoding="utf-8",
        )

        rec = subprocess.Popen(
            [
                str(RECORDER_EXE), "--no-audio", "--fps", "120",
                "--duration", str(duration_s), "--aux-url", "none",
                "--output", str(out_dir),
            ],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        time.sleep(1.5)
        if rec.poll() is not None:
            raise RuntimeError("XenRecorder 未正常启动")

        x, y, z, pitch, yaw, roll = AF_POSE
        try:
            for idx, rspec in enumerate(rounds_spec):
                kk = f"{idx:02d}"
                if clip_expected <= int(rspec["shots"]):
                    gsi_refill = equip_and_reset_pose(weapon_raw, slot, AF_POSE, ssh_host=args.ssh_host)
                    clip_expected = int(gsi_refill["clip"])
                cs2_sess.exec_robust([f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}", "r_cleardecals"])
                time.sleep(0.70)
                pos_before = bridge.get_pos()
                gsi_before = read_aux_gsi_once(ssh_host=args.ssh_host)
                if gsi_before.get("raw") != weapon_raw or int(gsi_before.get("clip", -1)) != clip_expected:
                    raise RuntimeError(f"发射前 GSI 弹匣不匹配: actual={gsi_before}, expected_clip={clip_expected}")

                assert_training_scene_ready(allow_training_bot=True)
                run_id = f"{re.sub(r'[^A-Za-z0-9_-]', '_', run_tag)}_{idx}_{time.time_ns()}"
                probe_params = [
                    "-Mode", "cycle_fire",
                    "-Shots", rspec["shots"],
                    "-IntervalMs", interval_ms,
                    "-HoldMs", hold_ms,
                    "-Direction", rspec["direction"],
                    "-MoveMs", rspec["move_ms"],
                    "-CycleMoveMs", rspec["cycle_move_ms"],
                    "-CounterHoldMs", rspec["counter_hold_ms"],
                    "-ShotDelayMs", rspec["shot_delay_ms"],
                    "-FirstCounterHoldMs", rspec["first_counter_hold_ms"],
                    "-FirstShotDelayMs", rspec["first_shot_delay_ms"],
                    "-RecoveryWaitMs", rspec["recovery_wait_ms"],
                ]
                (out_dir / f"pending{kk}.json").write_text(
                    json.dumps(
                        {
                            "id": run_id,
                            "start_unix_ns": time.time_ns(),
                            "observed": gsi_before,
                            "position": pos_before,
                            "params": probe_params,
                        },
                        ensure_ascii=False,
                        indent=2,
                    ),
                    encoding="utf-8",
                )
                probe_report = bridge.watch_probe(
                    remote_smb, remote_local, run_id, probe_params,
                    aux=args.ssh_host, config=AUX_CONFIG_LOCAL, timeout=16,
                    allow_training_bot=True,
                )
                shutil.copy2(remote_smb / f"run_{run_id}.json", out_dir / f"probe{kk}.json")
                verify_probe_receipt(probe_report, expected_shots=int(rspec["shots"]))

                time.sleep(0.16)
                snap = ImageGrab.grab()
                snap.crop((295, 970, 401, 1014)).save(out_dir / f"hud{kk}.png")
                snap.crop((1060, 490, 1500, 810)).save(out_dir / f"wall{kk}.png")
                snap.crop((1560, 1324, 1685, 1400)).save(out_dir / f"ammo{kk}.png")
                time.sleep(0.60)

                clip_expected -= int(rspec["shots"])
                gsi_after = read_aux_gsi_once(ssh_host=args.ssh_host)
                pos_after = bridge.get_pos()
                if int(gsi_after.get("clip", -1)) != clip_expected:
                    raise RuntimeError(f"发射后弹匣减量异常: actual={gsi_after}, expected_clip={clip_expected}")
                (out_dir / f"done{kk}.json").write_text(
                    json.dumps(
                        {
                            "id": run_id,
                            "end_unix_ns": time.time_ns(),
                            "observed": gsi_after,
                            "position": pos_after,
                            "clip": clip_expected,
                        },
                        ensure_ascii=False,
                        indent=2,
                    ),
                    encoding="utf-8",
                )
            cs2_sess.exec_robust([f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}"])
        finally:
            rec.wait(timeout=duration_s + 15)

        vids = list(out_dir.glob("*.mkv"))
        if rec.returncode != 0 or len(vids) != 1:
            raise RuntimeError(f"XenRecorder 录像异常: exit={rec.returncode}, files={len(vids)}")
        video_meta = {"file": vids[0].name, "sha256": sha256_hex(vids[0]), "exit_code": rec.returncode}
        (out_dir / "video.json").write_text(json.dumps(video_meta, indent=2), encoding="utf-8")

        analysis = analyze_cycle_video(out_dir, rounds_spec, interval_ms, weapon_raw)
        summary = {
            "label": run_tag,
            "weapon": weapon_raw,
            "tap_interval_ms": interval_ms,
            "hold_ms": hold_ms,
            "spec": spec,
            "video": video_meta,
            "rounds": analysis,
            "all_rounds_passed": all(r["pass_gate"] for r in analysis),
            "output_directory": str(out_dir),
        }
        (out_dir / "harness_summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
        return summary
    finally:
        shutil.rmtree(remote_smb, ignore_errors=True)
        try:
            cs2_sess.exec_robust(["sv_infinite_ammo 1"])
        except Exception:
            pass
        if not args.leave_worker_stopped and not restored:
            aux_ctl.start_worker(ssh_host=args.ssh_host)
            restored = True


def main() -> int:
    ap = argparse.ArgumentParser(description="双机有界 KMBOX 实机验证与 SIFT/HUD 审计正式入口")
    ap.add_argument("--ssh-host", default="xen-aux")
    ap.add_argument(
        "--output-root",
        type=Path,
        default=ROOT / "docs" / "evidence" / "XEN-AUTO-STOP-THRESHOLD-20261222-001" / "green3",
    )
    ap.add_argument("--leave-worker-stopped", action="store_true", help="连续执行多批时暂不重启辅机 Xen")
    sub = ap.add_subparsers(dest="subcmd", required=True)

    p_cp = sub.add_parser("counterpulse", help="运行 C++ auto_stop_counterpulse 有界实机验证（含双路径契约）")
    p_cp.add_argument("--label", default="")
    p_cp.add_argument("--executable", type=Path, default=COUNTERPULSE_EXE_DEFAULT)
    p_cp.add_argument("--allow-monitor-waiting", action="store_true")
    p_cp.add_argument("--baseline", choices=["stationary", "no_counter", "counter"], default="counter")
    p_cp.add_argument("--direction", choices=["A", "D"], default="D")
    p_cp.add_argument("--shots", type=int, default=4)
    p_cp.add_argument("--fire-delay-ms", type=int, default=0)
    p_cp.add_argument("--fire-interval-ms", type=int, default=300)
    p_cp.add_argument("--move-during-fire-delay", action="store_true")
    p_cp.add_argument("--move-ms", type=int, default=150)
    p_cp.add_argument("--counter-hold-ms", type=int, default=48)
    p_cp.add_argument("--counter-delay-ms", type=int, default=0)
    p_cp.add_argument("--shot-after-release-ms", type=int, default=18)
    p_cp.add_argument("--shot-hold-ms", type=int, default=25)

    p_cf = sub.add_parser("cycle-fire", help="运行多武器 cycle_fire 有界实机测录与 SIFT/HUD 闭环审计")
    p_cf.add_argument("--weapon", choices=sorted(WEAPON_DEFAULTS.keys()), required=True)
    p_cf.add_argument("--label", default="")
    p_cf.add_argument("--directions", default="D,A")
    p_cf.add_argument("--shots", type=int, default=4)
    p_cf.add_argument("--interval-ms", type=int, default=None)
    p_cf.add_argument("--hold-ms", type=int, default=None)
    p_cf.add_argument("--recovery-wait-ms", type=int, default=None)
    p_cf.add_argument("--move-ms", type=int, default=None)
    p_cf.add_argument("--cycle-move-ms", type=int, default=None)
    p_cf.add_argument("--counter-hold-ms", type=int, default=None)
    p_cf.add_argument("--shot-delay-ms", type=int, default=None)
    p_cf.add_argument("--first-counter-hold-ms", type=int, default=None)
    p_cf.add_argument("--first-shot-delay-ms", type=int, default=None)

    args = ap.parse_args()
    if args.subcmd == "counterpulse":
        res = run_counterpulse_mode(args)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0 if res.get("report_success") else 2
    if args.subcmd == "cycle-fire":
        res = run_cycle_fire_mode(args)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0 if res.get("all_rounds_passed") else 2
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
