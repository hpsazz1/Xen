#!/usr/bin/env python3
"""Xen 黄金难例离线回归评分卡（Detector ONNX 双契约 + 全模块离线回归 + 基线门禁）。

支持：
1. ONNX 黄金难例集评测：自动识别 [1, 4+C, A]（需 NMS，如 YOLOv11n）与
   END_TO_END [1, N, 6]（无 NMS，如 YOLO26n），输出 Precision / Recall / mAP50 /
   头框召回 / 133 硬负 @0.25/@0.45/@0.55 误报率 / 幻影头框计数 / 推理耗时 P50 & P95；
2. 全模块离线回归：串联 build/nvidia 核心 CTest（Detector/Aim/Trigger/Recoil/
   Radar/GrenadeAlignment/Runtime）与 Python 管线自测；
3. 基线自动门禁（--baseline）：对比核心指标 Delta，输出 PASS / REGRESSION 与
   结构化 JSON + Markdown 评分卡。
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
from pathlib import Path
import subprocess
import sys
import time
from typing import Any

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_DATASET_DIR = ROOT / "cache" / "model-training-20261229" / "dataset-v8-clean"
DEFAULT_BUILD_DIR = ROOT / "build" / "nvidia"

CLASS_NAMES = {
    0: "CT-body",
    1: "CT-head",
    2: "T-body",
    3: "T-head",
}
HEAD_CLASS_IDS = {1, 3}
BODY_CLASS_IDS = {0, 2}

DEFAULT_MODULE_CTEST_REGEX = (
    r"^(detector_tests|aim_tests|trigger_tests|recoil_tests|"
    r"radar_tests|grenade_alignment_tests|runtime_aim_frame_tests|"
    r"video_visibility_tests)$"
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, int(round((len(ordered) - 1) * p))))
    return float(ordered[idx])


def box_iou_matrix(boxes_a: np.ndarray, boxes_b: np.ndarray) -> np.ndarray:
    """Compute pairwise IoU between [M, 4] and [N, 4] xyxy arrays."""
    if len(boxes_a) == 0 or len(boxes_b) == 0:
        return np.zeros((len(boxes_a), len(boxes_b)), dtype=np.float32)
    xa1 = np.maximum(boxes_a[:, None, 0], boxes_b[None, :, 0])
    ya1 = np.maximum(boxes_a[:, None, 1], boxes_b[None, :, 1])
    xa2 = np.minimum(boxes_a[:, None, 2], boxes_b[None, :, 2])
    ya2 = np.minimum(boxes_a[:, None, 3], boxes_b[None, :, 3])
    inter = np.maximum(0.0, xa2 - xa1) * np.maximum(0.0, ya2 - ya1)
    area_a = np.maximum(0.0, boxes_a[:, 2] - boxes_a[:, 0]) * np.maximum(
        0.0, boxes_a[:, 3] - boxes_a[:, 1]
    )
    area_b = np.maximum(0.0, boxes_b[:, 2] - boxes_b[:, 0]) * np.maximum(
        0.0, boxes_b[:, 3] - boxes_b[:, 1]
    )
    union = area_a[:, None] + area_b[None, :] - inter
    return np.where(union > 1e-9, inter / union, 0.0).astype(np.float32)


def nms_classwise(
    boxes: np.ndarray,
    scores: np.ndarray,
    class_ids: np.ndarray,
    iou_threshold: float = 0.45,
    top_k: int = 300,
) -> list[dict[str, Any]]:
    """Per-class greedy NMS returning sorted detections."""
    kept: list[tuple[float, int, float, float, float, float]] = []
    for cls in np.unique(class_ids):
        mask = class_ids == cls
        cls_boxes = boxes[mask]
        cls_scores = scores[mask]
        order = np.argsort(-cls_scores)
        while len(order) > 0:
            i = int(order[0])
            b = cls_boxes[i]
            kept.append((float(cls_scores[i]), int(cls), float(b[0]), float(b[1]), float(b[2]), float(b[3])))
            if len(order) == 1:
                break
            rest = order[1:]
            ious = box_iou_matrix(cls_boxes[i : i + 1], cls_boxes[rest])[0]
            order = rest[ious <= iou_threshold]
    kept.sort(key=lambda x: -x[0])
    kept = kept[:top_k]
    return [
        {
            "x1": x1,
            "y1": y1,
            "x2": x2,
            "y2": y2,
            "conf": conf,
            "cls": cls,
        }
        for conf, cls, x1, y1, x2, y2 in kept
    ]


def _parse_bool_meta(val: str | None) -> bool | None:
    if val is None:
        return None
    norm = val.strip().lower()
    if norm in {"true", "1"}:
        return True
    if norm in {"false", "0"}:
        return False
    return None


def _args_meta_has_true_nms(args_val: str | None) -> bool:
    if not args_val:
        return False
    import re
    return bool(re.search(r"""['"]nms['"]\s*:\s*(True|true|1)\b""", args_val))


def _count_names_meta(names_val: str | None) -> int:
    if not names_val:
        return 0
    import ast
    try:
        parsed = ast.literal_eval(names_val)
        if isinstance(parsed, (dict, list, tuple)):
            return len(parsed)
    except Exception:
        pass
    return 0


