"""ONNX 检测模型契约校验（CHANNEL_FIRST 与 END_TO_END 双格式单源实现）。"""
from __future__ import annotations

from pathlib import Path
from typing import Any


def _dimensions(value: Any) -> list[int]:
    return [int(dim.dim_value) for dim in value.type.tensor_type.shape.dim]


def _metadata_map(graph: Any) -> dict[str, str]:
    props: dict[str, str] = {}
    for prop in getattr(graph, "metadata_props", ()):
        key = str(getattr(prop, "key", "")).strip().lower()
        val = str(getattr(prop, "value", "")).strip().lower()
        if key:
            props[key] = val
    return props


def _is_true_flag(props: dict[str, str], key: str) -> bool:
    return props.get(key, "") in ("1", "true", "yes", "on")


def inspect_onnx_contract(
    graph: Any,
    *,
    class_count: int | None = None,
    imgsz: int | None = None,
    error_cls: type[Exception] = ValueError,
) -> dict[str, Any]:
    """校验已加载的 ONNX ModelProto，返回与 Xen Detector/deploy_model 一致的契约字典。

    支持两种输出布局：
    - CHANNEL_FIRST: [1, 4+nc, N]（无 NonMaxSuppression 节点，外部 NMS）
    - END_TO_END:    [1, N, 6]（要求 metadata_props 声明 end2end=true 或 nms=true，内置 NMS）
    """
    import onnx

    onnx.checker.check_model(graph)
    if len(graph.graph.input) != 1:
        raise error_cls("ONNX 必须为单个输入张量")
    input_tensor = graph.graph.input[0]
    in_dims = _dimensions(input_tensor)
    in_type = input_tensor.type.tensor_type.elem_type
    if in_type != onnx.TensorProto.FLOAT:
        raise error_cls("ONNX 输入不符合 batch=1 RGB FP32 静态尺寸合同")
    if imgsz is not None:
        if in_dims != [1, 3, imgsz, imgsz]:
            raise error_cls("ONNX 输入不符合 batch=1 RGB FP32 静态尺寸合同")
    else:
        if len(in_dims) != 4 or in_dims[0] != 1 or in_dims[1] != 3 or in_dims[2] <= 0 or in_dims[3] <= 0:
            raise error_cls("ONNX 输入不符合 batch=1 RGB FP32 静态尺寸合同")

    if len(graph.graph.output) != 1:
        raise error_cls("ONNX 必须为单个原始检测输出")
    shape = _dimensions(graph.graph.output[0])
    if len(shape) != 3 or shape[0] != 1:
        raise error_cls("ONNX 输出维度必须为 3 维且 batch=1")

    props = _metadata_map(graph)
    has_nms_node = any(node.op_type == "NonMaxSuppression" for node in graph.graph.node)
    has_e2e_metadata = _is_true_flag(props, "end2end") or _is_true_flag(props, "nms")

    # 优先判定 END_TO_END：[1, N, 6]（必须具备显式 end2end=true 或 nms=true 元数据）
    if shape[2] == 6 and shape[1] >= 1:
        if has_e2e_metadata:
            return dict(
                input_shape=in_dims,
                output_shape=shape,
                input_type="float32",
                output_format="end_to_end",
                nms="embedded",
                checker="passed",
                detector_runtime="NOT_EXECUTED",
                provider_performance="NOT_EXECUTED",
            )
        if not (class_count is not None and shape[1] == 4 + class_count and shape[2] > shape[1]):
            raise error_cls(
                "ONNX 输出为 [1,N,6] 但缺少 end2end=true 或 nms=true 元数据标志；候选不可部署"
            )

    # CHANNEL_FIRST：[1, 4+nc, N]（外部 NMS，不允许内置 NonMaxSuppression 算子）
    valid_channel_first = (
        shape[1] >= 5
        and shape[2] > shape[1]
        and not has_nms_node
        and (class_count is None or shape[1] == 4 + class_count)
    )
    if not valid_channel_first:
        raise error_cls(
            "ONNX 输出既不是 [1,4+nc,N] 外部 NMS 合同，也不是带 end2end/nms 元数据的 [1,N,6] 端到端合同；候选不可部署"
        )
    return dict(
        input_shape=in_dims,
        output_shape=shape,
        input_type="float32",
        output_format="channel_first",
        nms="external",
        checker="passed",
        detector_runtime="NOT_EXECUTED",
        provider_performance="NOT_EXECUTED",
    )


def inspect_onnx_file(
    path: str | Path,
    *,
    class_count: int | None = None,
    imgsz: int | None = None,
    error_cls: type[Exception] = ValueError,
) -> dict[str, Any]:
    import onnx

    graph = onnx.load(str(path), load_external_data=False)
    return inspect_onnx_contract(graph, class_count=class_count, imgsz=imgsz, error_cls=error_cls)
