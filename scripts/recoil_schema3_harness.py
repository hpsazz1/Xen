#!/usr/bin/env python3
"""阶段三（XEN-RECOIL-CAPTURE-SCHEMA3-20261222-001）双机真实 KMBOX 标定、全弹匣采集、候选生成与压枪复测正式入口。

严格遵循 docs/evidence/XEN-RECOIL-CAPTURE-SCHEMA3-20261222-001/SCHEMA.md 与 AGENTS.md：
1. 复用 cs2_practice_session.py / cs2_f8_bridge.py / auxiliary_worker_ctl.py / kmbox_net_client.ps1。
2. 零插值补枪：仅当真实录像与 5013 GSI 同时确认满弹匣（30/20 -> 0）且逐发弹孔真实检出时才生成测量 JSON。
3. 生成（generate）、独立复测对比（compare）、隔离/显式采用（adopt）与回滚（rollback）严格分离；
   finally 保证恢复训练场 sv_infinite_ammo 1 与辅机生产 Xen Worker 在线。
"""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys

try:
    import cv2
    import numpy as np
except ModuleNotFoundError:
    _py312 = Path(r"C:\Program Files\Python312\python.exe")
    if _py312.exists() and Path(sys.executable).resolve() != _py312.resolve() and not os.environ.get("XEN_PY312_REEXEC"):
        _env = dict(os.environ, XEN_PY312_REEXEC="1")
        raise SystemExit(subprocess.call([str(_py312), "-I", "-B", __file__, *sys.argv[1:]], env=_env))
    raise

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import re
import shutil
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import auto_stop_kmbox_harness as km_harness  # noqa: E402
import auxiliary_worker_ctl as aux_ctl  # noqa: E402
import cs2_f8_bridge as bridge  # noqa: E402
import cs2_practice_session as cs2_sess  # noqa: E402
import recoil_capture_schema3 as schema3  # noqa: E402
import recoil_scorecard as scorecard  # noqa: E402

RECORDER_EXE = km_harness.RECORDER_EXE
KMBOX_CLIENT_PS1 = km_harness.KMBOX_CLIENT_PS1
AUX_SMB_TEMP_ROOT = km_harness.AUX_SMB_TEMP_ROOT
AUX_LOCAL_TEMP_ROOT = km_harness.AUX_LOCAL_TEMP_ROOT
AUX_CONFIG_LOCAL = km_harness.AUX_CONFIG_LOCAL
STORE_TEST_EXE = ROOT / "build" / "nvidia" / "Release" / "recoil_store_tests.exe"
DEFAULT_PROFILES_DIR = ROOT / "cache" / "recoil" / "profiles"

SPRAY_POSE = (1181.0, 535.0, 71.648842, 3.5, 178.953552, 0.0)

WEAPON_SPECS: dict[str, dict[str, object]] = {
    "ak47": {"gsi": "weapon_ak47", "capacity": 30, "min_cycle_ms": 100, "duration_ms": 30 * 100 + 450},
    "m4a1_s": {"gsi": "weapon_m4a1_silencer", "capacity": 20, "min_cycle_ms": 100, "duration_ms": 20 * 100 + 450},
    "m4a4": {"gsi": "weapon_m4a1", "capacity": 30, "min_cycle_ms": 90, "duration_ms": 30 * 90 + 450},
    "famas": {"gsi": "weapon_famas", "capacity": 25, "min_cycle_ms": 90, "duration_ms": 25 * 90 + 450},
    "galil": {"gsi": "weapon_galilar", "capacity": 35, "min_cycle_ms": 95, "duration_ms": 35 * 95 + 450},
    "mp9": {"gsi": "weapon_mp9", "capacity": 30, "min_cycle_ms": 70, "duration_ms": 30 * 75 + 450, "auto_measure_cycle": True},
    "mac10": {"gsi": "weapon_mac10", "capacity": 30, "min_cycle_ms": 75, "duration_ms": 30 * 80 + 450, "auto_measure_cycle": True},
}

# 8 步纯单轴对称零总和序列：规避 KMBOX NET 固件同包斜向 (dx!=0, dy!=0) 时的 dy 锁存延迟，
# 同时保证 X^T X 满秩对角阵以精确求解 2x2 仿射响应矩阵并校验交叉轴正交性。
CALIBRATION_VECTORS: list[tuple[int, int]] = [
    (80, 0),
    (-80, 0),
    (0, 80),
    (0, -80),
    (120, 0),
    (-120, 0),
    (0, 60),
    (0, -60),
]

CALIBRATION_FLUSH_STEPS: list[tuple[int, int, int]] = [
    # (at_ms, dx, dy): 约 1 px 微幅纯 Y 冲洗步，用于唤醒会话并清空 KMBOX 历史 dy 锁存，低于 10 px 跳变检测门限
    (100, 0, 2),
    (200, 0, -2),
]

WALL_ROI = (120, 1080, 260, 2300)  # (y0, y1, x0, x1) in 2560x1440，避开顶部 HUD/雷达


def sha256_file(path: Path) -> str:
    return km_harness.sha256_hex(path)


def red_impact_mask(bgr_roi: np.ndarray) -> np.ndarray:
    """提取 CS2 sv_showimpacts 2 客户端纯红方块掩码，排除橙黄色枪口火光与石墙背景。"""
    b, g, r = cv2.split(bgr_roi)
    excess = cv2.subtract(r, cv2.max(g, b))
    return (
        cv2.inRange(r, 165, 255)
        & cv2.inRange(g, 0, 85)
        & cv2.inRange(b, 0, 85)
        & cv2.inRange(excess, 85, 255)
    )


def wall_sift_mask(shape_hw: tuple[int, int], red_mask: np.ndarray, roi_origin_xy: tuple[int, int]) -> np.ndarray:
    """生成仅保留纯净静止石墙纹理的 SIFT 掩码（屏蔽红方块、中心准星与底部枪模）。"""
    h, w = shape_hw
    ox, oy = roi_origin_xy
    mask = np.full((h, w), 255, dtype=np.uint8)
    # 屏蔽屏幕中心准星 (1280, 720) 周围 32x32 区域
    cx0 = max(0, 1280 - ox - 18)
    cx1 = min(w, 1280 - ox + 18)
    cy0 = max(0, 720 - oy - 18)
    cy1 = min(h, 720 - oy + 18)
    if cx0 < cx1 and cy0 < cy1:
        mask[cy0:cy1, cx0:cx1] = 0
    # 屏蔽底部可能伸入的枪口/手臂边缘 (screen y >= 940)
    gun_y = max(0, 940 - oy)
    if gun_y < h:
        mask[gun_y:, :] = 0
    if np.count_nonzero(red_mask) > 0:
        dil = cv2.dilate(red_mask, np.ones((13, 13), np.uint8))
        mask[dil > 0] = 0
    return mask