def inspect_onnx_contract_metadata(
    meta_map: dict[str, str] | None,
    output_shape: list[int] | tuple[int, ...],
) -> dict[str, Any]:
    """对齐 C++ Detector::Impl::load 的 ONNX metadata 输出契约校验。"""
    meta = meta_map or {}
    e2e = _parse_bool_meta(meta.get("end2end"))
    nms_direct = _parse_bool_meta(meta.get("nms"))
    graph_nms = bool(nms_direct is True or _args_meta_has_true_nms(meta.get("args")))
    class_count = _count_names_meta(meta.get("names"))
    shape = [int(x) for x in output_shape]

    if len(shape) != 3 or shape[0] != 1:
        return {
            "end2end": e2e,
            "graph_nms": graph_nms,
            "declared_classes": class_count,
            "resolved_format": "INVALID",
            "contract_variant": "INVALID",
            "cpp_detector_compatible": False,
        }

    rows, cols = shape[1], shape[2]
    if e2e is True:
        compat = cols == 6
        return {
            "end2end": e2e,
            "graph_nms": graph_nms,
            "declared_classes": class_count,
            "resolved_format": "END_TO_END" if compat else "INVALID",
            "contract_variant": "END_TO_END_NATIVE" if compat else "INVALID",
            "cpp_detector_compatible": compat,
        }
    if graph_nms and cols == 6:
        return {
            "end2end": e2e,
            "graph_nms": True,
            "declared_classes": class_count,
            "resolved_format": "END_TO_END",
            "contract_variant": "END_TO_END_GRAPH_NMS",
            "cpp_detector_compatible": True,
        }
    if cols == 6:
        # C++ Detector 在无 end2end/nms 元数据时对 6 列失败关闭；若 end2end=False 且声明多类别，同样禁止误作单类 objectness
        single_cls_obj = (e2e is False) and (class_count <= 1)
        return {
            "end2end": e2e,
            "graph_nms": graph_nms,
            "declared_classes": class_count,
            "resolved_format": "ANCHOR_FIRST_OBJECTNESS" if single_cls_obj else "AMBIGUOUS_6COL",
            "contract_variant": "ANCHOR_FIRST_OBJECTNESS" if single_cls_obj else "AMBIGUOUS_6COL",
            "cpp_detector_compatible": single_cls_obj,
        }
    if rows < cols and rows >= 5:
        return {
            "end2end": e2e,
            "graph_nms": graph_nms,
            "declared_classes": class_count,
            "resolved_format": "CHANNEL_FIRST",
            "contract_variant": "CHANNEL_FIRST",
            "cpp_detector_compatible": True,
        }
    if rows > cols and cols >= 6:
        return {
            "end2end": e2e,
            "graph_nms": graph_nms,
            "declared_classes": class_count,
            "resolved_format": "ANCHOR_FIRST_OBJECTNESS",
            "contract_variant": "ANCHOR_FIRST_OBJECTNESS",
            "cpp_detector_compatible": True,
        }
    return {
        "end2end": e2e,
        "graph_nms": graph_nms,
        "declared_classes": class_count,
        "resolved_format": "INVALID",
        "contract_variant": "INVALID",
        "cpp_detector_compatible": False,
    }


def decode_onnx_output(
    raw_output: np.ndarray,
    conf_threshold: float = 0.001,
    nms_threshold: float = 0.45,
    top_k: int = 300,
    forced_format: str | None = None,
) -> tuple[str, list[dict[str, Any]]]:
    """Decode either END_TO_END [1, N, 6] or CHANNEL_FIRST [1, 4+C, A] output."""
    arr = np.asarray(raw_output, dtype=np.float32)
    if arr.ndim != 3 or arr.shape[0] != 1:
        raise ValueError(f"不支持的 ONNX 输出维度: {arr.shape}")

    is_e2e = (
        forced_format == "END_TO_END"
        if forced_format is not None
        else (arr.shape[2] == 6 and arr.shape[1] <= 1000)
    )
    # END_TO_END: [1, N, 6] -> (x1, y1, x2, y2, score, class_id)
    if is_e2e:
        if arr.shape[2] != 6:
            raise ValueError(f"END_TO_END 输出列数必须为 6，实际: {arr.shape}")
        rows = arr[0]
        scores = rows[:, 4]
        valid = np.isfinite(scores) & (scores >= conf_threshold)
        rows = rows[valid]
        dets: list[dict[str, Any]] = []
        for r in rows:
            x1, y1, x2, y2, conf, cls = [float(v) for v in r]
            if not (math.isfinite(x1) and math.isfinite(y1) and math.isfinite(x2) and math.isfinite(y2)):
                continue
            if x2 <= x1 or y2 <= y1:
                continue
            dets.append(
                {
                    "x1": x1,
                    "y1": y1,
                    "x2": x2,
                    "y2": y2,
                    "conf": conf,
                    "cls": int(round(cls)),
                }
            )
        dets.sort(key=lambda d: -d["conf"])
        return "END_TO_END", dets[:top_k]

    # CHANNEL_FIRST: [1, 4+C, A]
    if arr.shape[1] < 5:
        raise ValueError(f"无法识别的 CHANNEL_FIRST 形状: {arr.shape}")
    pred = arr[0].T  # [A, 4+C]
    cls_scores = pred[:, 4:]
    cls_ids = np.argmax(cls_scores, axis=1)
    scores = cls_scores[np.arange(len(pred)), cls_ids]
    valid = np.isfinite(scores) & (scores >= conf_threshold)
    if not np.any(valid):
        return "CHANNEL_FIRST", []
    pred = pred[valid]
    scores = scores[valid]
    cls_ids = cls_ids[valid]
    cx, cy, w, h = pred[:, 0], pred[:, 1], pred[:, 2], pred[:, 3]
    boxes = np.stack([cx - w * 0.5, cy - h * 0.5, cx + w * 0.5, cy + h * 0.5], axis=1)
    good = (boxes[:, 2] > boxes[:, 0]) & (boxes[:, 3] > boxes[:, 1])
    boxes, scores, cls_ids = boxes[good], scores[good], cls_ids[good]
    if len(boxes) == 0:
        return "CHANNEL_FIRST", []
    return "CHANNEL_FIRST", nms_classwise(boxes, scores, cls_ids, nms_threshold, top_k)


