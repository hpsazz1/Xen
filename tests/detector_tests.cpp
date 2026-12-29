#include "detector/postprocess.h"
#include "detector/preprocess.h"
#include "detector/trt_cache_internal.h"

#include <cmath>
#include <cstddef>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

bool near(float actual, float expected, float tolerance = 1e-4f) {
    return std::fabs(actual - expected) <= tolerance;
}

void test_output_format_resolution() {
    OutputFormat resolved = OutputFormat::AUTO;
    expect(detector::detail::resolve_output_format(
               {1, 84, 8400}, OutputFormat::AUTO, resolved) &&
           resolved == OutputFormat::CHANNEL_FIRST,
           "[B,4+C,A] 应识别为 CHANNEL_FIRST");

    expect(detector::detail::resolve_output_format(
               {1, 25200, 85}, OutputFormat::AUTO, resolved) &&
           resolved == OutputFormat::ANCHOR_FIRST_OBJECTNESS,
           "[B,A,5+C] 应识别为 ANCHOR_FIRST_OBJECTNESS");

    expect(!detector::detail::resolve_output_format(
               {1, 300, 6}, OutputFormat::AUTO, resolved),
           "无 metadata 的 [B,N,6] 存在歧义，AUTO 必须失败关闭");

    expect(detector::detail::resolve_output_format(
               {1, 300, 6}, OutputFormat::END_TO_END, resolved) &&
           resolved == OutputFormat::END_TO_END,
           "显式 END_TO_END 应接受 [B,N,6]");

    expect(detector::detail::resolve_output_format(
               {1, 64, 6}, OutputFormat::ANCHOR_FIRST_OBJECTNESS,
               resolved) &&
           resolved == OutputFormat::ANCHOR_FIRST_OBJECTNESS,
           "显式 objectness 不应按候选数量猜测并拒绝小输出");

    expect(detector::detail::resolve_output_format(
               {1, 84, 32}, OutputFormat::CHANNEL_FIRST, resolved) &&
           resolved == OutputFormat::CHANNEL_FIRST,
           "显式 CHANNEL_FIRST 不应要求 anchors 大于 features");

    expect(!detector::detail::resolve_output_format(
               {1, 4, 4}, OutputFormat::AUTO, resolved),
           "未知布局必须失败关闭");

    // ONNX metadata（end2end / nms / args / names）输出契约解析回归：
    expect(detector::detail::metadata_declares_graph_nms("True", ""),
           "直接 nms=True 元数据必须识别为图内 NMS");
    expect(detector::detail::metadata_declares_graph_nms(
               "", "{'agnostic_nms': False, 'nms': True, 'opset': 17}"),
           "Ultralytics args 中 'nms': True 必须识别为图内 NMS");
    expect(!detector::detail::metadata_declares_graph_nms(
               "False", "{'agnostic_nms': True, 'nms': False}"),
           "agnostic_nms=True 但 nms=False 时绝不能误识别为图内 NMS");
    expect(detector::detail::count_declared_metadata_classes(
               "{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}") == 4,
           "names 字典元数据必须准确解析为 4 个类别");

    // 1) end2end=False 但 nms=True（如 export(nms=True) 输出 [1, 1000, 6]）-> END_TO_END
    const OutputFormat req_graph_nms =
        detector::detail::resolve_metadata_requested_format(
            OutputFormat::AUTO, std::optional<bool>(false), true, 4, {1, 1000, 6});
    expect(req_graph_nms == OutputFormat::END_TO_END &&
           detector::detail::resolve_output_format({1, 1000, 6}, req_graph_nms, resolved) &&
           resolved == OutputFormat::END_TO_END,
           "end2end=False 但带图内 nms=True 的 [1,1000,6] 必须按 END_TO_END 解码");

    // 2) end2end=False、无图内 NMS、但声明 4 类别却输出 6 列 -> 必须返回 AUTO 失败关闭，禁止误作单类 objectness
    const OutputFormat req_conflict =
        detector::detail::resolve_metadata_requested_format(
            OutputFormat::AUTO, std::optional<bool>(false), false, 4, {1, 1000, 6});
    expect(req_conflict == OutputFormat::AUTO &&
           !detector::detail::resolve_output_format({1, 1000, 6}, req_conflict, resolved),
           "多类别模型声明 end2end=False 且无 nms=True 时，6 列输出必须失败关闭");

    // 3) 单类别 YOLOv5 raw head（end2end=False, nms=False, class_count=1, [1, 25200, 6]）-> 保持兼容
    const OutputFormat req_single_obj =
        detector::detail::resolve_metadata_requested_format(
            OutputFormat::AUTO, std::optional<bool>(false), false, 1, {1, 25200, 6});
    expect(req_single_obj == OutputFormat::ANCHOR_FIRST_OBJECTNESS &&
           detector::detail::resolve_output_format({1, 25200, 6}, req_single_obj, resolved) &&
           resolved == OutputFormat::ANCHOR_FIRST_OBJECTNESS,
           "单类别 end2end=False 的 6 列输出仍应识别为 ANCHOR_FIRST_OBJECTNESS");
}