def register_pair_wall_shift(before_full: np.ndarray, after_full: np.ndarray) -> tuple[float, float, int]:
    """测量静止墙面纹理在画面上的像素位移 (dx, dy)，像素向右、向下为正。"""
    y0, y1, x0, x1 = 180, 900, 420, 2140
    g0 = cv2.cvtColor(before_full[y0:y1, x0:x1], cv2.COLOR_BGR2GRAY)
    g1 = cv2.cvtColor(after_full[y0:y1, x0:x1], cv2.COLOR_BGR2GRAY)
    m0 = wall_sift_mask(g0.shape, red_impact_mask(before_full[y0:y1, x0:x1]), (x0, y0))
    m1 = wall_sift_mask(g1.shape, red_impact_mask(after_full[y0:y1, x0:x1]), (x0, y0))
    sift = cv2.SIFT_create(nfeatures=3500, contrastThreshold=0.01, edgeThreshold=15)
    kp0, des0 = sift.detectAndCompute(g0, m0)
    kp1, des1 = sift.detectAndCompute(g1, m1)
    if des0 is None or des1 is None or len(kp0) < 20 or len(kp1) < 20:
        raise RuntimeError("墙面标定纹理特征不足")
    matches = cv2.BFMatcher().knnMatch(des0, des1, k=2)
    good = [m for pair in matches if len(pair) == 2 for m, n in [pair] if m.distance < 0.72 * n.distance]
    if len(good) < 16:
        raise RuntimeError(f"墙面标定匹配点不足: {len(good)}")
    p0 = np.float32([kp0[m.queryIdx].pt for m in good])
    p1 = np.float32([kp1[m.trainIdx].pt for m in good])
    H, inliers = cv2.findHomography(p0, p1, cv2.RANSAC, 2.5)
    if H is None or inliers is None or int(inliers.sum()) < 12:
        raise RuntimeError("墙面标定单应拟合失败")
    # 取视野中心基准点 (1280, 720) 在 ROI 内的纹理变换位移作为局部精确线性像素位移
    center_roi = np.float32([[[1280.0 - x0, 720.0 - y0]]])
    mapped = cv2.perspectiveTransform(center_roi, H).reshape(2)
    dx = float(mapped[0] - (1280.0 - x0))
    dy = float(mapped[1] - (720.0 - y0))
    return dx, dy, int(inliers.sum())


def compute_homography_to_base(
    sift: cv2.SIFT,
    kp_ref: list,
    des_ref: np.ndarray,
    gray_cur: np.ndarray,
    mask_cur: np.ndarray,
) -> tuple[np.ndarray | None, list, np.ndarray | None, int]:
    kp_cur, des_cur = sift.detectAndCompute(gray_cur, mask_cur)
    if des_cur is None or des_ref is None or len(kp_cur) < 12 or len(kp_ref) < 12:
        return None, kp_cur, des_cur, 0
    matches = cv2.BFMatcher().knnMatch(des_cur, des_ref, k=2)
    good = [m for pair in matches if len(pair) == 2 for m, n in [pair] if m.distance < 0.75 * n.distance]
    if len(good) < 10:
        return None, kp_cur, des_cur, 0
    src = np.float32([kp_cur[m.queryIdx].pt for m in good]).reshape(-1, 1, 2)
    dst = np.float32([kp_ref[m.trainIdx].pt for m in good]).reshape(-1, 1, 2)
    H, inliers = cv2.findHomography(src, dst, cv2.RANSAC, 3.0)
    if H is None or inliers is None or int(inliers.sum()) < 10:
        return None, kp_cur, des_cur, 0
    return H, kp_cur, des_cur, int(inliers.sum())


def extract_spray_impacts_from_frames(
    frames_bgr: list[np.ndarray],
    frame_times_ms: list[float],
    expected_count: int,
    min_cycle_ms: int,
) -> list[list[float]]:
    """从固定墙面连发帧序列中提取配准到基准墙面的逐发 [首见毫秒, x_px, y_px]，严禁插值补枪。"""
    if len(frames_bgr) != len(frame_times_ms) or len(frames_bgr) < expected_count * 3:
        raise ValueError("帧序列长度不足")

    y0, y1, x0, x1 = WALL_ROI
    sift = cv2.SIFT_create(nfeatures=2800, contrastThreshold=0.01, edgeThreshold=15)

    base_roi = frames_bgr[0][y0:y1, x0:x1]
    base_red = red_impact_mask(base_roi)
    if int(cv2.countNonZero(base_red)) > 25:
        raise RuntimeError("基准帧已含残留红色弹孔，拒绝污染测量")
    base_gray = cv2.cvtColor(base_roi, cv2.COLOR_BGR2GRAY)
    base_sift_mask = wall_sift_mask(base_gray.shape, base_red, (x0, y0))
    kp_base, des_base = sift.detectAndCompute(base_gray, base_sift_mask)
    if des_base is None or len(kp_base) < 25:
        raise RuntimeError("基准帧墙面 SIFT 特征不足")

    kp_anchor, des_anchor = kp_base, des_base
    H_anchor_to_base = np.eye(3, dtype=np.float64)

    close_kernel = np.ones((3, 3), np.uint8)
    # 阶段 A：在 sv_showimpacts_time=0.04 瞬态纯红方块模式下，先快速扫描全序列连通域并按射速聚簇
    # 每项: (frame_idx, time_ms, n_blobs, area, cx, cy, red_mask)
    raw_hits: list[tuple[int, float, int, int, float, float, np.ndarray]] = []
    for idx in range(1, len(frames_bgr)):
        roi = frames_bgr[idx][y0:y1, x0:x1]
        red = red_impact_mask(roi)
        if int(cv2.countNonZero(red)) < 32:
            continue
        merged = cv2.morphologyEx(red, cv2.MORPH_CLOSE, close_kernel)
        num_labels, _, stats, centroids = cv2.connectedComponentsWithStats(merged, connectivity=8)
        valid_blobs: list[tuple[int, float, float]] = []
        for lbl in range(1, num_labels):
            area = int(stats[lbl, cv2.CC_STAT_AREA])
            bw = int(stats[lbl, cv2.CC_STAT_WIDTH])
            bh = int(stats[lbl, cv2.CC_STAT_HEIGHT])
            cx_i = float(centroids[lbl][0])
            cy_i = float(centroids[lbl][1])
            scr_x, scr_y = cx_i + x0, cy_i + y0
            # 排除右下角持枪模型/枪口火光反射区域（screen x > 1420 且 y > 760）及非方形拉长噪点
            if scr_x > 1420.0 and scr_y > 760.0:
                continue
            aspect = (bw / bh) if bh > 0 else 99.0
            if 32 <= area <= 900 and 4 <= bw <= 42 and 4 <= bh <= 42 and 0.45 <= aspect <= 2.2:
                valid_blobs.append((area, cx_i, cy_i))
        if not valid_blobs:
            continue
        # 若同帧多连通域，优先选更贴近准星/已见弹孔中心区域的方形块，防止角落杂点抢占
        ref_cx = raw_hits[-1][4] if raw_hits else (1280.0 - x0)
        ref_cy = raw_hits[-1][5] if raw_hits else (720.0 - y0)
        valid_blobs.sort(key=lambda b: (math.hypot(b[1] - ref_cx, b[2] - ref_cy) > 160.0, -b[0]))
        area, cx, cy = valid_blobs[0]
        raw_hits.append((idx, float(frame_times_ms[idx]), len(valid_blobs), area, cx, cy, red))

    if not raw_hits:
        raise RuntimeError("录像中未检出任何新增红色弹孔")

    # 按首见上升沿聚簇：同一发瞬态红块寿命 <= 40ms，即使中途被枪口烟雾偶发遮挡 1-2 帧，
    # 距本簇首帧仍远小于 0.68 * min_cycle_ms；而下一发实弹恒 >= 0.80 * min_cycle_ms，
    # 因此仅以距簇首帧跨度切分可同时彻底消除“同发闪断劈裂”与“高射速 SMG 两发粘连”。
    burst_span_ms = min_cycle_ms * 0.68
    bursts: list[list[tuple[int, float, int, int, float, float, np.ndarray]]] = []
    for item in raw_hits:
        if not bursts or (item[1] - bursts[-1][0][1]) >= burst_span_ms:
            bursts.append([item])
        else:
            bursts[-1].append(item)

    # 阶段 B：仅对每个发弹簇中画面最清晰的一帧做 SIFT 墙面单应配准（减少 >10x 计算量）
    impacts: list[list[float]] = []
    for grp in bursts:
        first_t_ms = grp[0][1]
        # 优先单连通域且面积更大的帧，确保质心与墙面配准均最稳定
        best = max(grp, key=lambda it: (1 if it[2] == 1 else 0, it[3]))
        if best[3] < 32:
            continue
        f_idx, _, _, _, cx, cy, red = best
        roi = frames_bgr[f_idx][y0:y1, x0:x1]
        gray = cv2.cvtColor(roi, cv2.COLOR_BGR2GRAY)
        smask = wall_sift_mask(gray.shape, red, (x0, y0))

        H_cur_to_base, kp_cur, des_cur, inliers_base = compute_homography_to_base(
            sift, kp_base, des_base, gray, smask
        )
        if H_cur_to_base is None or inliers_base < 22:
            H_cur_to_anchor, kp_cur, des_cur, inliers_anc = compute_homography_to_base(
                sift, kp_anchor, des_anchor, gray, smask
            )
            if H_cur_to_anchor is None:
                raise RuntimeError(f"第 {f_idx} 帧 ({first_t_ms:.1f} ms) 墙面配准失败")
            H_cur_to_base = H_anchor_to_base @ H_cur_to_anchor
            if inliers_anc >= 40 and des_cur is not None:
                kp_anchor, des_anchor = kp_cur, des_cur
                H_anchor_to_base = H_cur_to_base
        elif inliers_base >= 55 and des_cur is not None:
            kp_anchor, des_anchor = kp_cur, des_cur
            H_anchor_to_base = H_cur_to_base

        pt = np.float32([[[cx, cy]]])
        mapped = cv2.perspectiveTransform(pt, H_cur_to_base).reshape(2)
        impacts.append([round(first_t_ms, 3), round(float(mapped[0] + x0), 4), round(float(mapped[1] + y0), 4)])

    if len(impacts) != expected_count:
        raise RuntimeError(f"检出弹孔数 {len(impacts)} 与满弹匣 {expected_count} 不一致，拒绝插补")
    times = np.array([row[0] for row in impacts], dtype=float)
    gaps = np.diff(times)
    if not np.all(np.abs(gaps - min_cycle_ms) < min_cycle_ms / 2.0):
        bad = [(int(i + 1), round(float(g), 2)) for i, g in enumerate(gaps) if abs(g - min_cycle_ms) >= min_cycle_ms / 2.0]
        raise RuntimeError(f"弹孔首见间隔超出半周期容差 (min_cycle={min_cycle_ms} ms): {bad}")
    return impacts