def letterbox_preprocess(
    bgr: np.ndarray, input_w: int, input_h: int
) -> tuple[np.ndarray, float, float, float]:
    """Standard YOLO letterbox matching Xen Detector::preprocess."""
    import cv2

    h, w = bgr.shape[:2]
    scale = min(input_w / w, input_h / h)
    new_w = int(round(w * scale))
    new_h = int(round(h * scale))
    pad_w = (input_w - new_w) / 2.0
    pad_h = (input_h - new_h) / 2.0
    if (w, h) != (new_w, new_h):
        resized = cv2.resize(bgr, (new_w, new_h), interpolation=cv2.INTER_LINEAR)
    else:
        resized = bgr
    top = int(round(pad_h - 0.1))
    bottom = int(round(pad_h + 0.1))
    left = int(round(pad_w - 0.1))
    right = int(round(pad_w + 0.1))
    padded = cv2.copyMakeBorder(
        resized, top, bottom, left, right, cv2.BORDER_CONSTANT, value=(114, 114, 114)
    )
    rgb = cv2.cvtColor(padded, cv2.COLOR_BGR2RGB)
    tensor = np.ascontiguousarray(rgb.transpose(2, 0, 1), dtype=np.float32) * (1.0 / 255.0)
    return tensor[None, ...], scale, float(left), float(top)


def restore_boxes(
    dets: list[dict[str, Any]],
    scale: float,
    pad_x: float,
    pad_y: float,
    img_w: int,
    img_h: int,
) -> list[dict[str, Any]]:
    out = []
    for d in dets:
        x1 = max(0.0, min(float(img_w), (d["x1"] - pad_x) / scale))
        y1 = max(0.0, min(float(img_h), (d["y1"] - pad_y) / scale))
        x2 = max(0.0, min(float(img_w), (d["x2"] - pad_x) / scale))
        y2 = max(0.0, min(float(img_h), (d["y2"] - pad_y) / scale))
        if x2 > x1 and y2 > y1:
            out.append({"x1": x1, "y1": y1, "x2": x2, "y2": y2, "conf": d["conf"], "cls": d["cls"]})
    return out


def is_giant_phantom_head(det: dict[str, Any], img_w: int, img_h: int) -> bool:
    if det["cls"] not in HEAD_CLASS_IDS:
        return False
    w = det["x2"] - det["x1"]
    h = det["y2"] - det["y1"]
    return (
        w > 0.45 * img_w
        or h > 0.45 * img_h
        or (w * h) > 0.20 * (img_w * img_h)
    )


def load_yolo_labels(label_path: Path, img_w: int, img_h: int) -> list[dict[str, Any]]:
    if not label_path.exists():
        return []
    gts = []
    for line in label_path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.strip().split()
        if len(parts) < 5:
            continue
        cls = int(float(parts[0]))
        cx, cy, w, h = [float(x) for x in parts[1:5]]
        x1 = (cx - w * 0.5) * img_w
        y1 = (cy - h * 0.5) * img_h
        x2 = (cx + w * 0.5) * img_w
        y2 = (cy + h * 0.5) * img_h
        if x2 > x1 and y2 > y1:
            gts.append({"x1": x1, "y1": y1, "x2": x2, "y2": y2, "cls": cls})
    return gts


def compute_ap(recalls: np.ndarray, precisions: np.ndarray) -> float:
    if len(recalls) == 0 or len(precisions) == 0:
        return 0.0
    end_rec = float(recalls[-1]) + 1e-6
    mrec = np.concatenate(([0.0], recalls, [end_rec]))
    mpre = np.concatenate(([1.0], precisions, [0.0]))
    mpre = np.flip(np.maximum.accumulate(np.flip(mpre)))
    x = np.linspace(0.0, 1.0, 101)
    return float(np.trapezoid(np.interp(x, mrec, mpre), x))


