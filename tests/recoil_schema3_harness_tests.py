#!/usr/bin/env python3
"""scripts/recoil_schema3_harness.py 视觉配准与逐发弹孔提取单元测试。"""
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

import unittest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

import recoil_schema3_harness as harness  # noqa: E402


def make_textured_wall(h: int = 1600, w: int = 2800, seed: int = 42) -> np.ndarray:
    rng = np.random.default_rng(seed)
    coarse = rng.integers(85, 165, size=(h // 8, w // 8), dtype=np.uint8)
    fine = rng.integers(-22, 23, size=(h, w), dtype=np.int16)
    base = cv2.resize(coarse, (w, h), interpolation=cv2.INTER_CUBIC).astype(np.int16) + fine
    base = np.clip(base, 30, 210).astype(np.uint8)
    # 模拟黄褐色石墙 (B < G < R, R-G <= 25 < 70 不会误触发红弹孔)
    b = np.clip(base.astype(np.int16) - 18, 10, 220).astype(np.uint8)
    g = base
    r = np.clip(base.astype(np.int16) + 14, 20, 235).astype(np.uint8)
    return cv2.merge([b, g, r])


class RecoilSchema3HarnessTests(unittest.TestCase):
    def test_register_pair_wall_shift_subpixel(self) -> None:
        canvas = make_textured_wall(1800, 3000, seed=7)
        ox, oy = 220, 180
        before = canvas[oy : oy + 1440, ox : ox + 2560].copy()
        # 相机向右移动 -> 墙面纹理向左移动 (-42, +28)
        after = canvas[oy - 28 : oy - 28 + 1440, ox + 42 : ox + 42 + 2560].copy()
        dx, dy, inliers = harness.register_pair_wall_shift(before, after)
        self.assertGreaterEqual(inliers, 40)
        self.assertAlmostEqual(dx, -42.0, delta=0.8)
        self.assertAlmostEqual(dy, 28.0, delta=0.8)

    def test_extract_spray_impacts_with_camera_pitch_and_same_spot_fading(self) -> None:
        canvas = make_textured_wall(2200, 3000, seed=19)
        ox, oy = 220, 520
        fps = 120.0
        shots = 6
        cycle_ms = 100
        # 模拟压枪后所有弹孔全落在同一世界墙面坐标附近，但每发红块持续 5 帧消退 + 相机微抖
        world_hits = [(1500 + (i % 3) * 3, 1240 - i * 4) for i in range(shots)]
        total_frames = 90
        frames: list[np.ndarray] = []
        times_ms: list[float] = []
        hit_frames = [2 + round(i * cycle_ms * fps / 1000.0) for i in range(shots)]

        for f in range(total_frames):
            cam_dy = int(round(min(180, f * 1.5)))  # 视角逐渐上抬 -> 取更上方 canvas
            view_y = oy - cam_dy
            frm_canvas = canvas.copy()
            for s_idx, hf in enumerate(hit_frames):
                if hf <= f < hf + 5:
                    wx, wy = world_hits[s_idx]
                    cv2.rectangle(frm_canvas, (wx - 11, wy - 11), (wx + 11, wy + 11), (10, 15, 245), -1)
            frm = frm_canvas[view_y : view_y + 1440, ox : ox + 2560].copy()
            frames.append(frm)
            times_ms.append(round(f * 1000.0 / fps, 3))

        impacts = harness.extract_spray_impacts_from_frames(frames, times_ms, expected_count=shots, min_cycle_ms=cycle_ms)
        self.assertEqual(len(impacts), shots)
        for s_idx, (_, bx, by) in enumerate(impacts):
            exp_x = world_hits[s_idx][0] - ox
            exp_y = world_hits[s_idx][1] - oy
            self.assertAlmostEqual(bx, exp_x, delta=1.5)
            self.assertAlmostEqual(by, exp_y, delta=1.5)

    def test_single_pass_calibration_step_extraction(self) -> None:
        canvas = make_textured_wall(1900, 3100, seed=101)
        ox, oy = 260, 220
        fps = 120.0
        vectors = [(80, 0), (-80, 0), (0, 80), (0, -80)]
        step_at_ms = [250, 650, 1050, 1450]
        first_step_frame = 36
        # H = [[-0.5, 0.0], [0.0, -0.5]]: +80 counts -> 纹理位移 -40 px (相机视口 +40 px)
        cam_x, cam_y = 0, 0
        step_frames = {
            first_step_frame + round(((ms - step_at_ms[0]) / 1000.0) * fps): vec
            for ms, vec in zip(step_at_ms, vectors)
        }
        frames: list[np.ndarray] = []
        for f in range(240):
            if f in step_frames:
                dx_c, dy_c = step_frames[f]
                cam_x += int(round(0.5 * dx_c))
                cam_y += int(round(0.5 * dy_c))
            vx = ox + cam_x
            vy = oy + cam_y
            frames.append(canvas[vy : vy + 1440, vx : vx + 2560].copy())

        detected_first = harness.locate_first_calibration_step_frame(frames, 10, 80)
        self.assertEqual(detected_first, first_step_frame)
        detected_all = harness.locate_calibration_step_frames(
            frames, 10, 230, expected_count=len(vectors), expected_gap_frames=48.0
        )
        self.assertEqual(detected_all, sorted(step_frames.keys()))
        samples = harness.extract_single_pass_calibration_samples(
            frames, fps, detected_first, step_at_ms, vectors, "cal_unit", step_frames=detected_all
        )
        H, residual = harness.schema3.fit(samples)
        self.assertLess(residual, 0.03)
        self.assertAlmostEqual(float(H[0, 0]), -0.5, delta=0.02)
        self.assertAlmostEqual(float(H[1, 1]), -0.5, delta=0.02)

    def test_calibration_flush_steps_ignored_by_peak_detector(self) -> None:
        canvas = make_textured_wall(1900, 3100, seed=202)
        ox, oy = 260, 220
        fps = 120.0
        vectors = list(harness.CALIBRATION_VECTORS)
        step_at_ms = [600 + i * 400 for i in range(len(vectors))]
        base_frame = 20
        # 包含前置冲洗步吐出历史锁存大跳变 (0, +60)（间距 60 帧 != 48 帧）与 8 步纯单轴对称标定
        events = {base_frame + 12: (0, 60), base_frame + 24: (0, -2)}
        expected_peaks = []
        for ms, vec in zip(step_at_ms, vectors):
            f_idx = base_frame + round((ms / 1000.0) * fps)
            events[f_idx] = vec
            expected_peaks.append(f_idx)
        cam_x, cam_y = 0, 0
        frames: list[np.ndarray] = []
        for f in range(expected_peaks[-1] + 24):
            if f in events:
                dx_c, dy_c = events[f]
                cam_x += int(round(0.5 * dx_c))
                cam_y += int(round(0.5 * dy_c))
            frames.append(canvas[oy + cam_y : oy + cam_y + 1440, ox + cam_x : ox + cam_x + 2560].copy())
        peaks = harness.locate_calibration_step_frames(
            frames, 10, len(frames) - 2, expected_count=len(vectors), expected_gap_frames=48.0
        )
        self.assertEqual(peaks, expected_peaks)
        samples = harness.extract_single_pass_calibration_samples(
            frames, fps, peaks[0], step_at_ms, vectors, "cal_flush", step_frames=peaks
        )
        H, residual = harness.schema3.fit(samples)
        self.assertLess(residual, 0.03)
        self.assertAlmostEqual(float(H[0, 0]), -0.5, delta=0.02)
        self.assertAlmostEqual(float(H[1, 1]), -0.5, delta=0.02)

    def test_extract_spray_impacts_not_bridged_by_inter_shot_spark(self) -> None:
        canvas = make_textured_wall(2000, 2800, seed=303)
        ox, oy = 120, 280
        fps = 120.0
        shots = 4
        cycle_ms = 100
        world_hits = [(1400 + i * 10, 1000 - i * 25) for i in range(shots)]
        hit_frames = [4 + i * 12 for i in range(shots)]
        frames: list[np.ndarray] = []
        times_ms: list[float] = []
        for f in range(60):
            frm_canvas = canvas.copy()
            for s_idx, hf in enumerate(hit_frames):
                if hf <= f < hf + 6:
                    wx, wy = world_hits[s_idx]
                    cv2.rectangle(frm_canvas, (wx - 10, wy - 10), (wx + 10, wy + 10), (10, 15, 245), -1)
            # 在第 2 发 (f=16..21) 与第 3 发 (f=28..33) 之间插入 1 帧大噪点火花 (f=24)
            if f == 24:
                cv2.rectangle(frm_canvas, (1405, 970), (1413, 978), (10, 15, 245), -1)
            frames.append(frm_canvas[oy : oy + 1440, ox : ox + 2560].copy())
            times_ms.append(round(f * 1000.0 / fps, 3))
        impacts = harness.extract_spray_impacts_from_frames(frames, times_ms, expected_count=shots, min_cycle_ms=cycle_ms)
        self.assertEqual(len(impacts), shots)


if __name__ == "__main__":
    unittest.main()