def decode_all_mkv_frames(mkv_path: Path) -> tuple[list[np.ndarray], float]:
    """顺序完整解码短时 MKV 录像，避免 OpenCV FFmpeg CAP_PROP_POS_FRAMES 非关键帧跳转失真。"""
    cap = cv2.VideoCapture(str(mkv_path))
    try:
        fps = float(cap.get(cv2.CAP_PROP_FPS) or 120.0)
        frames: list[np.ndarray] = []
        while True:
            ok, frm = cap.read()
            if not ok:
                break
            frames.append(frm)
        if not frames:
            raise RuntimeError(f"录像解码为空: {mkv_path}")
        return frames, fps
    finally:
        cap.release()


def load_mkv_window(mkv_path: Path, jsonl_path: Path, start_unix_ns: int, window_s: float) -> tuple[list[np.ndarray], list[float]]:
    sync_lines = [json.loads(ln) for ln in jsonl_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    mark = sync_lines[1]
    video_unix_offset = int(mark["render_begin_system_unix_ns"]) / 1e9 - float(mark["video_seconds"])

    all_frames, fps = decode_all_mkv_frames(mkv_path)
    rel_start_s = max(0.0, start_unix_ns / 1e9 - video_unix_offset - 0.16)
    lo_frame = max(0, min(len(all_frames) - 1, int(round(rel_start_s * fps))))
    if len(all_frames) - lo_frame < 30:
        raise RuntimeError(f"录像窗口可读帧数过少: {len(all_frames) - lo_frame} (total={len(all_frames)}, lo={lo_frame})")

    y0, y1, x0, x1 = WALL_ROI
    first_red_abs = -1
    for i in range(lo_frame, len(all_frames)):
        if int(cv2.countNonZero(red_impact_mask(all_frames[i][y0:y1, x0:x1]))) >= 45:
            first_red_abs = i
            break
    if first_red_abs < 2:
        raise RuntimeError(f"未在窗口内找到干净前置基准帧 (first_red_abs={first_red_abs}, lo={lo_frame}, total={len(all_frames)})")
    base_idx = first_red_abs - 2
    hi_frame = min(len(all_frames), first_red_abs + int(round((window_s + 0.55) * fps)))
    sliced = all_frames[base_idx:hi_frame]
    times_ms = [round(i * 1000.0 / fps, 3) for i in range(len(sliced))]
    return sliced, times_ms


def prepare_spray_pose(
    weapon_gsi: str,
    pose: tuple[float, float, float, float, float, float],
    ssh_host: str,
    impact_time_s: float = 0.04,
) -> dict:
    x, y, z, pitch, yaw, roll = pose
    slot = cs2_sess.weapon_slot(weapon_gsi)
    cs2_sess.exec_robust(["say .movement off"])
    time.sleep(0.15)
    cs2_sess.exec_robust(["setpos -880 -808 169.938", "setang 0 180 0", "slot1", "drop"])
    time.sleep(0.16)
    cs2_sess.exec_robust(["slot2", "drop"])
    time.sleep(0.16)
    cs2_sess.exec_robust([
        f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}",
        "sv_cheats 1",
        "sv_infinite_ammo 2",
        "weapon_accuracy_nospread 0",
        "sv_showimpacts 2",
        f"sv_showimpacts_time {impact_time_s:.3f}",
        "cl_showpos 0",
        f"give {weapon_gsi}",
    ])
    time.sleep(0.40)
    cs2_sess.exec_robust([slot, "r_cleardecals", f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}"])
    time.sleep(0.85)
    gsi = km_harness.read_aux_gsi_once(ssh_host=ssh_host)
    if gsi.get("raw") != weapon_gsi:
        raise RuntimeError(f"GSI 当前武器不匹配: expected={weapon_gsi}, actual={gsi}")
    return gsi


def stage_remote_kmbox_dir(tag: str) -> tuple[Path, str]:
    remote_name = "s3-" + re.sub(r"[^A-Za-z0-9_-]", "_", tag)
    remote_smb = AUX_SMB_TEMP_ROOT / remote_name
    remote_local = AUX_LOCAL_TEMP_ROOT + "\\" + remote_name
    remote_smb.mkdir(parents=True, exist_ok=False)
    ps1_text = KMBOX_CLIENT_PS1.read_text(encoding="utf-8-sig")
    (remote_smb / "kmbox_net_client.ps1").write_text(ps1_text, encoding="utf-8-sig", newline="\r\n")
    return remote_smb, remote_local


def locate_calibration_step_frames(
    frames: list[np.ndarray],
    search_lo: int,
    search_hi: int,
    expected_count: int,
    expected_gap_frames: float,
    min_shift_px: float = 10.0,
) -> list[int]:
    """在单趟标定录像中逐峰定位全部预期显著纹理阶跃帧索引，拒绝前置抖动或漏步错位。"""
    hi = min(len(frames) - 1, search_hi)
    lo = max(1, search_lo)
    patches = [
        cv2.cvtColor(frames[i][540:900, 960:1600], cv2.COLOR_BGR2GRAY).astype(np.float32)
        for i in range(lo - 1, hi + 1)
    ]
    win = cv2.createHanningWindow((patches[0].shape[1], patches[0].shape[0]), cv2.CV_32F)
    peaks: list[int] = []
    min_sep = max(6, int(round(expected_gap_frames * 0.45)))
    for offset in range(1, len(patches)):
        (sx, sy), resp = cv2.phaseCorrelate(patches[offset - 1], patches[offset], win)
        mag = math.hypot(sx, sy)
        if mag >= min_shift_px and resp >= 0.15:
            frame_idx = (lo - 1) + offset
            if not peaks or frame_idx - peaks[-1] >= min_sep:
                peaks.append(frame_idx)
    if len(peaks) < expected_count:
        raise RuntimeError(
            f"在帧区间 [{lo}, {hi}] 内检出标定阶跃峰数 {len(peaks)} 少于预期 {expected_count}: {peaks}"
        )
    tol = max(5.0, expected_gap_frames * 0.15)
    best_seq: list[int] | None = None
    best_err = float("inf")
    for start in range(0, len(peaks) - expected_count + 1):
        seq = peaks[start : start + expected_count]
        gaps = [seq[i] - seq[i - 1] for i in range(1, len(seq))]
        if all(abs(g - expected_gap_frames) <= tol for g in gaps):
            err = sum(abs(g - expected_gap_frames) for g in gaps)
            if err <= best_err:
                best_err = err
                best_seq = seq
    if best_seq is None:
        raise RuntimeError(
            f"标定阶跃峰未找到满足等间距(expected≈{expected_gap_frames:.1f}±{tol:.1f})的连续 {expected_count} 峰: peaks={peaks}"
        )
    return best_seq


def locate_first_calibration_step_frame(frames: list[np.ndarray], search_lo: int, search_hi: int) -> int:
    """在单趟无 setpos 标定录像中，定位首步 (+80, 0) 引发的首个显著中心纹理阶跃帧索引。"""
    hi = min(len(frames) - 1, search_hi)
    lo = max(1, search_lo)
    patches = [
        cv2.cvtColor(frames[i][540:900, 960:1600], cv2.COLOR_BGR2GRAY).astype(np.float32)
        for i in range(lo - 1, hi + 1)
    ]
    win = cv2.createHanningWindow((patches[0].shape[1], patches[0].shape[0]), cv2.CV_32F)
    for offset in range(1, len(patches)):
        (sx, sy), resp = cv2.phaseCorrelate(patches[offset - 1], patches[offset], win)
        if math.hypot(sx, sy) >= 10.0 and resp >= 0.15:
            return (lo - 1) + offset
    raise RuntimeError(f"未在帧区间 [{lo}, {hi}] 内定位到首步标定阶跃")


def extract_single_pass_calibration_samples(
    frames: list[np.ndarray],
    fps: float,
    first_step_frame: int,
    step_at_ms: list[int],
    vectors: list[tuple[int, int]],
    run_id: str,
    step_frames: list[int] | None = None,
) -> list[dict]:
    """按各步实测阶跃峰（或硬定时步进间隔）从前后静止平台中心帧对测量亚像素墙面纹理位移。"""
    if len(step_at_ms) != len(vectors):
        raise ValueError("标定时间点与向量数量不一致")
    if step_frames is not None and len(step_frames) != len(vectors):
        raise ValueError("实测阶跃帧与向量数量不一致")
    samples: list[dict] = []
    pre_offset = max(6, int(round(0.08 * fps)))
    post_offset = max(8, int(round(0.10 * fps)))
    for idx, (at_ms, (dx_c, dy_c)) in enumerate(zip(step_at_ms, vectors)):
        step_frame = (
            int(step_frames[idx])
            if step_frames is not None
            else first_step_frame + int(round(((at_ms - step_at_ms[0]) / 1000.0) * fps))
        )
        f_before = step_frame - pre_offset
        f_after = step_frame + post_offset
        if f_before < 0 or f_after >= len(frames):
            raise RuntimeError(
                f"标定步 {idx} 平台帧越界: step={step_frame}, before={f_before}, after={f_after}, total={len(frames)}"
            )
        pdx, pdy, _ = register_pair_wall_shift(frames[f_before], frames[f_after])
        samples.append({
            "counts": [int(dx_c), int(dy_c)],
            "pixel_delta": [round(pdx, 4), round(pdy, 4)],
            "acknowledged": True,
            "evidence_id": f"{run_id}#ev{idx + 1:02d}",
        })
    return samples


def run_wall_calibration(out_dir: Path, remote_smb: Path, remote_local: str, ssh_host: str) -> list[dict]:
    """单趟无 setpos 落地干扰执行 8 组正反两轴 KMBOX calibrate_move 并从顺序解码 120fps 录像拟合 H。"""
    cal_dir = out_dir / "calibration"
    cal_dir.mkdir(parents=True, exist_ok=False)
    x, y, z, pitch, yaw, roll = SPRAY_POSE
    cs2_sess.exec_robust([
        f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}",
        "cl_showpos 0",
        "r_cleardecals",
    ])
    time.sleep(0.95)
    km_harness.assert_training_scene_ready(allow_training_bot=True)
    time.sleep(0.25)

    step_gap_ms = 400
    first_at_ms = 600
    step_at_ms = [first_at_ms + i * step_gap_ms for i in range(len(CALIBRATION_VECTORS))]
    total_duration_ms = step_at_ms[-1] + 450
    ev_name = "cal_events_single_pass.json"
    cal_events = [
        {"at_ms": at_ms, "dx": dx_c, "dy": dy_c}
        for at_ms, dx_c, dy_c in CALIBRATION_FLUSH_STEPS
    ] + [
        {"at_ms": at_ms, "dx": dx_c, "dy": dy_c}
        for at_ms, (dx_c, dy_c) in zip(step_at_ms, CALIBRATION_VECTORS)
    ]
    (remote_smb / ev_name).write_text(
        json.dumps({"events": cal_events}),
        encoding="utf-8",
    )

    duration_s = 10
    rec = subprocess.Popen(
        [
            str(RECORDER_EXE), "--no-audio", "--fps", "120",
            "--duration", str(duration_s), "--aux-url", "none",
            "--output", str(cal_dir),
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    time.sleep(1.3)
    if rec.poll() is not None:
        raise RuntimeError("标定 XenRecorder 启动失败")

    run_id = f"cal_batch_{time.time_ns()}"
    t_before_ns = time.time_ns()
    try:
        probe_report = bridge.watch_probe(
            remote_smb,
            remote_local,
            run_id,
            [
                "-Mode", "calibrate_move",
                "-DurationMs", str(total_duration_ms),
                "-EventsJson", ev_name,
            ],
            aux=ssh_host,
            config=AUX_CONFIG_LOCAL,
            timeout=16,
            allow_training_bot=True,
        )
        t_after_ns = time.time_ns()
        shutil.copy2(remote_smb / f"run_{run_id}.json", cal_dir / "probe_cal_batch.json")
        km_harness.verify_probe_receipt(probe_report, expected_shots=0)
        moves = [c for c in probe_report["commands"] if c.get("kind") == "mouse_move" and c.get("ack_ok") is True]
        expected_moves = len(CALIBRATION_FLUSH_STEPS) + len(CALIBRATION_VECTORS)
        if len(moves) != expected_moves:
            raise RuntimeError(f"标定 mouse_move ACK 数量不符: expected={expected_moves}, actual={len(moves)}")
    finally:
        rec.wait(timeout=duration_s + 15)

    mkv = next(cal_dir.glob("*.mkv"))
    jsonl = next(cal_dir.glob("*.jsonl"))
    sync_lines = [json.loads(ln) for ln in jsonl.read_text(encoding="utf-8").splitlines() if ln.strip()]
    mark = sync_lines[1]
    video_unix_offset = int(mark["render_begin_system_unix_ns"]) / 1e9 - float(mark["video_seconds"])

    frames, fps = decode_all_mkv_frames(mkv)
    search_lo = max(2, int(round((t_before_ns / 1e9 - video_unix_offset - 0.05) * fps)))
    search_hi = min(len(frames) - 2, int(round((t_after_ns / 1e9 - video_unix_offset + 0.15) * fps)))
    step_frames = locate_calibration_step_frames(
        frames,
        search_lo,
        search_hi,
        expected_count=len(CALIBRATION_VECTORS),
        expected_gap_frames=(step_gap_ms / 1000.0) * fps,
    )
    first_step_frame = step_frames[0]
    samples = extract_single_pass_calibration_samples(
        frames, fps, first_step_frame, step_at_ms, CALIBRATION_VECTORS, run_id, step_frames=step_frames
    )

    H_resp, residual = schema3.fit(samples)
    (cal_dir / "calibration_summary.json").write_text(
        json.dumps(
            {
                "video_file": mkv.name,
                "video_sha256": sha256_file(mkv),
                "first_step_frame": first_step_frame,
                "step_frames": step_frames,
                "fps": fps,
                "pixel_response": H_resp.tolist(),
                "relative_residual": residual,
                "samples": samples,
            },
            ensure_ascii=False,
            indent=2,
        ),
        encoding="utf-8",
    )
    return samples


def start_aux_gsi_trace(ssh_host: str, listen_seconds: float, expected_map: str = "de_dust2") -> subprocess.Popen:
    """在辅机异步监听 5013 GSI 完整弹匣递减序列，消除换弹恢复导致的末尾采样竞态。"""
    ps = f"""
$ErrorActionPreference = 'Stop'
if (Get-Process -Name Xen -ErrorAction SilentlyContinue) {{ throw 'Xen 仍在运行，不能抢占 5013 端口' }}
$server = [Net.HttpListener]::new()
$server.Prefixes.Add('http://192.168.3.20:5013/')
$samples = [System.Collections.Generic.List[object]]::new()
try {{
    $server.Start()
    $until = [DateTime]::UtcNow.AddMilliseconds({int(round(listen_seconds * 1000))})
    while ([DateTime]::UtcNow -lt $until) {{
        $rem = [int][Math]::Max(50, ($until - [DateTime]::UtcNow).TotalMilliseconds)
        $next = $server.GetContextAsync()
        if (-not $next.Wait($rem)) {{ break }}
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
            $samples.Add([ordered]@{{
                raw = [string]$active[0].name
                clip = [int]$active[0].ammo_clip
            }})
        }}
    }}
    [ordered]@{{ samples = $samples }} | ConvertTo-Json -Compress -Depth 4
}} finally {{
    if ($server.IsListening) {{ $server.Stop() }}
    $server.Close()
}}
"""
    import base64
    encoded = base64.b64encode(ps.encode("utf-16le")).decode("ascii")
    return subprocess.Popen(
        [
            "ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", ssh_host,
            "powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded,
        ],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def finish_aux_gsi_trace(proc: subprocess.Popen, timeout_s: float = 12.0) -> list[dict]:
    out, err = proc.communicate(timeout=timeout_s)
    if proc.returncode != 0:
        raise RuntimeError(f"GSI 轨迹监听失败 (code={proc.returncode}): {err.strip() or out.strip()}")
    doc = json.loads(out.strip().splitlines()[-1])
    return list(doc.get("samples") or [])


def capture_single_magazine_run(
    run_dir: Path,
    weapon_key: str,
    remote_smb: Path,
    remote_local: str,
    ssh_host: str,
    probe_events_json: Path | None = None,
    *,
    max_attempts: int = 5,
    min_cycle_override_ms: int | None = None,
) -> dict:
    """采集单组独立 120fps 全弹匣录像并校验 GSI 满匣 -> 0 与全部弹孔提取；偶发检出异常时自动重拍（严禁插补）。"""
    spec = WEAPON_SPECS[weapon_key]
    weapon_gsi = str(spec["gsi"])
    capacity = int(spec["capacity"])
    min_cycle_ms = int(min_cycle_override_ms or spec["min_cycle_ms"])
    duration_ms = int(spec["duration_ms"])
    impact_time_s = 0.030 if min_cycle_ms <= 80 else min(0.04, max(0.025, round(min_cycle_ms * 0.00045, 3)))

    last_err: Exception | None = None
    for attempt in range(1, max(1, max_attempts) + 1):
        attempt_dir = run_dir if attempt == 1 else run_dir.with_name(f"{run_dir.name}_retry{attempt}")
        attempt_dir.mkdir(parents=True, exist_ok=False)
        try:
            gsi_before = prepare_spray_pose(weapon_gsi, SPRAY_POSE, ssh_host=ssh_host, impact_time_s=impact_time_s)
            if int(gsi_before.get("clip", -1)) != capacity:
                raise RuntimeError(f"开火前弹匣未满: expected={capacity}, actual={gsi_before}")

            remote_events_arg: list[str] = []
            if probe_events_json is not None:
                ev_remote_name = f"events_{attempt_dir.name}.json"
                shutil.copy2(probe_events_json, remote_smb / ev_remote_name)
                remote_events_arg = ["-EventsJson", ev_remote_name]

            rec_duration_s = max(9, int(math.ceil(duration_ms / 1000.0 + 5.5)))
            rec = subprocess.Popen(
                [
                    str(RECORDER_EXE), "--no-audio", "--fps", "120",
                    "--duration", str(rec_duration_s), "--aux-url", "none",
                    "--output", str(attempt_dir),
                ],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                creationflags=subprocess.CREATE_NO_WINDOW,
            )
            time.sleep(1.3)
            if rec.poll() is not None:
                raise RuntimeError("连发采集 XenRecorder 启动失败")

            gsi_proc = start_aux_gsi_trace(ssh_host, listen_seconds=duration_ms / 1000.0 + 3.2)
            time.sleep(0.25)
            try:
                km_harness.assert_training_scene_ready(allow_training_bot=True)
                run_id = f"spray_{weapon_key}_{attempt_dir.name}_{time.time_ns()}"
                start_unix_ns = time.time_ns()
                probe_report = bridge.watch_probe(
                    remote_smb,
                    remote_local,
                    run_id,
                    [
                        "-Mode", "spray",
                        "-DurationMs", str(duration_ms),
                        *remote_events_arg,
                    ],
                    aux=ssh_host,
                    config=AUX_CONFIG_LOCAL,
                    timeout=16,
                    allow_training_bot=True,
                )
                shutil.copy2(remote_smb / f"run_{run_id}.json", attempt_dir / "probe_receipt.json")
                km_harness.verify_probe_receipt(probe_report, expected_shots=1)
                gsi_samples = finish_aux_gsi_trace(gsi_proc)
                weapon_clips = [int(s["clip"]) for s in gsi_samples if s.get("raw") == weapon_gsi]
                if not weapon_clips or min(weapon_clips) != 0:
                    raise RuntimeError(f"连发期间 GSI 未观测到弹匣打空归零: before={gsi_before}, trace={gsi_samples}")
                gsi_after = {"raw": weapon_gsi, "min_clip": min(weapon_clips), "trace_clips": weapon_clips}
            finally:
                if gsi_proc.poll() is None:
                    gsi_proc.kill()
                rec.wait(timeout=rec_duration_s + 15)

            mkv = next(attempt_dir.glob("*.mkv"))
            jsonl = next(attempt_dir.glob("*.jsonl"))
            v_sha = sha256_file(mkv)
            frames, times_ms = load_mkv_window(mkv, jsonl, start_unix_ns, window_s=duration_ms / 1000.0 + 0.35)
            impacts = extract_spray_impacts_from_frames(
                frames, times_ms, expected_count=capacity, min_cycle_ms=min_cycle_ms
            )
            meta = {
                "run_id": run_id,
                "weapon_id": weapon_gsi,
                "compensated": probe_events_json is not None,
                "attempt": attempt,
                "gsi_before": gsi_before,
                "gsi_after": gsi_after,
                "video_file": mkv.name,
                "video_sha256": v_sha,
                "impacts_count": len(impacts),
                "impacts": impacts,
            }
            (attempt_dir / "extracted_run.json").write_text(
                json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8"
            )
            # 立即删除大体积原始 MKV 释放磁盘（已保存哈希与逐发坐标）
            mkv.unlink(missing_ok=True)
            return {"video_sha256": v_sha, "impacts": impacts}
        except Exception as exc:
            last_err = exc
            for mkv in attempt_dir.glob("*.mkv"):
                mkv.unlink(missing_ok=True)
            if attempt >= max_attempts:
                raise
            time.sleep(0.5)
    raise RuntimeError(f"连发采集失败: {last_err}")


def export_incumbent_probe(profiles_dir: Path, weapon_gsi: str, out_probe: Path) -> tuple[Path, dict] | None:
    """将现役 active.json 中的当前武器曲线导出为 probe.json，供同场同标定 A/B 复测。"""
    index_path = profiles_dir / "active.json"
    if not index_path.exists():
        return None
    index = json.loads(index_path.read_text(encoding="utf-8-sig"))
    row = (index.get("active") or {}).get(weapon_gsi)
    if not row or not row.get("file"):
        return None
    prof_path = profiles_dir / row["file"]
    if not prof_path.exists():
        return None
    prof = json.loads(prof_path.read_text(encoding="utf-8-sig"))
    events = prof.get("events") or []
    if not events:
        return None
    probe = {"events": [{"at_ms": float(t), "dx": float(x), "dy": float(y)} for t, x, y in events]}
    out_probe.write_text(json.dumps(probe, ensure_ascii=False, indent=2), encoding="utf-8")
    return prof_path, prof


def render_weapon_comparison_plot(
    out_png: Path,
    weapon_label: str,
    baseline_runs: list[dict],
    cand_runs: list[dict],
    incumbent_runs: list[dict] | None = None,
) -> None:
    """用 OpenCV 绘制无压枪 / 现役 / ILC 新候选的墙面弹孔散点对比图。"""
    panels = [("No-Recoil Baseline", baseline_runs, (80, 80, 230))]
    if incumbent_runs:
        panels.append(("Incumbent Active", incumbent_runs, (40, 175, 240)))
    panels.append(("ILC+PCHIP Candidate", cand_runs, (60, 210, 80)))

    pw, ph = 420, 420
    canvas = np.full((ph + 50, pw * len(panels), 3), 24, dtype=np.uint8)
    for idx, (title, runs, color) in enumerate(panels):
        x0 = idx * pw
        cx, cy = x0 + pw // 2, 50 + ph // 2 + 40
        cv2.rectangle(canvas, (x0 + 4, 46), (x0 + pw - 4, ph + 46), (60, 60, 60), 1)
        cv2.line(canvas, (cx - 12, cy), (cx + 12, cy), (180, 180, 180), 1)
        cv2.line(canvas, (cx, cy - 12), (cx, cy + 12), (180, 180, 180), 1)
        scale = 0.75
        summary = scorecard.summarize_runs(runs)
        for run in runs:
            pts = np.asarray(run["impacts"], dtype=float)[:, 1:]
            off = pts - pts[0]
            for s_idx, (ox, oy) in enumerate(off):
                px = int(round(cx + ox * scale))
                py = int(round(cy + oy * scale))
                if x0 + 6 <= px < x0 + pw - 6 and 48 <= py < ph + 44:
                    c = (0, 255, 255) if s_idx < 10 else color
                    cv2.circle(canvas, (px, py), 3 if s_idx < 10 else 2, c, -1)
        cv2.putText(canvas, f"{weapon_label} | {title}", (x0 + 12, 22),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.50, (240, 240, 240), 1, cv2.LINE_AA)
        cv2.putText(
            canvas,
            f"RMS10={summary['rms_1_10_px']:.1f}  Full={summary['rms_full_px']:.1f}  P50={summary['median_radial_px']:.1f}",
            (x0 + 12, 40),
            cv2.FONT_HERSHEY_SIMPLEX, 0.42, (200, 230, 200), 1, cv2.LINE_AA,
        )
    cv2.imwrite(str(out_png), canvas)


def fingerprint_for_pose(pose: tuple[float, float, float, float, float, float], sensitivity: float) -> str:
    x, y, z, pitch, yaw, _ = pose
    return (
        f"cs2-loopback|map=de_dust2_3806280725|pose={x:.1f},{y:.1f},{z:.3f},{pitch:.2f},{yaw:.3f}"
        f"|res=2560x1440@120fps|sens={sensitivity:.4f}|input=kmbox_net"
    )


def verify_isolated_adopt_and_rollback(
    cand_dir: Path,
    profiles_dir: Path,
    work_dir: Path,
) -> dict:
    """在活动曲线库的隔离副本上完整执行 adopt -> C++ Loader 校验 -> rollback 往返。"""
    iso_store = work_dir / "isolated_profiles_store"
    shutil.copytree(profiles_dir, iso_store)
    _, rep = schema3.read(cand_dir / "report.json")
    confirm = rep["confirmation_sha256"]
    active_before = (iso_store / "active.json").read_bytes()
    adopt_res = schema3.adopt(cand_dir, iso_store, confirm)
    adopted_file = iso_store / adopt_res["file"]

    cpp_validated = False
    if STORE_TEST_EXE.exists():
        proc = subprocess.run(
            [str(STORE_TEST_EXE), "--validate-confirmed-file", str(adopted_file)],
            capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"C++ recoil_store_tests 拒绝已确认曲线: {proc.stdout} {proc.stderr}")
        cpp_validated = True

    rb_res = schema3.rollback(cand_dir, iso_store)
    active_after_obj = json.loads((iso_store / "active.json").read_text(encoding="utf-8"))
    before_obj = json.loads(active_before.decode("utf-8"))
    gsi = rep["weapon_id"]
    if active_after_obj["active"][gsi]["file"] != before_obj["active"][gsi]["file"]:
        raise RuntimeError("rollback 未能恢复原活动曲线文件名")
    return {
        "confirmation_sha256": confirm,
        "adopted_file": adopt_res["file"],
        "previous_file": adopt_res["previous"],
        "cpp_loader_validated": cpp_validated,
        "rollback_restored_file": rb_res["file"],
    }


def run_full_pipeline(args: argparse.Namespace) -> dict:
    weapons = [w.strip().lower() for w in args.weapons.split(",") if w.strip()]
    for w in weapons:
        if w not in WEAPON_SPECS:
            raise ValueError(f"不支持的武器键: {w}")

    lead_candidates = [int(x.strip()) for x in args.sweep_lead.split(",") if x.strip()] if args.sweep_lead else []
    km_harness.assert_training_scene_ready(allow_training_bot=True)
    tag = args.label or ("schema3-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ"))
    batch_dir = (args.output_root / tag).resolve()
    batch_dir.mkdir(parents=True, exist_ok=False)

    remote_smb, remote_local = stage_remote_kmbox_dir(tag)
    aux_ctl.graceful_stop_worker(ssh_host=args.ssh_host)
    restored = False
    try:
        cs2_sess.exec_robust([f"sensitivity {args.sensitivity}"])
        time.sleep(0.2)
        calibration_samples = run_wall_calibration(batch_dir, remote_smb, remote_local, ssh_host=args.ssh_host)
        env_fp = fingerprint_for_pose(SPRAY_POSE, args.sensitivity)

        weapons_summary: dict[str, dict] = {}
        for w in weapons:
            spec = WEAPON_SPECS[w]
            w_gsi = str(spec["gsi"])
            w_dir = batch_dir / w
            w_dir.mkdir(parents=True, exist_ok=False)

            fit_runs = []
            for r_idx in range(args.fit_runs):
                r_data = capture_single_magazine_run(
                    w_dir / f"fit_{r_idx:02d}",
                    w,
                    remote_smb,
                    remote_local,
                    ssh_host=args.ssh_host,
                    probe_events_json=None,
                )
                fit_runs.append(r_data)

            measured_cycle_ms = None
            if spec.get("auto_measure_cycle"):
                all_gaps = []
                for r in fit_runs:
                    ts = np.asarray(r["impacts"], dtype=float)[:, 0]
                    all_gaps.extend(np.diff(ts).tolist())
                measured_cycle_ms = int(round(float(np.median(all_gaps))))

            meas_doc: dict[str, object] = {
                "weapon_id": w_gsi,
                "sensitivity": args.sensitivity,
                "environment_fingerprint": env_fp,
                "calibration": calibration_samples,
                "runs": fit_runs,
            }
            if measured_cycle_ms is not None:
                meas_doc["measured_cycle_ms"] = measured_cycle_ms
            meas_path = w_dir / "measurement_fit.json"
            meas_path.write_text(json.dumps(meas_doc, ensure_ascii=False, indent=2), encoding="utf-8")

            # 可选：同场现役曲线基线 A/B 复测
            incumbent_runs = None
            incumbent_prof = None
            if args.benchmark_incumbent:
                inc_probe = w_dir / "incumbent_probe.json"
                inc_exported = export_incumbent_probe(args.profiles_directory, w_gsi, inc_probe)
                if inc_exported is not None:
                    _, incumbent_prof = inc_exported
                    incumbent_runs = []
                    for i_idx in range(args.incumbent_runs):
                        inc_data = capture_single_magazine_run(
                            w_dir / f"incumbent_{i_idx:02d}",
                            w,
                            remote_smb,
                            remote_local,
                            ssh_host=args.ssh_host,
                            probe_events_json=inc_probe,
                            min_cycle_override_ms=measured_cycle_ms,
                        )
                        incumbent_runs.append(inc_data)
                    (w_dir / "measurement_incumbent.json").write_text(
                        json.dumps({
                            "weapon_id": w_gsi,
                            "sensitivity": args.sensitivity,
                            "environment_fingerprint": env_fp,
                            "runs": incumbent_runs,
                        }, ensure_ascii=False, indent=2),
                        encoding="utf-8",
                    )

            # 可选：第 2 发相位 lead_ms 自动扫频选优（按前 10 发核心 RMS 择优）
            chosen_lead_ms = int(args.lead_ms)
            lead_sweep_results = []
            if lead_candidates:
                best_lead = lead_candidates[0]
                best_core = float("inf")
                for lm in lead_candidates:
                    sw_cand = w_dir / f"lead_sweep_{lm}"
                    schema3.generate(
                        meas_path, sw_cand, profiles=args.profiles_directory,
                        lead_ms=lm, substep_ms=args.substep_ms,
                    )
                    sw_runs = []
                    for s_idx in range(args.sweep_runs):
                        sw_runs.append(capture_single_magazine_run(
                            w_dir / f"lead_{lm}_{s_idx:02d}",
                            w, remote_smb, remote_local, ssh_host=args.ssh_host,
                            probe_events_json=sw_cand / "probe.json",
                            min_cycle_override_ms=measured_cycle_ms,
                        ))
                    sw_sum = scorecard.summarize_runs(sw_runs)
                    lead_sweep_results.append({"lead_ms": lm, **sw_sum})
                    if sw_sum["rms_1_10_px"] < best_core:
                        best_core = sw_sum["rms_1_10_px"]
                        best_lead = lm
                chosen_lead_ms = best_lead

            cand_dir = w_dir / "candidate_r0"
            gen_report = schema3.generate(
                meas_path, cand_dir, profiles=args.profiles_directory,
                lead_ms=chosen_lead_ms, substep_ms=args.substep_ms,
            )

            # ILC 阻尼闭环残差迭代（0..ilc_rounds）
            ilc_trace = []
            cur_cand_dir = cand_dir
            cur_report = gen_report
            for ilc_r in range(1, args.ilc_rounds + 1):
                res_runs = []
                for rr_idx in range(args.ilc_runs):
                    res_runs.append(capture_single_magazine_run(
                        w_dir / f"ilc{ilc_r}_res_{rr_idx:02d}",
                        w, remote_smb, remote_local, ssh_host=args.ssh_host,
                        probe_events_json=cur_cand_dir / "probe.json",
                        min_cycle_override_ms=measured_cycle_ms,
                    ))
                res_doc = {
                    "weapon_id": w_gsi,
                    "sensitivity": args.sensitivity,
                    "environment_fingerprint": env_fp,
                    "candidate_sha256": cur_report["candidate_sha256"],
                    "runs": res_runs,
                }
                res_path = w_dir / f"measurement_ilc{ilc_r}.json"
                res_path.write_text(json.dumps(res_doc, ensure_ascii=False, indent=2), encoding="utf-8")
                next_cand_dir = w_dir / f"candidate_ilc{ilc_r}"
                cur_report = schema3.ilc_update(
                    cur_cand_dir, res_path, next_cand_dir,
                    gamma=args.ilc_gamma,
                    core_deadzone_px=args.ilc_core_deadzone_px,
                    tail_deadzone_px=args.ilc_tail_deadzone_px,
                )
                ilc_trace.append({
                    "round": ilc_r,
                    "residual_metrics": scorecard.summarize_runs(res_runs),
                    "updated_shot_count": cur_report["ilc"]["updated_shot_count"],
                    "candidate_sha256": cur_report["candidate_sha256"],
                })
                cur_cand_dir = next_cand_dir

            # 独立盲测验收
            trial_runs = []
            for t_idx in range(args.trial_runs):
                t_data = capture_single_magazine_run(
                    w_dir / f"trial_{t_idx:02d}",
                    w,
                    remote_smb,
                    remote_local,
                    ssh_host=args.ssh_host,
                    probe_events_json=cur_cand_dir / "probe.json",
                    min_cycle_override_ms=measured_cycle_ms,
                )
                trial_runs.append(t_data)

            holdout_doc = {
                "weapon_id": w_gsi,
                "sensitivity": args.sensitivity,
                "environment_fingerprint": env_fp,
                "candidate_sha256": cur_report["candidate_sha256"],
                "runs": trial_runs,
            }
            holdout_path = w_dir / "measurement_holdout.json"
            holdout_path.write_text(json.dumps(holdout_doc, ensure_ascii=False, indent=2), encoding="utf-8")

            cmp_summary = schema3.compare(holdout_path, cur_cand_dir)
            cand_profile = json.loads((cur_cand_dir / "candidate.json").read_text(encoding="utf-8-sig"))
            card = scorecard.evaluate_candidate(
                cand_profile, cur_report, trial_runs,
                incumbent_runs=incumbent_runs, incumbent_profile=incumbent_prof,
            )
            (cur_cand_dir / "scorecard.json").write_text(
                json.dumps(card, ensure_ascii=False, indent=2), encoding="utf-8"
            )
            render_weapon_comparison_plot(
                w_dir / f"{w}_comparison.png", w.upper(), fit_runs, trial_runs, incumbent_runs
            )

            iso_verify = None
            if args.verify_isolated_adopt:
                iso_verify = verify_isolated_adopt_and_rollback(
                    cur_cand_dir, args.profiles_directory, w_dir / "adopt_rollback_check"
                )

            weapons_summary[w] = {
                "weapon_id": w_gsi,
                "min_cycle_ms": cur_report["min_cycle_ms"],
                "lead_ms": chosen_lead_ms,
                "substep_ms": int(args.substep_ms),
                "revision": cur_report["baseline"]["revision"] if cur_report.get("baseline") else 1,
                "candidate_sha256": cur_report["candidate_sha256"],
                "confirmation_sha256": cur_report["confirmation_sha256"],
                "calibration_relative_residual": cur_report["relative_residual"],
                "lead_sweep": lead_sweep_results,
                "ilc_trace": ilc_trace,
                "comparison": cmp_summary,
                "scorecard": card,
                "isolated_adopt_rollback": iso_verify,
                "candidate_directory": str(cur_cand_dir),
                "comparison_plot": str(w_dir / f"{w}_comparison.png"),
            }

        summary = {
            "label": tag,
            "environment_fingerprint": env_fp,
            "sensitivity": args.sensitivity,
            "calibration_samples": len(calibration_samples),
            "weapons": weapons_summary,
            "output_directory": str(batch_dir),
        }
        (batch_dir / "schema3_harness_summary.json").write_text(
            json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8"
        )
        if not args.leave_worker_stopped:
            aux_ctl.start_worker(ssh_host=args.ssh_host)
            restored = True
            summary["worker_restored"] = True
        return summary
    finally:
        shutil.rmtree(remote_smb, ignore_errors=True)
        try:
            x, y, z, pitch, yaw, roll = km_harness.AF_POSE
            cs2_sess.exec_robust([
                "sv_infinite_ammo 1",
                "sv_showimpacts_time 1.5",
                "cl_showpos 1",
                f"setpos {x} {y} {z}; setang {pitch} {yaw} {roll}",
            ])
        except Exception:
            pass
        if not args.leave_worker_stopped and not restored:
            aux_ctl.start_worker(ssh_host=args.ssh_host)


def main() -> int:
    ap = argparse.ArgumentParser(description="全弹匣 ILC 闭环采集、PCHIP 重采样与压枪黄金评分卡正式入口")
    ap.add_argument("--ssh-host", default="xen-aux")
    ap.add_argument("--weapons", default="ak47", help="逗号分隔武器列表: ak47,m4a1_s,m4a4,famas,galil,mp9,mac10")
    ap.add_argument("--fit-runs", type=int, default=3)
    ap.add_argument("--trial-runs", type=int, default=2)
    ap.add_argument("--sensitivity", type=float, default=1.4)
    ap.add_argument("--substep-ms", type=int, default=0, help="PCHIP 连续重采样步长毫秒数(如 10; 0=单发整数)")
    ap.add_argument("--lead-ms", type=int, default=0, help="固定第2发提前量毫秒数")
    ap.add_argument("--sweep-lead", default="", help="逗号分隔相位扫频列表，如 0,10,20")
    ap.add_argument("--sweep-runs", type=int, default=1)
    ap.add_argument("--ilc-rounds", type=int, default=0, help="ILC 闭环残差迭代轮数(0=仅开环)")
    ap.add_argument("--ilc-runs", type=int, default=3)
    ap.add_argument("--ilc-gamma", type=float, default=0.60)
    ap.add_argument("--ilc-core-deadzone-px", type=float, default=4.5)
    ap.add_argument("--ilc-tail-deadzone-px", type=float, default=7.5)
    ap.add_argument("--benchmark-incumbent", action="store_true", help="同场同标定复测现役 active.json 曲线作 A/B 对照")
    ap.add_argument("--incumbent-runs", type=int, default=2)
    ap.add_argument("--profiles-directory", type=Path, default=DEFAULT_PROFILES_DIR)
    ap.add_argument(
        "--output-root",
        type=Path,
        default=ROOT / "temp" / "XEN-RECOIL-FLYWHEEL-20261229",
    )
    ap.add_argument("--label", default="")
    ap.add_argument("--verify-isolated-adopt", action="store_true")
    ap.add_argument("--leave-worker-stopped", action="store_true")
    args = ap.parse_args()
    res = run_full_pipeline(args)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