def compute_detection_metrics(
    all_preds: list[tuple[str, list[dict[str, Any]]]],
    all_gts: dict[str, list[dict[str, Any]]],
    iou_thresh: float = 0.50,
    op_conf: float = 0.45,
) -> dict[str, Any]:
    """Compute mAP50, per-class AP50, operational P/R/F1, and head recall."""
    gt_by_cls: dict[int, dict[str, np.ndarray]] = {c: {} for c in CLASS_NAMES}
    gt_counts: dict[int, int] = {c: 0 for c in CLASS_NAMES}
    for img_id, gts in all_gts.items():
        for c in CLASS_NAMES:
            c_boxes = np.array(
                [[g["x1"], g["y1"], g["x2"], g["y2"]] for g in gts if g["cls"] == c],
                dtype=np.float32,
            )
            if len(c_boxes) > 0:
                gt_by_cls[c][img_id] = c_boxes
                gt_counts[c] += len(c_boxes)

    per_class_ap50: dict[str, float] = {}
    for c, name in CLASS_NAMES.items():
        preds_c: list[tuple[float, str, list[float]]] = []
        for img_id, dets in all_preds:
            for d in dets:
                if d["cls"] == c:
                    preds_c.append((d["conf"], img_id, [d["x1"], d["y1"], d["x2"], d["y2"]]))
        preds_c.sort(key=lambda x: -x[0])
        n_gt = gt_counts[c]
        if n_gt == 0:
            per_class_ap50[name] = 0.0
            continue
        matched: dict[str, np.ndarray] = {
            img_id: np.zeros(len(boxes), dtype=bool) for img_id, boxes in gt_by_cls[c].items()
        }
        tp = np.zeros(len(preds_c), dtype=np.float32)
        fp = np.zeros(len(preds_c), dtype=np.float32)
        for idx, (_conf, img_id, box) in enumerate(preds_c):
            gt_boxes = gt_by_cls[c].get(img_id)
            if gt_boxes is None or len(gt_boxes) == 0:
                fp[idx] = 1.0
                continue
            ious = box_iou_matrix(np.array([box], dtype=np.float32), gt_boxes)[0]
            best_j = int(np.argmax(ious))
            if ious[best_j] >= iou_thresh and not matched[img_id][best_j]:
                matched[img_id][best_j] = True
                tp[idx] = 1.0
            else:
                fp[idx] = 1.0
        tp_cum = np.cumsum(tp)
        fp_cum = np.cumsum(fp)
        rec = tp_cum / max(1, n_gt)
        prec = tp_cum / np.maximum(tp_cum + fp_cum, 1e-9)
        per_class_ap50[name] = round(compute_ap(rec, prec), 4)

    # Operational metrics at op_conf (all classes, head-only, small heads, head-only images)
    def eval_at_conf(
        conf_min: float,
        class_filter: set[int] | None = None,
        image_filter: set[str] | None = None,
    ) -> dict[str, Any]:
        tp_sum = 0
        fp_sum = 0
        gt_sum = 0
        matched_images = 0
        for img_id, dets in all_preds:
            if image_filter is not None and img_id not in image_filter:
                continue
            matched_images += 1
            gts = [
                g for g in all_gts.get(img_id, [])
                if class_filter is None or g["cls"] in class_filter
            ]
            preds = [
                d for d in dets
                if d["conf"] >= conf_min and (class_filter is None or d["cls"] in class_filter)
            ]
            preds.sort(key=lambda d: -d["conf"])
            gt_sum += len(gts)
            used = [False] * len(gts)
            for p in preds:
                best_iou = 0.0
                best_idx = -1
                p_box = np.array([[p["x1"], p["y1"], p["x2"], p["y2"]]], dtype=np.float32)
                for gi, g in enumerate(gts):
                    if used[gi] or g["cls"] != p["cls"]:
                        continue
                    g_box = np.array([[g["x1"], g["y1"], g["x2"], g["y2"]]], dtype=np.float32)
                    iou = float(box_iou_matrix(p_box, g_box)[0, 0])
                    if iou > best_iou:
                        best_iou = iou
                        best_idx = gi
                if best_idx >= 0 and best_iou >= iou_thresh:
                    used[best_idx] = True
                    tp_sum += 1
                else:
                    fp_sum += 1
        prec = tp_sum / max(1, tp_sum + fp_sum)
        rec = tp_sum / max(1, gt_sum)
        f1 = (2 * prec * rec) / max(1e-9, prec + rec)
        res: dict[str, Any] = {
            "precision": round(prec, 4),
            "recall": round(rec, 4),
            "f1": round(f1, 4),
            "tp": tp_sum,
            "fp": fp_sum,
            "gt": gt_sum,
        }
        if image_filter is not None:
            res["images"] = matched_images
        return res

    def eval_small_head_at_conf(conf_min: float, max_side_px: float = 28.0) -> dict[str, Any]:
        """Match against all head GTs first so normal/large-head TPs are never counted as small-head FPs."""
        tp_sum = 0
        fp_sum = 0
        gt_sum = 0
        for img_id, dets in all_preds:
            head_gts = [g for g in all_gts.get(img_id, []) if g["cls"] in HEAD_CLASS_IDS]
            head_preds = [d for d in dets if d["conf"] >= conf_min and d["cls"] in HEAD_CLASS_IDS]
            head_preds.sort(key=lambda d: -d["conf"])
            gt_sum += sum(1 for g in head_gts if max(g["x2"] - g["x1"], g["y2"] - g["y1"]) <= max_side_px)
            used = [False] * len(head_gts)
            for p in head_preds:
                best_iou = 0.0
                best_idx = -1
                p_box = np.array([[p["x1"], p["y1"], p["x2"], p["y2"]]], dtype=np.float32)
                for gi, g in enumerate(head_gts):
                    if used[gi] or g["cls"] != p["cls"]:
                        continue
                    g_box = np.array([[g["x1"], g["y1"], g["x2"], g["y2"]]], dtype=np.float32)
                    iou = float(box_iou_matrix(p_box, g_box)[0, 0])
                    if iou > best_iou:
                        best_iou = iou
                        best_idx = gi
                if best_idx >= 0 and best_iou >= iou_thresh:
                    used[best_idx] = True
                    g_hit = head_gts[best_idx]
                    if max(g_hit["x2"] - g_hit["x1"], g_hit["y2"] - g_hit["y1"]) <= max_side_px:
                        tp_sum += 1
                elif max(p["x2"] - p["x1"], p["y2"] - p["y1"]) <= max_side_px:
                    fp_sum += 1
        prec = tp_sum / max(1, tp_sum + fp_sum)
        rec = tp_sum / max(1, gt_sum)
        f1 = (2 * prec * rec) / max(1e-9, prec + rec)
        return {
            "precision": round(prec, 4),
            "recall": round(rec, 4),
            "f1": round(f1, 4),
            "tp": tp_sum,
            "fp": fp_sum,
            "gt": gt_sum,
        }

    head_only_ids = {
        img_id
        for img_id, gts in all_gts.items()
        if gts and all(g["cls"] in HEAD_CLASS_IDS for g in gts)
    }

    valid_aps = [v for k, v in per_class_ap50.items() if gt_counts[[c for c, n in CLASS_NAMES.items() if n == k][0]] > 0]
    return {
        "mAP50": round(float(np.mean(valid_aps)) if valid_aps else 0.0, 4),
        "per_class_ap50": per_class_ap50,
        "at_conf_025": eval_at_conf(0.25),
        "at_conf_045": eval_at_conf(op_conf),
        "head_at_conf_045": eval_at_conf(op_conf, HEAD_CLASS_IDS),
        "small_head_le28px_at_045": eval_small_head_at_conf(op_conf, 28.0),
        "head_only_at_045": eval_at_conf(op_conf, HEAD_CLASS_IDS, head_only_ids),
    }