void test_channel_first_decode() {
    constexpr int64_t anchors = 8;
    constexpr int64_t features = 6; // 4 坐标 + 2 类
    std::vector<float> tensor(
        static_cast<size_t>(anchors * features), 0.0f);

    // anchor 0: cx=20, cy=30, w=10, h=8，类别 1 置信度 0.9。
    tensor[0 * anchors + 0] = 20.0f;
    tensor[1 * anchors + 0] = 30.0f;
    tensor[2 * anchors + 0] = 10.0f;
    tensor[3 * anchors + 0] = 8.0f;
    tensor[4 * anchors + 0] = 0.1f;
    tensor[5 * anchors + 0] = 0.9f;

    // anchor 1 低于阈值，应在解码阶段过滤。
    tensor[0 * anchors + 1] = 50.0f;
    tensor[1 * anchors + 1] = 50.0f;
    tensor[2 * anchors + 1] = 10.0f;
    tensor[3 * anchors + 1] = 10.0f;
    tensor[4 * anchors + 1] = 0.2f;
    tensor[5 * anchors + 1] = 0.3f;

    std::vector<Detection> detections;
    expect(detector::detail::decode_output(
               tensor.data(), {1, features, anchors},
               OutputFormat::CHANNEL_FIRST, 0.5f, detections),
           "CHANNEL_FIRST 解码应成功");
    expect(detections.size() == 1,
           "CHANNEL_FIRST 应只保留一个高置信度框");
    if (detections.size() == 1) {
        expect(near(detections[0].x1, 15.0f) &&
               near(detections[0].y1, 26.0f) &&
               near(detections[0].x2, 25.0f) &&
               near(detections[0].y2, 34.0f),
               "CHANNEL_FIRST 的 cxcywh 转 xyxy 错误");
        expect(detections[0].class_id == 1 &&
               near(detections[0].confidence, 0.9f),
               "CHANNEL_FIRST 的类别或置信度错误");
    }
}

void test_anchor_first_objectness_decode() {
    constexpr int64_t anchors = 8;
    constexpr int64_t features = 7; // 4 坐标 + obj + 2 类
    std::vector<float> tensor(
        static_cast<size_t>(anchors * features), 0.0f);
    float* row = tensor.data();
    row[0] = 40.0f;
    row[1] = 50.0f;
    row[2] = 20.0f;
    row[3] = 10.0f;
    row[4] = 0.8f;
    row[5] = 0.25f;
    row[6] = 0.75f;

    std::vector<Detection> detections;
    expect(detector::detail::decode_output(
               tensor.data(), {1, anchors, features},
               OutputFormat::ANCHOR_FIRST_OBJECTNESS,
               0.5f, detections),
           "ANCHOR_FIRST_OBJECTNESS 解码应成功");
    expect(detections.size() == 1,
           "ANCHOR_FIRST_OBJECTNESS 应保留一个框");
    if (detections.size() == 1) {
        expect(near(detections[0].confidence, 0.6f),
               "置信度必须为 objectness × 类别概率");
        expect(detections[0].class_id == 1,
               "应选择概率最高的类别");
    }
}

void test_end_to_end_decode() {
    const std::vector<float> tensor = {
        10.0f, 20.0f, 30.0f, 40.0f, 0.95f, 2.0f,
        0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    };
    std::vector<Detection> detections;
    expect(detector::detail::decode_output(
               tensor.data(), {1, 2, 6}, OutputFormat::END_TO_END,
               0.25f, detections),
           "END_TO_END 解码应成功");
    expect(detections.size() == 1 && detections[0].class_id == 2,
           "END_TO_END 应过滤补零行并保留 class");
}

void test_end_to_end_class_integer_boundary() {
    const std::vector<float> tensor = {
        0.0f, 0.0f, 4.0f, 4.0f, 0.9f, 2147483648.0f,
        0.0f, 0.0f, 4.0f, 4.0f, 0.9f, 2147483520.0f,
    };
    std::vector<Detection> detections;
    expect(detector::detail::decode_output(tensor.data(), {1, 2, 6},
               OutputFormat::END_TO_END, 0.25f, detections),
           "Boundary class tensor decodes");
    expect(detections.size() == 1 && detections[0].class_id == 2147483520,
           "2^31 class is rejected before integer conversion; nearest valid float remains");
}