def resolve_subset_dirs(subset_dir: Path, split: str = "test") -> tuple[Path, Path]:
    """Support <dir>/images/<split>, <dir>/images, or flat <dir> layouts."""
    if (subset_dir / "images" / split).is_dir():
        return subset_dir / "images" / split, subset_dir / "labels" / split
    if (subset_dir / "images").is_dir():
        return subset_dir / "images", subset_dir / "labels"
    return subset_dir, subset_dir


def evaluate_onnx_on_golden_set(
    onnx_path: Path,
    dataset_dir: Path,
    split: str = "test",
    max_images: int = 0,
    images_dir_override: Path | None = None,
    labels_dir_override: Path | None = None,
) -> dict[str, Any]:
    import cv2
    import onnxruntime as ort

    if images_dir_override is not None:
        images_dir = images_dir_override
        labels_dir = labels_dir_override if labels_dir_override is not None else images_dir_override
    else:
        images_dir, labels_dir = resolve_subset_dirs(dataset_dir, split=split)
    if not images_dir.exists():
        raise FileNotFoundError(f"黄金评测图像目录不存在: {images_dir}")

    image_files = sorted(
        p for p in images_dir.iterdir()
        if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp", ".webp"}
    )
    if max_images > 0:
        image_files = image_files[:max_images]

    sess_opts = ort.SessionOptions()
    sess_opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    providers = [p for p in ["CUDAExecutionProvider", "CPUExecutionProvider"] if p in ort.get_available_providers()]
    session = ort.InferenceSession(str(onnx_path), sess_options=sess_opts, providers=providers)
    inp = session.get_inputs()[0]
    in_name = inp.name
    in_h = int(inp.shape[2]) if isinstance(inp.shape[2], int) else 320
    in_w = int(inp.shape[3]) if isinstance(inp.shape[3], int) else 320
    out_name = session.get_outputs()[0].name
    custom_meta = dict(session.get_modelmeta().custom_metadata_map or {})

    # Warmup
    dummy = np.zeros((1, 3, in_h, in_w), dtype=np.float32)
    raw_warmup = None
    for _ in range(5):
        raw_warmup = session.run([out_name], {in_name: dummy})[0]
    meta_contract = inspect_onnx_contract_metadata(
        custom_meta, [int(x) for x in raw_warmup.shape] if raw_warmup is not None else []
    )
    forced_fmt = (
        meta_contract["resolved_format"]
        if meta_contract["resolved_format"] in {"END_TO_END", "CHANNEL_FIRST"}
        else None
    )

    all_preds: list[tuple[str, list[dict[str, Any]]]] = []
    all_gts: dict[str, list[dict[str, Any]]] = {}
    hard_neg_ids: list[str] = []
    pos_ids: list[str] = []
    output_contract = "UNKNOWN"
    output_shape: list[int] = []
    infer_ms_list: list[float] = []
    post_ms_list: list[float] = []
    giant_phantom_heads_at_025 = 0

    for img_path in image_files:
        bgr = cv2.imread(str(img_path), cv2.IMREAD_COLOR)
        if bgr is None:
            continue
        img_h, img_w = bgr.shape[:2]
        img_id = img_path.stem
        gts = load_yolo_labels(labels_dir / f"{img_id}.txt", img_w, img_h)
        all_gts[img_id] = gts
        if gts:
            pos_ids.append(img_id)
        else:
            hard_neg_ids.append(img_id)

        tensor, scale, pad_x, pad_y = letterbox_preprocess(bgr, in_w, in_h)
        t0 = time.perf_counter()
        raw = session.run([out_name], {in_name: tensor})[0]
        t1 = time.perf_counter()
        if not output_shape:
            output_shape = [int(x) for x in raw.shape]
        contract, dets = decode_onnx_output(
            raw, conf_threshold=0.001, nms_threshold=0.45, top_k=300, forced_format=forced_fmt
        )
        dets = restore_boxes(dets, scale, pad_x, pad_y, img_w, img_h)
        t2 = time.perf_counter()

        output_contract = contract
        infer_ms_list.append((t1 - t0) * 1000.0)
        post_ms_list.append((t2 - t1) * 1000.0)
        all_preds.append((img_id, dets))
        for d in dets:
            if d["conf"] >= 0.25 and is_giant_phantom_head(d, img_w, img_h):
                giant_phantom_heads_at_025 += 1

    pred_map = dict(all_preds)

    def hard_neg_stats(conf_th: float) -> dict[str, Any]:
        fp_imgs = 0
        fp_boxes = 0
        for img_id in hard_neg_ids:
            boxes = [d for d in pred_map.get(img_id, []) if d["conf"] >= conf_th]
            if boxes:
                fp_imgs += 1
                fp_boxes += len(boxes)
        total_hn = len(hard_neg_ids)
        return {
            "hard_neg_images": total_hn,
            "fp_images": fp_imgs,
            "fp_rate_pct": round((fp_imgs / total_hn * 100.0) if total_hn else 0.0, 2),
            "total_fp_boxes": fp_boxes,
        }

    det_metrics = compute_detection_metrics(all_preds, all_gts, iou_thresh=0.50, op_conf=0.45)
    return {
        "model_path": str(onnx_path),
        "model_name": onnx_path.name,
        "model_sha256": sha256_file(onnx_path),
        "model_bytes": onnx_path.stat().st_size,
        "ort_providers": session.get_providers(),
        "input_shape": [1, 3, in_h, in_w],
        "output_shape": output_shape,
        "output_contract": output_contract,
        "contract_variant": meta_contract["contract_variant"],
        "cpp_detector_compatible": meta_contract["cpp_detector_compatible"],
        "dataset_dir": str(dataset_dir),
        "split": split,
        "total_images": len(all_preds),
        "positive_images": len(pos_ids),
        "hard_negative_images": len(hard_neg_ids),
        "metrics": det_metrics,
        "hard_negatives": {
            "at_025": hard_neg_stats(0.25),
            "at_045": hard_neg_stats(0.45),
            "at_055": hard_neg_stats(0.55),
            "giant_phantom_heads_at_025": giant_phantom_heads_at_025,
        },
        "ort_latency_ms": {
            "inference_p50": round(percentile(infer_ms_list, 0.50), 3),
            "inference_p95": round(percentile(infer_ms_list, 0.95), 3),
            "postprocess_p50": round(percentile(post_ms_list, 0.50), 3),
            "postprocess_p95": round(percentile(post_ms_list, 0.95), 3),
        },
    }


def run_module_regression_suite(
    build_dir: Path,
    ctest_regex: str = DEFAULT_MODULE_CTEST_REGEX,
) -> dict[str, Any]:
    """Run core C++ CTest modules and Python pipeline unit tests."""
    results: dict[str, Any] = {"ctest": {}, "python": {}, "all_passed": True}

    if build_dir.exists():
        cmd = [
            "ctest",
            "--test-dir",
            str(build_dir),
            "-C",
            "Release",
            "-R",
            ctest_regex,
            "--output-on-failure",
        ]
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        elapsed = round(time.perf_counter() - t0, 2)
        results["ctest"] = {
            "command": " ".join(cmd),
            "returncode": proc.returncode,
            "elapsed_sec": elapsed,
            "passed": proc.returncode == 0,
            "summary_tail": [ln for ln in proc.stdout.splitlines() if ln.strip()][-6:],
        }
        if proc.returncode != 0:
            results["all_passed"] = False
    else:
        results["ctest"] = {"skipped": True, "reason": f"build dir missing: {build_dir}"}

    py_checks = [
        ("fit_human_aim_profile", [sys.executable, "-I", "-B", str(ROOT / "scripts" / "fit_human_aim_profile.py"), "--self-test"]),
        ("post_match_pipeline_tests", [sys.executable, "-I", "-B", "-m", "unittest", "discover", "-s", str(ROOT / "tests"), "-p", "post_match_pipeline_tests.py"]),
        ("test_golden_regression_scorecard", [sys.executable, "-I", "-B", "-m", "unittest", "discover", "-s", str(ROOT / "tests"), "-p", "test_golden_regression_scorecard.py"]),
    ]
    for name, cmd in py_checks:
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        elapsed = round(time.perf_counter() - t0, 2)
        ok = proc.returncode == 0
        results["python"][name] = {
            "returncode": proc.returncode,
            "elapsed_sec": elapsed,
            "passed": ok,
        }
        if not ok:
            results["all_passed"] = False

    return results