void test_segmentation_extreme_coordinate_clipping() {
    detector::detail::SegmentationContract contract;
    expect(detector::detail::resolve_segmentation_contract(
               {1, 6, 1}, {1, 1, 2, 2}, OutputFormat::CHANNEL_FIRST, contract),
           "Extreme coordinate fixture resolves");
    const std::vector<float> prediction{0.0f, 0.0f, 6.0e30f, 6.0e30f, 0.9f, 1.0f};
    const std::vector<float> prototypes{1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<detector::detail::SegmentationCandidate> candidates;
    expect(detector::detail::decode_segmentation_output(prediction.data(),
               {1, 6, 1}, contract, 0.25f, candidates), "Extreme finite box decodes");
    detector::detail::LetterBoxInfo info;
    info.scale = 1.0f;
    info.orig_w = info.orig_h = info.target_w = info.target_h = 4;
    SegmentationResult output;
    std::vector<detector::detail::SegmentationCandidate> selected;
    std::vector<unsigned char> suppressed;
    std::vector<float> logits;
    std::vector<std::uint8_t> input;
    expect(detector::detail::finalize_segmentations(candidates, 0.5f, 10, info,
               prediction.data(), {1, 6, 1}, prototypes.data(), {1, 1, 2, 2},
               contract, true, output, selected, suppressed, logits, input),
           "Extreme finite coordinates clip to full image before integer conversion");
    expect(output.masks.size() == 1 && output.masks[0].width == 4 &&
               output.masks[0].height == 4 && output.mask_pixels &&
               *output.mask_pixels == std::vector<std::uint8_t>(16, 1U),
           "Huge encompassing box retains the full foreground mask");
}
void test_segmentation_decode_and_mask() {
    detector::detail::SegmentationContract contract;
    expect(detector::detail::resolve_segmentation_contract(
               {1, 7, 2}, {1, 2, 2, 2}, OutputFormat::AUTO,
               contract),
           "YOLOv8-seg 双输出契约应解析成功");
    expect(contract.class_count == 1 && contract.mask_channels == 2 &&
               contract.anchors == 2 &&
               contract.prototype_height == 2 &&
               contract.prototype_width == 2,
           "分割类别数、系数维度或原型尺寸推导错误");
    expect(!detector::detail::resolve_segmentation_contract(
               {1, 6, 2}, {1, 2, 2, 2},
               OutputFormat::ANCHOR_FIRST_OBJECTNESS, contract),
           "分割模型不得接受 objectness 布局");
    expect(!detector::detail::resolve_segmentation_contract(
               {1, 6, 2}, {1, 2, 2, 2}, OutputFormat::AUTO,
               contract),
           "没有类别平面的分割输出必须失败关闭");

    expect(detector::detail::resolve_segmentation_contract(
               {1, 7, 2}, {1, 2, 2, 2}, OutputFormat::AUTO,
               contract),
           "恢复合法分割契约应成功");
    constexpr int64_t anchors = 2;
    std::vector<float> prediction(14, 0.0f);
    // 两个同类重叠框；anchor 0 置信度更高且系数选择全正原型，NMS 必须
    // 保留它，同时用 anchor_index 读取正确系数。
    prediction[0 * anchors + 0] = 2.0f;
    prediction[1 * anchors + 0] = 2.0f;
    prediction[2 * anchors + 0] = 2.0f;
    prediction[3 * anchors + 0] = 2.0f;
    prediction[4 * anchors + 0] = 0.9f;
    prediction[5 * anchors + 0] = 1.0f;
    prediction[6 * anchors + 0] = 0.0f;

    prediction[0 * anchors + 1] = 2.1f;
    prediction[1 * anchors + 1] = 2.1f;
    prediction[2 * anchors + 1] = 2.0f;
    prediction[3 * anchors + 1] = 2.0f;
    prediction[4 * anchors + 1] = 0.8f;
    prediction[5 * anchors + 1] = -1.0f;
    prediction[6 * anchors + 1] = 0.0f;

    const std::vector<float> prototypes{
        1.0f, 1.0f, 1.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
    };
    std::vector<detector::detail::SegmentationCandidate> candidates;
    expect(detector::detail::decode_segmentation_output(
               prediction.data(), {1, 7, 2}, contract, 0.25f,
               candidates),
           "分割 raw head 解码应成功");
    expect(candidates.size() == 2,
           "分割解码应保留两个阈值以上候选");

    detector::detail::LetterBoxInfo info;
    info.scale = 1.0f;
    info.orig_w = 4;
    info.orig_h = 4;
    info.target_w = 4;
    info.target_h = 4;
    SegmentationResult result;
    std::vector<detector::detail::SegmentationCandidate> selected;
    std::vector<unsigned char> suppressed;
    std::vector<float> mask_logits;
    std::vector<std::uint8_t> mask_input;
    expect(detector::detail::finalize_segmentations(
               candidates, 0.5f, 10, info, prediction.data(),
               {1, 7, 2}, prototypes.data(), {1, 2, 2, 2},
               contract, true, result, selected, suppressed,
               mask_logits, mask_input),
           "分割 NMS 与掩码后处理应成功");
    expect(result.detections.size() == 1 && result.masks.size() == 1,
           "NMS 后检测框与掩码必须一一对齐");
    if (result.masks.size() == 1) {
        const InstanceMask& mask = result.masks[0];
        expect(mask.x == 1 && mask.y == 1 &&
                   mask.width == 2 && mask.height == 2 &&
                   mask.row_stride == 2,
               "实例掩码 ROI 几何错误");
        const std::uint8_t* first_row = result.mask_row(0, 0);
        const std::uint8_t* second_row = result.mask_row(0, 1);
        expect(first_row && second_row &&
                   first_row[0] == 1 && first_row[1] == 1 &&
                   second_row[0] == 1 && second_row[1] == 1,
               "正原型应生成全一 ROI 掩码");
        expect(result.mask_row(0, 2) == nullptr &&
                   result.mask_row(1, 0) == nullptr,
               "掩码行访问必须拒绝越界索引");
    }

    const SegmentationResult copied = result;
    expect(copied.mask_pixels && result.mask_pixels &&
               copied.mask_pixels.get() == result.mask_pixels.get(),
           "复制分割结果必须共享像素缓冲而非复制整幅掩码");

    candidates.clear();
    expect(detector::detail::decode_segmentation_output(
               prediction.data(), {1, 7, 2}, contract, 0.25f,
               candidates),
           "仅框路径重新解码应成功");
    SegmentationResult boxes_only;
    expect(detector::detail::finalize_segmentations(
               candidates, 0.5f, 10, info, prediction.data(),
               {1, 7, 2}, nullptr, {1, 2, 2, 2}, contract,
               false, boxes_only, selected, suppressed, mask_logits,
               mask_input),
           "分割模型的仅框热路径应无需生成掩码");
    expect(boxes_only.detections.size() == 1 &&
               boxes_only.masks.empty() && !boxes_only.mask_pixels,
           "detect() 兼容路径不得分配主机掩码缓冲");
}

void test_pose_decode_and_keypoints() {
    detector::detail::PoseContract contract;
    expect(detector::detail::resolve_pose_contract(
               {1, 11, 2}, OutputFormat::AUTO, 2, 3, contract),
           "YOLOv8-pose 输出契约应解析成功");
    expect(contract.class_count == 1 &&
               contract.keypoint_count == 2 &&
               contract.keypoint_dimensions == 3 &&
               contract.anchors == 2,
           "姿态类别、关键点 shape 或 anchor 数推导错误");
    expect(!detector::detail::resolve_pose_contract(
               {1, 11, 2}, OutputFormat::END_TO_END, 2, 3,
               contract),
           "姿态 raw head 不得接受 end-to-end 布局");
    expect(!detector::detail::resolve_pose_contract(
               {1, 11, 2}, OutputFormat::AUTO, 2, 4, contract),
           "关键点维度不是 2/3 时必须失败关闭");

    expect(detector::detail::resolve_pose_contract(
               {1, 11, 2}, OutputFormat::AUTO, 2, 3, contract),
           "恢复合法姿态契约应成功");
    constexpr int64_t anchors = 2;
    std::vector<float> prediction(22, 0.0f);
    // 两个同类重叠框，NMS 应保留 anchor 0；关键点平面刻意不同，验证
    // NMS 后仍通过 anchor_index 读取正确实例。
    prediction[0 * anchors + 0] = 2.0f;
    prediction[1 * anchors + 0] = 2.0f;
    prediction[2 * anchors + 0] = 2.0f;
    prediction[3 * anchors + 0] = 2.0f;
    prediction[4 * anchors + 0] = 0.9f;
    prediction[5 * anchors + 0] = 1.0f;
    prediction[6 * anchors + 0] = 1.5f;
    prediction[7 * anchors + 0] = 0.8f;
    prediction[8 * anchors + 0] = 3.0f;
    prediction[9 * anchors + 0] = 2.5f;
    prediction[10 * anchors + 0] = 0.4f;

    prediction[0 * anchors + 1] = 2.1f;
    prediction[1 * anchors + 1] = 2.1f;
    prediction[2 * anchors + 1] = 2.0f;
    prediction[3 * anchors + 1] = 2.0f;
    prediction[4 * anchors + 1] = 0.8f;
    prediction[5 * anchors + 1] = 0.0f;
    prediction[6 * anchors + 1] = 0.0f;
    prediction[7 * anchors + 1] = 0.1f;
    prediction[8 * anchors + 1] = 0.0f;
    prediction[9 * anchors + 1] = 0.0f;
    prediction[10 * anchors + 1] = 0.1f;

    std::vector<detector::detail::PoseCandidate> candidates;
    expect(detector::detail::decode_pose_output(
               prediction.data(), {1, 11, 2}, contract, 0.25f,
               candidates),
           "姿态 raw head 解码应成功");
    expect(candidates.size() == 2,
           "姿态解码应保留两个阈值以上候选");

    detector::detail::LetterBoxInfo info;
    info.scale = 0.5f;
    info.pad_x = 0.0f;
    info.pad_y = 1.0f;
    info.orig_w = 8;
    info.orig_h = 4;
    info.target_w = 4;
    info.target_h = 4;
    PoseResult result;
    std::vector<detector::detail::PoseCandidate> selected;
    std::vector<unsigned char> suppressed;
    expect(detector::detail::finalize_poses(
               candidates, 0.5f, 10, info, prediction.data(),
               {1, 11, 2}, contract, true, result, selected,
               suppressed),
           "姿态 NMS 与关键点后处理应成功");
    expect(result.detections.size() == 1 &&
               result.keypoints_per_detection == 2 &&
               result.keypoint_dimensions == 3 &&
               result.keypoints.size() == 2,
           "姿态实例与关键点连续布局错误");
    const PoseKeypoint* first = result.keypoint(0, 0);
    const PoseKeypoint* second = result.keypoint(0, 1);
    expect(first && second && near(first->x, 2.0f) &&
               near(first->y, 1.0f) &&
               near(first->confidence, 0.8f) &&
               near(second->x, 6.0f) && near(second->y, 3.0f) &&
               near(second->confidence, 0.4f),
           "关键点坐标、置信度或 anchor 对应关系错误");
    expect(result.keypoint(0, 2) == nullptr &&
               result.keypoint(1, 0) == nullptr,
           "关键点访问必须拒绝越界索引");

    candidates.clear();
    expect(detector::detail::decode_pose_output(
               prediction.data(), {1, 11, 2}, contract, 0.25f,
               candidates),
           "姿态仅框路径重新解码应成功");
    PoseResult boxes_only;
    expect(detector::detail::finalize_poses(
               candidates, 0.5f, 10, info, nullptr, {1, 11, 2},
               contract, false, boxes_only, selected, suppressed),
           "姿态模型仅框热路径应无需读取关键点平面");
    expect(boxes_only.detections.size() == 1 &&
               boxes_only.keypoints.empty() &&
               boxes_only.keypoints_per_detection == 0,
           "detect() 兼容路径不得生成关键点结果");

    detector::detail::PoseContract two_dimensional_contract;
    expect(detector::detail::resolve_pose_contract(
               {1, 9, 1}, OutputFormat::AUTO, 2, 2,
               two_dimensional_contract),
           "二维关键点契约应受支持");
    const std::vector<float> two_dimensional_prediction{
        2.0f, 2.0f, 2.0f, 2.0f, 0.9f,
        1.0f, 1.5f, 3.0f, 2.5f,
    };
    std::vector<detector::detail::PoseCandidate>
        two_dimensional_candidates;
    expect(detector::detail::decode_pose_output(
               two_dimensional_prediction.data(), {1, 9, 1},
               two_dimensional_contract, 0.25f,
               two_dimensional_candidates),
           "二维关键点 raw head 解码应成功");
    PoseResult two_dimensional_result;
    expect(detector::detail::finalize_poses(
               two_dimensional_candidates, 0.5f, 10, info,
               two_dimensional_prediction.data(), {1, 9, 1},
               two_dimensional_contract, true,
               two_dimensional_result, selected, suppressed),
           "二维关键点后处理应成功");
    const PoseKeypoint* two_dimensional_keypoint =
        two_dimensional_result.keypoint(0, 0);
    expect(two_dimensional_result.keypoint_dimensions == 2 &&
               two_dimensional_keypoint &&
               near(two_dimensional_keypoint->confidence, 1.0f),
           "二维关键点必须补充 confidence=1.0");
}

void test_obb_decode_and_probabilistic_nms() {
    detector::detail::ObbContract contract;
    expect(detector::detail::resolve_obb_contract(
               {1, 7, 3}, OutputFormat::AUTO, contract),
           "YOLOv8-OBB 输出契约应解析成功");
    expect(contract.class_count == 2 && contract.anchors == 3,
           "OBB 类别数或 anchor 数推导错误");
    expect(!detector::detail::resolve_obb_contract(
               {1, 7, 3}, OutputFormat::END_TO_END, contract),
           "OBB raw head 不得接受 end-to-end 布局");

    expect(detector::detail::resolve_obb_contract(
               {1, 7, 3}, OutputFormat::AUTO, contract),
           "恢复合法 OBB 契约应成功");
    constexpr int64_t anchors = 3;
    std::vector<float> prediction(21, 0.0f);
    for (int64_t anchor = 0; anchor < anchors; ++anchor) {
        prediction[0 * anchors + anchor] =
            anchor == 1 ? 2.1f : 2.0f;
        prediction[1 * anchors + anchor] = 2.0f;
        prediction[2 * anchors + anchor] = 2.0f;
        prediction[3 * anchors + anchor] = 1.0f;
        prediction[6 * anchors + anchor] = 0.0f;
    }
    prediction[4 * anchors + 0] = 0.9f;
    prediction[5 * anchors + 0] = 0.1f;
    prediction[4 * anchors + 1] = 0.8f;
    prediction[5 * anchors + 1] = 0.1f;
    prediction[4 * anchors + 2] = 0.1f;
    prediction[5 * anchors + 2] = 0.7f;

    std::vector<detector::detail::ObbCandidate> candidates;
    expect(detector::detail::decode_obb_output(
               prediction.data(), {1, 7, 3}, contract, 0.25f,
               candidates),
           "OBB raw head 解码应成功");
    expect(candidates.size() == 3,
           "OBB 解码应保留三个阈值以上候选");

    const OrientedDetection identical{
        2.0f, 2.0f, 2.0f, 1.0f, 0.0f, 0.9f, 0};
    const OrientedDetection distant{
        20.0f, 20.0f, 2.0f, 1.0f, 0.0f, 0.8f, 0};
    expect(detector::detail::probabilistic_iou(
               identical, identical) > 0.999f,
           "相同旋转框的 ProbIoU 应接近 1");
    expect(detector::detail::probabilistic_iou(
               identical, distant) < 0.01f,
           "远离旋转框的 ProbIoU 应接近 0");

    detector::detail::LetterBoxInfo info;
    info.scale = 0.5f;
    info.pad_x = 0.0f;
    info.pad_y = 1.0f;
    info.orig_w = 8;
    info.orig_h = 4;
    info.target_w = 4;
    info.target_h = 4;
    ObbResult result;
    std::vector<detector::detail::ObbCandidate> selected;
    std::vector<unsigned char> suppressed;
    expect(detector::detail::finalize_obbs(
               candidates, 0.45f, 10, info, true, result,
               selected, suppressed),
           "OBB ProbIoU NMS 与坐标还原应成功");
    expect(result.detections.size() == 2 &&
               result.oriented_detections.size() == 2,
           "同类重叠框应抑制，不同类别旋转框应保留");
    if (!result.oriented_detections.empty()) {
        const OrientedDetection& oriented =
            result.oriented_detections[0];
        const Detection& envelope = result.detections[0];
        expect(near(oriented.center_x, 4.0f) &&
                   near(oriented.center_y, 2.0f) &&
                   near(oriented.width, 4.0f) &&
                   near(oriented.height, 2.0f) &&
                   near(envelope.x1, 2.0f) &&
                   near(envelope.y1, 1.0f) &&
                   near(envelope.x2, 6.0f) &&
                   near(envelope.y2, 3.0f),
               "OBB LetterBox 缩放或轴对齐包围盒错误");
    }

    // A-B、B-C 达到阈值而 A-C 不达到。Fast-NMS 会因更高分 B
    // 抑制 C，即使 B 自身已被 A 抑制；贪心 NMS 则会错误保留 C。
    std::vector<detector::detail::ObbCandidate> fast_nms_candidates(3);
    for (std::size_t index = 0; index < fast_nms_candidates.size(); ++index) {
        auto& box = fast_nms_candidates[index].detection;
        box.center_x = static_cast<float>(index) * 1.5f + 3.0f;
        box.center_y = 3.0f;
        box.width = 4.0f;
        box.height = 2.0f;
        box.confidence = 0.9f - static_cast<float>(index) * 0.1f;
        box.class_id = 0;
    }
    detector::detail::LetterBoxInfo fast_nms_info;
    fast_nms_info.scale = 1.0f;
    fast_nms_info.orig_w = 10;
    fast_nms_info.orig_h = 10;
    fast_nms_info.target_w = 10;
    fast_nms_info.target_h = 10;
    ObbResult fast_nms_result;
    expect(detector::detail::finalize_obbs(
               fast_nms_candidates, 0.5f, 10, fast_nms_info,
               false, fast_nms_result, selected, suppressed),
           "OBB Fast-NMS 链式重叠测试应成功");
    expect(fast_nms_result.detections.size() == 1 &&
               fast_nms_result.oriented_detections.empty(),
           "OBB 必须保持 Ultralytics Fast-NMS 语义且仅框路径不生成旋转数组");

    constexpr float kHalfPi = 1.57079632679489661923f;
    std::vector<detector::detail::ObbCandidate> rotated_candidates(1);
    rotated_candidates[0].detection = {
        0.5f, 3.0f, 4.0f, 2.0f, kHalfPi, 0.95f, 1};
    ObbResult rotated_result;
    expect(detector::detail::finalize_obbs(
               rotated_candidates, 0.45f, 10, fast_nms_info,
               true, rotated_result, selected, suppressed),
           "旋转框外包框与边界裁剪测试应成功");
    expect(rotated_result.detections.size() == 1 &&
               rotated_result.oriented_detections.size() == 1,
           "有效旋转框应生成一一对应的原始框与外包框");
    if (!rotated_result.detections.empty() &&
        !rotated_result.oriented_detections.empty()) {
        const Detection& envelope = rotated_result.detections[0];
        const OrientedDetection& oriented =
            rotated_result.oriented_detections[0];
        expect(near(envelope.x1, 0.0f) &&
                   near(envelope.y1, 1.0f) &&
                   near(envelope.x2, 1.5f) &&
                   near(envelope.y2, 5.0f),
               "九十度 OBB 外包框或原图边界裁剪错误");
        expect(near(oriented.center_x, 0.5f) &&
                   near(oriented.width, 4.0f) &&
                   near(oriented.height, 2.0f) &&
                   near(oriented.angle_radians, kHalfPi),
               "外包框裁剪不得改写原始 xywhr 旋转几何");
    }
}

void test_scale_and_nms() {
    detector::detail::LetterBoxInfo info;
    info.scale = 0.5f;
    info.pad_x = 0.0f;
    info.pad_y = 25.0f;
    info.orig_w = 200;
    info.orig_h = 100;

    std::vector<Detection> detections = {
        {10.0f, 30.0f, 60.0f, 55.0f, 0.9f, 0},
        {11.0f, 31.0f, 59.0f, 54.0f, 0.8f, 0},
        {11.0f, 31.0f, 59.0f, 54.0f, 0.7f, 1},
    };
    std::vector<Detection> output;
    std::vector<unsigned char> suppressed;
    expect(detector::detail::finalize_detections(
               detections, OutputFormat::CHANNEL_FIRST, 0.5f, 10,
               info, output, suppressed),
           "合法候选框后处理必须成功");
    expect(output.size() == 2,
           "NMS 应抑制同类别重叠框，但保留不同类别框");
    if (!output.empty()) {
        expect(near(output[0].x1, 20.0f) &&
               near(output[0].y1, 10.0f) &&
               near(output[0].x2, 120.0f) &&
               near(output[0].y2, 60.0f),
               "LetterBox 坐标还原公式错误");
    }

    detector::detail::LetterBoxInfo edge_info;
    edge_info.scale = 1.0f;
    edge_info.orig_w = 100;
    edge_info.orig_h = 100;
    std::vector<Detection> edge_candidates = {
        {-100.0f, 0.0f, 10.0f, 10.0f, 0.9f, 0},
        {0.0f, 0.0f, 10.0f, 10.0f, 0.8f, 0},
    };
    expect(detector::detail::finalize_detections(
               edge_candidates, OutputFormat::CHANNEL_FIRST, 0.5f, 10,
               edge_info, output, suppressed),
           "越界候选框后处理必须成功");
    expect(output.size() == 2,
           "越界框必须先 NMS 再裁剪，不能因提前裁剪改变 IoU");

    edge_info.scale = 0.0f;
    expect(!detector::detail::finalize_detections(
               edge_candidates, OutputFormat::CHANNEL_FIRST, 0.5f, 10,
               edge_info, output, suppressed),
           "非法 LetterBox 参数不得伪装成成功空检测");
}

void test_detection_status_names() {
    expect(std::string(DetectionStatusName(DetectionStatus::SUCCESS)) ==
               "SUCCESS",
           "DetectionStatus 应提供稳定可读名称");
    expect(std::string(DetectionStatusName(
               DetectionStatus::POSTPROCESS_FAILED)) ==
               "POSTPROCESS_FAILED",
           "后处理失败状态名称错误");
    expect(std::string(DetectionStatusName(
               DetectionStatus::UNSUPPORTED_TASK)) ==
               "UNSUPPORTED_TASK",
           "不支持任务状态名称错误");
    expect(InferenceProfile{}.status == DetectionStatus::NOT_RUN,
           "默认 profile 状态应为 NOT_RUN");
}

void test_preprocess_contract() {
    cv::Mat bgr(1, 1, CV_8UC3, cv::Scalar(10, 20, 30));
    cv::Mat blob;
    detector::detail::LetterBoxInfo info;
    expect(detector::detail::letterbox(bgr, blob, 1, 1, info),
           "合法 BGR 图像前处理应成功");
    if (!blob.empty()) {
        const float* values = blob.ptr<float>();
        expect(near(values[0], 30.0f / 255.0f) &&
               near(values[1], 20.0f / 255.0f) &&
               near(values[2], 10.0f / 255.0f),
               "前处理必须执行 BGR→RGB 和 CHW 排列");
    }

    cv::Mat invalid;
    expect(!detector::detail::letterbox(invalid, blob, 640, 640, info),
           "空图必须安全失败");

    // 两个像素验证一次循环同时完成 RGB、归一化和 CHW，不能只验证单像素
    // 而漏掉通道平面步长错误。
    cv::Mat two_pixels(1, 2, CV_8UC3);
    two_pixels.at<cv::Vec3b>(0, 0) = cv::Vec3b(10, 20, 30);
    two_pixels.at<cv::Vec3b>(0, 1) = cv::Vec3b(40, 50, 60);
    expect(detector::detail::letterbox(two_pixels, blob, 2, 1, info),
           "两像素前处理应成功");
    if (blob.total() == 6) {
        const float* values = blob.ptr<float>();
        expect(near(values[0], 30.0f / 255.0f) &&
               near(values[1], 60.0f / 255.0f) &&
               near(values[2], 20.0f / 255.0f) &&
               near(values[3], 50.0f / 255.0f) &&
               near(values[4], 10.0f / 255.0f) &&
               near(values[5], 40.0f / 255.0f),
               "融合前处理的 RGB/CHW 平面布局错误");
    }

    cv::Mat resize_buffer;
    cv::Mat reusable_blob;
    cv::Mat larger(2, 4, CV_8UC3, cv::Scalar(1, 2, 3));
    expect(detector::detail::letterbox_reuse(
               larger, reusable_blob, resize_buffer, 2, 2, info),
           "可复用前处理首次调用应成功");
    const unsigned char* first_blob_address = reusable_blob.data;
    const unsigned char* first_resize_address = resize_buffer.data;
    expect(detector::detail::letterbox_reuse(
               larger, reusable_blob, resize_buffer, 2, 2, info),
           "可复用前处理第二次调用应成功");
    expect(reusable_blob.data == first_blob_address &&
           resize_buffer.data == first_resize_address,
           "固定输入尺寸不应重复分配前处理缓冲区");

    cv::Mat prepared_bgr;
    cv::Mat padding_buffer;
    expect(detector::detail::letterbox_bgr_reuse(
               larger, prepared_bgr, resize_buffer, padding_buffer, 2, 2, info),
           "CUDA 路径的 uint8 BGR LetterBox 应成功");
    expect(prepared_bgr.type() == CV_8UC3 &&
               prepared_bgr.cols == 2 && prepared_bgr.rows == 2 &&
               prepared_bgr.at<cv::Vec3b>(0, 0) == cv::Vec3b(1, 2, 3),
           "CUDA 路径必须保留 OpenCV resize 后的 BGR uint8 像素");

    cv::Mat tall(2, 1, CV_8UC3, cv::Scalar(10, 20, 30));
    expect(detector::detail::letterbox_bgr_reuse(
               tall, prepared_bgr, resize_buffer, padding_buffer, 4, 4, info),
           "带填充的 uint8 BGR LetterBox 应成功");
    expect(info.scale == 2.0f && info.pad_x == 1.0f &&
               info.pad_y == 0.0f &&
               prepared_bgr.at<cv::Vec3b>(0, 0) ==
                   cv::Vec3b(114, 114, 114) &&
               prepared_bgr.at<cv::Vec3b>(0, 1) ==
                   cv::Vec3b(10, 20, 30),
           "uint8 BGR LetterBox 的几何和 114 填充值必须与 CPU 路径一致");
}

void test_tensorrt_cache_defaults() {
    const DetectorConfig config;
    expect(config.enable_trt_engine_cache,
           "TensorRT Engine Cache 默认应启用");
    expect(config.enable_trt_timing_cache,
           "TensorRT Timing Cache 默认应启用");
    expect(config.enable_trt_cuda_graph,
           "固定 shape 实时推理默认应启用 TensorRT CUDA Graph");
    expect(config.enable_gpu_preprocess,
           "TensorRT CUDA Graph 默认应启用 CUDA 通道重排与归一化");
    expect(!config.enable_output_fingerprint,
           "原始输出指纹默认必须关闭，避免污染正式推理性能");
    expect(!config.trt_cache_path.empty(),
           "启用 TensorRT 缓存时默认目录不能为空");
}

void test_trt_engine_cache_prefix_isolation() {
    const std::string v12_sha =
        "88112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    const std::string v14_sha =
        "377a670a99887766554433221100ffeeddccbbaa99887766554433221100ffee";
    const std::string v14_upper =
        "377A670A99887766554433221100FFEEDDCCBBAA99887766554433221100FFEE";

    const std::string p12 = detector::detail::trt_engine_cache_prefix_from_sha256(v12_sha);
    const std::string p14 = detector::detail::trt_engine_cache_prefix_from_sha256(v14_sha);
    const std::string p14_upper = detector::detail::trt_engine_cache_prefix_from_sha256(v14_upper);

    expect(p12 == "8811223344556677_", "TRT 引擎缓存前缀必须取 SHA-256 前 16 位十六进制并拼接下划线");
    expect(p14 == "377a670a99887766_", "TRT 引擎缓存前缀必须区分 v14 模型哈希");
    expect(p14_upper == p14, "TRT 引擎缓存前缀必须统一规范为小写十六进制");
    expect(p12 != p14, "同图拓扑的不同模型必须生成不同的 TRT 引擎缓存前缀");
    expect(detector::detail::trt_engine_cache_prefix_from_sha256("").empty(),
           "空 SHA-256 不得生成 TRT 引擎缓存前缀");
    expect(detector::detail::trt_engine_cache_prefix_from_sha256("377a670a9988776").empty(),
           "不足 16 位的 SHA-256 必须拒绝生成前缀");
    expect(detector::detail::trt_engine_cache_prefix_from_sha256(
               "377a670a9988776z0000000000000000").empty(),
           "含非十六进制字符的 SHA-256 必须拒绝生成前缀");
}

void test_bgr_letterbox_preserves_previous_input() {
    cv::Mat full_frame(4, 4, CV_8UC3, cv::Scalar(11, 22, 33));
    full_frame.at<cv::Vec3b>(3, 3) = cv::Vec3b(44, 55, 66);
    const cv::Mat full_frame_before = full_frame.clone();
    cv::Mat narrow_frame(4, 2, CV_8UC3, cv::Scalar(7, 8, 9));
    const cv::Mat narrow_frame_before = narrow_frame.clone();
    cv::Mat prepared_bgr;
    cv::Mat resize_buffer;
    cv::Mat padding_buffer;
    detector::detail::LetterBoxInfo info;

    expect(detector::detail::letterbox_bgr_reuse(
               full_frame, prepared_bgr, resize_buffer, padding_buffer,
               4, 4, info),
           "同目标尺寸的首帧前处理应成功");
    expect(prepared_bgr.data == full_frame.data,
           "无 resize 或 padding 的输入应保留浅引用路径");
    expect(detector::detail::letterbox_bgr_reuse(
               narrow_frame, prepared_bgr, resize_buffer, padding_buffer,
               4, 4, info),
           "同目标尺寸的后续窄帧前处理应成功");
    expect(cv::norm(full_frame, full_frame_before, cv::NORM_INF) == 0.0,
           "后续 padding 写入不得修改上一帧调用方输入的任何字节");
    expect(cv::norm(narrow_frame, narrow_frame_before, cv::NORM_INF) == 0.0,
           "padding 不得修改当前调用方输入");
    expect(info.scale == 1.0f && info.pad_x == 1.0f &&
               info.pad_y == 0.0f && info.orig_w == 2 && info.orig_h == 4 &&
               prepared_bgr.cols == 4 && prepared_bgr.rows == 4,
           "宽2高4输入到4×4目标的几何应保持不变");
    if (prepared_bgr.cols == 4 && prepared_bgr.rows == 4) {
        for (int row = 0; row < 4; ++row) {
            expect(prepared_bgr.at<cv::Vec3b>(row, 0) ==
                       cv::Vec3b(114, 114, 114) &&
                   prepared_bgr.at<cv::Vec3b>(row, 1) ==
                       cv::Vec3b(7, 8, 9) &&
                   prepared_bgr.at<cv::Vec3b>(row, 2) ==
                       cv::Vec3b(7, 8, 9) &&
                   prepared_bgr.at<cv::Vec3b>(row, 3) ==
                       cv::Vec3b(114, 114, 114),
                   "后续窄帧应输出两侧114填充和原始BGR像素");
        }
    }

    // 保留分配的引用，避免 release 后分配器偶然返回同一地址让复用检查假阳性。
    const cv::Mat first_padded_storage = prepared_bgr;
    cv::Mat wide_frame(2, 4, CV_8UC3, cv::Scalar(70, 80, 90));
    const cv::Mat wide_frame_before = wide_frame.clone();
    expect(detector::detail::letterbox_bgr_reuse(
               wide_frame, prepared_bgr, resize_buffer, padding_buffer,
               4, 4, info),
           "连续宽4高2输入的上下padding前处理应成功");
    expect(prepared_bgr.data == first_padded_storage.data,
           "连续不同方向padding必须复用同目标尺寸的分配");
    expect(info.scale == 1.0f && info.pad_x == 0.0f &&
               info.pad_y == 1.0f && info.orig_w == 4 && info.orig_h == 2,
           "宽4高2输入到4×4目标的几何应保持不变");
    if (prepared_bgr.cols == 4 && prepared_bgr.rows == 4) {
        for (int column = 0; column < 4; ++column) {
            expect(prepared_bgr.at<cv::Vec3b>(0, column) ==
                       cv::Vec3b(114, 114, 114) &&
                   prepared_bgr.at<cv::Vec3b>(1, column) ==
                       cv::Vec3b(70, 80, 90) &&
                   prepared_bgr.at<cv::Vec3b>(2, column) ==
                       cv::Vec3b(70, 80, 90) &&
                   prepared_bgr.at<cv::Vec3b>(3, column) ==
                       cv::Vec3b(114, 114, 114),
                   "后续宽帧应输出上下114填充和新BGR像素");
        }
    }

    expect(detector::detail::letterbox_bgr_reuse(
               full_frame, prepared_bgr, resize_buffer, padding_buffer,
               4, 4, info),
           "padding之后恢复同尺寸输入应成功");
    expect(prepared_bgr.data == full_frame.data,
           "恢复无padding输入时仍应返回浅引用");
    expect(detector::detail::letterbox_bgr_reuse(
               wide_frame, prepared_bgr, resize_buffer, padding_buffer,
               4, 4, info),
           "浅引用输入之后再次padding应成功");
    expect(prepared_bgr.data == first_padded_storage.data,
           "无padding帧不得释放先前可复用的padding分配");
    expect(cv::norm(full_frame, full_frame_before, cv::NORM_INF) == 0.0 &&
               cv::norm(narrow_frame, narrow_frame_before, cv::NORM_INF) == 0.0 &&
               cv::norm(wide_frame, wide_frame_before, cv::NORM_INF) == 0.0,
           "交替浅引用和两个方向padding后所有输入字节都应保留");
}

} // namespace

int main() {
    test_output_format_resolution();
    test_channel_first_decode();
    test_anchor_first_objectness_decode();
    test_end_to_end_decode();
    test_end_to_end_class_integer_boundary();
    test_segmentation_extreme_coordinate_clipping();
    test_segmentation_decode_and_mask();
    test_pose_decode_and_keypoints();
    test_obb_decode_and_probabilistic_nms();
    test_scale_and_nms();
    test_preprocess_contract();
    test_bgr_letterbox_preserves_previous_input();
    test_tensorrt_cache_defaults();
    test_trt_engine_cache_prefix_isolation();
    test_detection_status_names();

    if (failures != 0) {
        std::cerr << "Detector 测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "Detector 纯算法测试全部通过。\n";
    return 0;
}