def compare_against_baseline(
    current: dict[str, Any],
    baseline: dict[str, Any],
    max_map50_drop: float = 0.005,
    max_head_recall_drop: float = 0.015,
    max_hn045_increase_pp: float = 0.80,
) -> dict[str, Any]:
    """Gate current scorecard against a recorded baseline."""
    cur_d = current.get("detector") or {}
    base_d = baseline.get("detector") or {}
    checks: list[dict[str, Any]] = []
    verdict = "PASS"

    if cur_d and base_d:
        cur_map = float(cur_d["metrics"]["mAP50"])
        base_map = float(base_d["metrics"]["mAP50"])
        delta_map = round(cur_map - base_map, 4)
        ok_map = delta_map >= -max_map50_drop
        checks.append({
            "metric": "mAP50",
            "baseline": base_map,
            "current": cur_map,
            "delta": delta_map,
            "threshold": f">= -{max_map50_drop}",
            "passed": ok_map,
        })

        cur_hr = float(cur_d["metrics"]["head_at_conf_045"]["recall"])
        base_hr = float(base_d["metrics"]["head_at_conf_045"]["recall"])
        delta_hr = round(cur_hr - base_hr, 4)
        ok_hr = delta_hr >= -max_head_recall_drop
        checks.append({
            "metric": "head_recall@0.45",
            "baseline": base_hr,
            "current": cur_hr,
            "delta": delta_hr,
            "threshold": f">= -{max_head_recall_drop}",
            "passed": ok_hr,
        })

        cur_hn = float(cur_d["hard_negatives"]["at_045"]["fp_rate_pct"])
        base_hn = float(base_d["hard_negatives"]["at_045"]["fp_rate_pct"])
        delta_hn = round(cur_hn - base_hn, 2)
        ok_hn = delta_hn <= max_hn045_increase_pp
        checks.append({
            "metric": "hard_neg_fp_rate@0.45 (%)",
            "baseline": base_hn,
            "current": cur_hn,
            "delta": delta_hn,
            "threshold": f"<= +{max_hn045_increase_pp}pp",
            "passed": ok_hn,
        })

        cur_ph = int(cur_d["hard_negatives"]["giant_phantom_heads_at_025"])
        ok_ph = cur_ph == 0
        checks.append({
            "metric": "giant_phantom_heads@0.25",
            "baseline": int(base_d["hard_negatives"]["giant_phantom_heads_at_025"]),
            "current": cur_ph,
            "delta": cur_ph - int(base_d["hard_negatives"]["giant_phantom_heads_at_025"]),
            "threshold": "== 0",
            "passed": ok_ph,
        })

        if "cpp_detector_compatible" in cur_d:
            ok_compat = bool(cur_d["cpp_detector_compatible"])
            checks.append({
                "metric": "cpp_detector_compatible",
                "baseline": True,
                "current": ok_compat,
                "delta": 0 if ok_compat else -1,
                "threshold": "== True",
                "passed": ok_compat,
            })

        cur_sh = cur_d["metrics"].get("small_head_le28px_at_045")
        base_sh = base_d["metrics"].get("small_head_le28px_at_045")
        if cur_sh and base_sh and int(cur_sh.get("gt", 0)) > 0 and int(base_sh.get("gt", 0)) > 0:
            cur_shr = float(cur_sh["recall"])
            base_shr = float(base_sh["recall"])
            delta_shr = round(cur_shr - base_shr, 4)
            ok_shr = delta_shr >= -0.02
            checks.append({
                "metric": "small_head_le28px_recall@0.45",
                "baseline": base_shr,
                "current": cur_shr,
                "delta": delta_shr,
                "threshold": ">= -0.02",
                "passed": ok_shr,
            })

        cur_mho = cur_d["metrics"].get("head_only_at_045")
        base_mho = base_d["metrics"].get("head_only_at_045")
        if cur_mho and base_mho and int(cur_mho.get("gt", 0)) > 0 and int(base_mho.get("gt", 0)) > 0:
            cur_mhor = float(cur_mho["recall"])
            base_mhor = float(base_mho["recall"])
            delta_mhor = round(cur_mhor - base_mhor, 4)
            ok_mhor = delta_mhor >= -0.02
            checks.append({
                "metric": "head_only_recall@0.45",
                "baseline": base_mhor,
                "current": cur_mhor,
                "delta": delta_mhor,
                "threshold": ">= -0.02",
                "passed": ok_mhor,
            })

    cur_ho = current.get("head_only_subset") or {}
    base_ho = baseline.get("head_only_subset") or {}
    if cur_ho and base_ho:
        cur_ho_m = (cur_ho.get("metrics") or {}).get("head_at_conf_045") or {}
        base_ho_m = (base_ho.get("metrics") or {}).get("head_at_conf_045") or {}
        if int(cur_ho_m.get("gt", 0)) > 0 and int(base_ho_m.get("gt", 0)) > 0:
            cur_hor = float(cur_ho_m["recall"])
            base_hor = float(base_ho_m["recall"])
            delta_hor = round(cur_hor - base_hor, 4)
            ok_hor = delta_hor >= -0.02
            checks.append({
                "metric": "head_only_subset_recall@0.45",
                "baseline": base_hor,
                "current": cur_hor,
                "delta": delta_hor,
                "threshold": ">= -0.02",
                "passed": ok_hor,
            })

    mod = current.get("module_regression")
    if mod is not None:
        ok_mod = bool(mod.get("all_passed", False))
        checks.append({
            "metric": "module_regression_all_passed",
            "baseline": True,
            "current": ok_mod,
            "delta": 0 if ok_mod else -1,
            "threshold": "== True",
            "passed": ok_mod,
        })

    if any(not c["passed"] for c in checks):
        verdict = "REGRESSION"
    return {"verdict": verdict, "checks": checks}


def render_markdown_scorecard(scorecard: dict[str, Any]) -> str:
    lines = [
        "# Xen 黄金难例离线回归评分卡",
        "",
        f"- **生成时间 (UTC)**：{scorecard['generated_at_utc']}",
    ]
    det = scorecard.get("detector")
    if det:
        m = det["metrics"]
        hn = det["hard_negatives"]
        lat = det["ort_latency_ms"]
        lines.extend([
            f"- **模型**：`{det['model_name']}`（SHA256 `{det['model_sha256'][:12]}...`，契约 `{det['output_contract']}`，输出 `{det['output_shape']}`）",
            f"- **黄金集**：`{det['total_images']}` 张（正例 `{det['positive_images']}` + 硬负 `{det['hard_negative_images']}`）",
            "",
            "## 1. Detector 黄金难例指标",
            "",
            "| 指标 | 数值 |",
            "|---|---|",
            f"| mAP50 | `{m['mAP50']:.4f}` |",
            f"| Precision / Recall @ 0.45 | `{m['at_conf_045']['precision']:.4f}` / `{m['at_conf_045']['recall']:.4f}` (F1 `{m['at_conf_045']['f1']:.4f}`) |",
            f"| 头框 Precision / Recall @ 0.45 | `{m['head_at_conf_045']['precision']:.4f}` / `{m['head_at_conf_045']['recall']:.4f}` |",
        ])
        if "small_head_le28px_at_045" in m:
            sh = m["small_head_le28px_at_045"]
            lines.append(f"| 小头框 (<=28px) R@0.45 | `{sh['recall']:.4f}` (`{sh['tp']}/{sh['gt']}`) |")
        if "head_only_at_045" in m:
            ho = m["head_only_at_045"]
            lines.append(f"| 纯头框样本 (head-only) R@0.45 | `{ho['recall']:.4f}` (`{ho['images']}` 图 / `{ho['gt']}` 框) |")
        lines.extend([
            f"| 133 硬负误报 @ 0.25 | `{hn['at_025']['fp_images']}/{hn['at_025']['hard_neg_images']}` (`{hn['at_025']['fp_rate_pct']:.2f}%`, `{hn['at_025']['total_fp_boxes']}` 框) |",
            f"| 133 硬负误报 @ 0.45 | `{hn['at_045']['fp_images']}/{hn['at_045']['hard_neg_images']}` (`{hn['at_045']['fp_rate_pct']:.2f}%`, `{hn['at_045']['total_fp_boxes']}` 框) |",
            f"| 133 硬负误报 @ 0.55 | `{hn['at_055']['fp_images']}/{hn['at_055']['hard_neg_images']}` (`{hn['at_055']['fp_rate_pct']:.2f}%`, `{hn['at_055']['total_fp_boxes']}` 框) |",
            f"| 巨型幻影头框 @ 0.25 | `{hn['giant_phantom_heads_at_025']}` |",
            f"| ORT 推理 / 后处理 P50 (ms) | `{lat['inference_p50']:.3f}` / `{lat['postprocess_p50']:.3f}` |",
            f"| ORT 推理 / 后处理 P95 (ms) | `{lat['inference_p95']:.3f}` / `{lat['postprocess_p95']:.3f}` |",
        ])

    ho_sub = scorecard.get("head_only_subset")
    if ho_sub:
        hm = (ho_sub.get("metrics") or {}).get("head_at_conf_045") or {}
        lines.extend([
            "",
            "## 1.1 独立半墙探头 (head-only) 专项子集",
            "",
            f"- **目录**：`{ho_sub.get('dataset_dir', '')}`（`{ho_sub.get('total_images', 0)}` 图 / `{hm.get('gt', 0)}` 头框）",
            f"- **Head P / R / F1 @ 0.45**：`{hm.get('precision', 0.0):.4f}` / `{hm.get('recall', 0.0):.4f}` / `{hm.get('f1', 0.0):.4f}`",
        ])

    mod = scorecard.get("module_regression")
    if mod:
        lines.extend([
            "",
            "## 2. 全模块离线回归状态",
            "",
            f"- **总判定**：`{'PASS' if mod.get('all_passed') else 'FAIL'}`",
            f"- **CTest 核心套件**：`{mod.get('ctest', {}).get('passed', 'skipped')}`（耗时 `{mod.get('ctest', {}).get('elapsed_sec', 0)}s`）",
        ])
        for name, info in (mod.get("python") or {}).items():
            lines.append(f"- **Python `{name}`**：`{info['passed']}`（耗时 `{info['elapsed_sec']}s`）")

    gate = scorecard.get("baseline_gate")
    if gate:
        lines.extend([
            "",
            f"## 3. 基线门禁判定：`{gate['verdict']}`",
            "",
            "| 指标 | Baseline | Current | Delta | 门禁 | 结果 |",
            "|---|---|---|---|---|---|",
        ])
        for c in gate["checks"]:
            lines.append(
                f"| `{c['metric']}` | `{c['baseline']}` | `{c['current']}` | `{c['delta']}` | `{c['threshold']}` | `{'PASS' if c['passed'] else 'FAIL'}` |"
            )

    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description="Xen 黄金难例离线回归评分卡")
    parser.add_argument("--model", type=Path, help="待评测 ONNX 模型路径")
    parser.add_argument("--dataset-dir", type=Path, default=DEFAULT_DATASET_DIR, help="黄金评测集根目录")
    parser.add_argument("--head-only-dir", type=Path, help="可选独立半墙探头 head-only 评测集目录")
    parser.add_argument("--split", default="test", help="数据集 split（默认 test）")
    parser.add_argument("--max-images", type=int, default=0, help="限制最多评测张数（0=全量）")
    parser.add_argument("--run-module-tests", action="store_true", help="同时运行全模块离线 CTest 与 Python 单测")
    parser.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR, help="CTest 构建目录")
    parser.add_argument("--baseline", type=Path, help="对比基线评分卡 JSON 路径")
    parser.add_argument("--json-out", type=Path, help="输出评分卡 JSON 路径")
    parser.add_argument("--md-out", type=Path, help="输出评分卡 Markdown 路径")
    args = parser.parse_args()

    scorecard: dict[str, Any] = {
        "schema": 1,
        "generated_at_utc": datetime.now(timezone.utc).isoformat(),
    }
    if args.model:
        scorecard["detector"] = evaluate_onnx_on_golden_set(
            args.model, args.dataset_dir, split=args.split, max_images=args.max_images
        )
        if args.head_only_dir:
            ho_imgs, ho_lbls = resolve_subset_dirs(args.head_only_dir, split=args.split)
            if not ho_imgs.is_dir():
                raise FileNotFoundError(f"独立半墙探头 head-only 评测目录不存在: {ho_imgs}")
            if not any(p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp", ".webp"} for p in ho_imgs.iterdir()):
                raise ValueError(f"独立半墙探头 head-only 评测目录无有效图片: {ho_imgs}")
            scorecard["head_only_subset"] = evaluate_onnx_on_golden_set(
                args.model,
                args.head_only_dir,
                split=args.split,
                max_images=args.max_images,
                images_dir_override=ho_imgs,
                labels_dir_override=ho_lbls,
            )
    if args.run_module_tests:
        scorecard["module_regression"] = run_module_regression_suite(args.build_dir)

    if args.baseline and args.baseline.exists():
        base_obj = json.loads(args.baseline.read_text(encoding="utf-8"))
        scorecard["baseline_gate"] = compare_against_baseline(scorecard, base_obj)

    md = render_markdown_scorecard(scorecard)
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(scorecard, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.md_out:
        args.md_out.parent.mkdir(parents=True, exist_ok=True)
        args.md_out.write_text(md, encoding="utf-8")

    print(md)
    gate = scorecard.get("baseline_gate")
    if gate and gate["verdict"] != "PASS":
        return 2
    if args.run_module_tests and not scorecard["module_regression"]["all_passed"]:
        return 3
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
