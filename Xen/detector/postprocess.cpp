#include "detector/postprocess_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>

namespace detector::detail {
namespace {

constexpr int64_t kMinChannelFirstFeatures = 5;
constexpr int64_t kMinAnchorFirstFeatures = 6;
constexpr int64_t kEndToEndFeatures = 6;

} // namespace

bool valid_shape(const std::vector<int64_t>& shape) noexcept {
    return shape.size() == 3 && shape[0] == 1 &&
           shape[1] > 0 && shape[2] > 0;
}

// 浮点先限幅，再转换；INT_MAX 的 float 表示可能已舍入到 2^31。
int bounded_pixel_index(double rounded, int low, int high) noexcept {
    return static_cast<int>(std::clamp(
        rounded, static_cast<double>(low), static_cast<double>(high)));
}

bool finite_box(float x1, float y1, float x2, float y2) noexcept {
    return std::isfinite(x1) && std::isfinite(y1) &&
           std::isfinite(x2) && std::isfinite(y2);
}

bool make_xywh_detection(float cx, float cy, float width, float height,
                         float confidence, int class_id,
                         Detection& detection) noexcept {
    if (!std::isfinite(confidence) || confidence < 0.0f ||
        !finite_box(cx, cy, width, height) ||
        width <= 0.0f || height <= 0.0f) {
        return false;
    }

    detection.x1 = cx - width * 0.5f;
    detection.y1 = cy - height * 0.5f;
    detection.x2 = cx + width * 0.5f;
    detection.y2 = cy + height * 0.5f;
    detection.confidence = confidence;
    detection.class_id = class_id;
    return true;
}

float intersection_over_union(const Detection& a,
                              const Detection& b) noexcept {
    const float left = std::max(a.x1, b.x1);
    const float top = std::max(a.y1, b.y1);
    const float right = std::min(a.x2, b.x2);
    const float bottom = std::min(a.y2, b.y2);
    const float width = std::max(0.0f, right - left);
    const float height = std::max(0.0f, bottom - top);
    const float intersection = width * height;
    const float area_a = std::max(0.0f, a.x2 - a.x1) *
                         std::max(0.0f, a.y2 - a.y1);
    const float area_b = std::max(0.0f, b.x2 - b.x1) *
                         std::max(0.0f, b.y2 - b.y1);
    const float denominator = area_a + area_b - intersection;
    return denominator > 0.0f ? intersection / denominator : 0.0f;
}

void append_xywh(float cx, float cy, float width, float height,
                 float confidence, int class_id,
                 std::vector<Detection>& dets) {
    Detection detection;
    if (make_xywh_detection(cx, cy, width, height,
                            confidence, class_id, detection)) {
        dets.push_back(detection);
    }
}

bool decode_channel_first(const float* data,
                          int64_t features,
                          int64_t anchors,
                          float conf_threshold,
                          std::vector<Detection>& dets) {
    const int64_t class_count = features - 4;
    if (class_count <= 0) return false;

    const size_t initial_reserve = std::min<size_t>(
        static_cast<size_t>(anchors), 256U);
    if (dets.capacity() < dets.size() + initial_reserve) {
        dets.reserve(dets.size() + initial_reserve);
    }
    for (int64_t anchor = 0; anchor < anchors; ++anchor) {
        float best_confidence = -std::numeric_limits<float>::infinity();
        int best_class = -1;
        for (int64_t class_index = 0; class_index < class_count; ++class_index) {
            // [B, 4+C, A] 是按 feature 平面连续存储，不能把单个 anchor
            // 误当成连续的 4+C 个 float。
            const float confidence = data[(4 + class_index) * anchors + anchor];
            if (std::isfinite(confidence) && confidence > best_confidence) {
                best_confidence = confidence;
                best_class = static_cast<int>(class_index);
            }
        }
        if (best_class < 0 || best_confidence < conf_threshold) continue;

        append_xywh(data[anchor],
                    data[anchors + anchor],
                    data[2 * anchors + anchor],
                    data[3 * anchors + anchor],
                    best_confidence,
                    best_class,
                    dets);
    }
    return true;
}

bool decode_anchor_first_objectness(const float* data,
                                    int64_t anchors,
                                    int64_t features,
                                    float conf_threshold,
                                    std::vector<Detection>& dets) {
    const int64_t class_count = features - 5;
    if (class_count <= 0) return false;

    const size_t initial_reserve = std::min<size_t>(
        static_cast<size_t>(anchors), 256U);
    if (dets.capacity() < dets.size() + initial_reserve) {
        dets.reserve(dets.size() + initial_reserve);
    }
    for (int64_t anchor = 0; anchor < anchors; ++anchor) {
        const float* row = data + anchor * features;
        const float objectness = row[4];
        if (!std::isfinite(objectness) || objectness <= 0.0f) continue;

        float best_probability = -std::numeric_limits<float>::infinity();
        int best_class = -1;
        for (int64_t class_index = 0; class_index < class_count; ++class_index) {
            const float probability = row[5 + class_index];
            if (std::isfinite(probability) && probability > best_probability) {
                best_probability = probability;
                best_class = static_cast<int>(class_index);
            }
        }
        if (best_class < 0) continue;

        const float confidence = objectness * best_probability;
        if (!std::isfinite(confidence) || confidence < conf_threshold) continue;
        append_xywh(row[0], row[1], row[2], row[3],
                    confidence, best_class, dets);
    }
    return true;
}

bool decode_end_to_end(const float* data,
                       int64_t detections,
                       float conf_threshold,
                       std::vector<Detection>& dets) {
    const size_t initial_reserve = std::min<size_t>(
        static_cast<size_t>(detections), 256U);
    if (dets.capacity() < dets.size() + initial_reserve) {
        dets.reserve(dets.size() + initial_reserve);
    }
    for (int64_t index = 0; index < detections; ++index) {
        const float* row = data + index * kEndToEndFeatures;
        const float confidence = row[4];
        const float class_value = row[5];
        if (!std::isfinite(confidence) || confidence < conf_threshold ||
            !std::isfinite(class_value) || class_value < 0.0f ||
            static_cast<double>(class_value) >
                static_cast<double>(std::numeric_limits<int>::max()) ||
            !finite_box(row[0], row[1], row[2], row[3]) ||
            row[2] <= row[0] || row[3] <= row[1]) {
            continue;
        }

        Detection detection;
        detection.x1 = row[0];
        detection.y1 = row[1];
        detection.x2 = row[2];
        detection.y2 = row[3];
        detection.confidence = confidence;
        detection.class_id = static_cast<int>(class_value);
        dets.push_back(detection);
    }
    return true;
}

void nms_into(std::vector<Detection>& candidates,
              float nms_threshold,
              int top_k,
              std::vector<Detection>& output,
              std::vector<unsigned char>& suppressed) {
    output.clear();
    if (candidates.empty() || top_k <= 0) return;
    if (candidates.size() == 1U) {
        output.push_back(candidates[0]);
        return;
    }
    std::sort(candidates.begin(), candidates.end(),
        [](const Detection& a, const Detection& b) {
            return a.confidence > b.confidence;
        });

    suppressed.assign(candidates.size(), 0U);
    output.reserve(std::min(
        candidates.size(), static_cast<size_t>(top_k)));
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i] != 0U) continue;
        output.push_back(candidates[i]);
        if (static_cast<int>(output.size()) >= top_k) break;

        for (size_t j = i + 1; j < candidates.size(); ++j) {
            if (suppressed[j] == 0U &&
                candidates[j].class_id == candidates[i].class_id &&
                intersection_over_union(candidates[i], candidates[j]) >
                    nms_threshold) {
                suppressed[j] = 1U;
            }
        }
    }
}

bool valid_letterbox(const LetterBoxInfo& info) noexcept {
    return info.scale > 0.0f && std::isfinite(info.scale) &&
           info.orig_w > 0 && info.orig_h > 0;
}

bool scale_detection(const Detection& input,
                     const LetterBoxInfo& info,
                     Detection& output) noexcept {
    if (!valid_letterbox(info)) return false;

    const float max_x = static_cast<float>(info.orig_w);
    const float max_y = static_cast<float>(info.orig_h);
    const float inverse_scale = 1.0f / info.scale;
    output = input;
    output.x1 = std::clamp(
        (input.x1 - info.pad_x) * inverse_scale, 0.0f, max_x);
    output.y1 = std::clamp(
        (input.y1 - info.pad_y) * inverse_scale, 0.0f, max_y);
    output.x2 = std::clamp(
        (input.x2 - info.pad_x) * inverse_scale, 0.0f, max_x);
    output.y2 = std::clamp(
        (input.y2 - info.pad_y) * inverse_scale, 0.0f, max_y);
    return finite_box(output.x1, output.y1, output.x2, output.y2) &&
           output.x2 > output.x1 && output.y2 > output.y1;
}

float bilinear_sample(const std::vector<float>& values,
                      int width, int height,
                      float x, float y) noexcept {
    x = std::clamp(x, 0.0f, static_cast<float>(width - 1));
    y = std::clamp(y, 0.0f, static_cast<float>(height - 1));
    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float wx = x - static_cast<float>(x0);
    const float wy = y - static_cast<float>(y0);
    const float top = values[static_cast<size_t>(y0) * width + x0] *
            (1.0f - wx) +
        values[static_cast<size_t>(y0) * width + x1] * wx;
    const float bottom = values[static_cast<size_t>(y1) * width + x0] *
            (1.0f - wx) +
        values[static_cast<size_t>(y1) * width + x1] * wx;
    return top * (1.0f - wy) + bottom * wy;
}

float bilinear_sample_binary_roi(
        const std::vector<std::uint8_t>& values,
        int full_width,
        int left,
        int top,
        int width,
        int height,
        float x,
        float y) noexcept {
    x = std::clamp(x, 0.0f, static_cast<float>(width - 1));
    y = std::clamp(y, 0.0f, static_cast<float>(height - 1));
    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float wx = x - static_cast<float>(x0);
    const float wy = y - static_cast<float>(y0);
    const auto value = [&](int sample_x, int sample_y) {
        return static_cast<float>(
            values[static_cast<size_t>(top + sample_y) * full_width +
                   left + sample_x]);
    };
    const float top_value = value(x0, y0) * (1.0f - wx) +
        value(x1, y0) * wx;
    const float bottom_value = value(x0, y1) * (1.0f - wx) +
        value(x1, y1) * wx;
    return top_value * (1.0f - wy) + bottom_value * wy;
}


bool resolve_output_format(const std::vector<int64_t>& shape,
                           OutputFormat requested,
                           OutputFormat& resolved) noexcept {
    if (!valid_shape(shape)) return false;

    const int64_t rows = shape[1];
    const int64_t columns = shape[2];
    const auto matches = [&](OutputFormat format) {
        switch (format) {
            case OutputFormat::CHANNEL_FIRST:
                return rows >= kMinChannelFirstFeatures;
            case OutputFormat::ANCHOR_FIRST_OBJECTNESS:
                return columns >= kMinAnchorFirstFeatures;
            case OutputFormat::END_TO_END:
                return columns == kEndToEndFeatures;
            case OutputFormat::AUTO:
                return false;
        }
        return false;
    };

    if (requested != OutputFormat::AUTO) {
        if (!matches(requested)) return false;
        resolved = requested;
        return true;
    }

    // [B,N,6] 与单类别 raw head 在 shape 上完全相同，候选数量不是可靠
    // 契约。没有 metadata 或显式配置时必须失败关闭，禁止按 N 猜测。
    if (columns == kEndToEndFeatures) {
        return false;
    }
    if (rows < columns && matches(OutputFormat::CHANNEL_FIRST)) {
        resolved = OutputFormat::CHANNEL_FIRST;
        return true;
    }
    if (rows > columns && matches(OutputFormat::ANCHOR_FIRST_OBJECTNESS)) {
        resolved = OutputFormat::ANCHOR_FIRST_OBJECTNESS;
        return true;
    }
    return false;
}

bool decode_output(const float* data,
                   const std::vector<int64_t>& shape,
                   OutputFormat format,
                   float conf_threshold,
                   std::vector<Detection>& dets) noexcept {
    if (!data || !valid_shape(shape) ||
        !std::isfinite(conf_threshold) || conf_threshold < 0.0f ||
        conf_threshold > 1.0f) {
        return false;
    }

    try {
        switch (format) {
            case OutputFormat::CHANNEL_FIRST:
                return decode_channel_first(data, shape[1], shape[2],
                                            conf_threshold, dets);
            case OutputFormat::ANCHOR_FIRST_OBJECTNESS:
                return decode_anchor_first_objectness(data, shape[1], shape[2],
                                                      conf_threshold, dets);
            case OutputFormat::END_TO_END:
                if (shape[2] != kEndToEndFeatures) return false;
                return decode_end_to_end(data, shape[1], conf_threshold, dets);
            case OutputFormat::AUTO:
                return false;
        }
    } catch (...) {
        dets.clear();
        return false;
    }
    return false;
}

bool resolve_segmentation_contract(
        const std::vector<int64_t>& prediction_shape,
        const std::vector<int64_t>& prototype_shape,
        OutputFormat requested,
        SegmentationContract& contract) noexcept {
    contract = {};
    if (requested != OutputFormat::AUTO &&
        requested != OutputFormat::CHANNEL_FIRST) {
        return false;
    }
    if (prediction_shape.size() != 3 || prediction_shape[0] != 1 ||
        prediction_shape[1] <= 0 || prediction_shape[2] <= 0 ||
        prototype_shape.size() != 4 || prototype_shape[0] != 1 ||
        prototype_shape[1] <= 0 || prototype_shape[2] <= 0 ||
        prototype_shape[3] <= 0) {
        return false;
    }

    const int64_t mask_channels = prototype_shape[1];
    const int64_t features = prediction_shape[1];
    if (mask_channels > std::numeric_limits<int64_t>::max() - 4 ||
        features <= 4 + mask_channels) {
        return false;
    }

    contract.class_count = features - 4 - mask_channels;
    contract.mask_channels = mask_channels;
    contract.anchors = prediction_shape[2];
    contract.prototype_height = prototype_shape[2];
    contract.prototype_width = prototype_shape[3];
    return contract.class_count > 0;
}

bool decode_segmentation_output(
        const float* prediction_data,
        const std::vector<int64_t>& prediction_shape,
        const SegmentationContract& contract,
        float conf_threshold,
        std::vector<SegmentationCandidate>& candidates) noexcept {
    if (!prediction_data || prediction_shape.size() != 3 ||
        prediction_shape[0] != 1 ||
        prediction_shape[1] !=
            4 + contract.class_count + contract.mask_channels ||
        prediction_shape[2] != contract.anchors ||
        contract.class_count <= 0 || contract.mask_channels <= 0 ||
        contract.anchors <= 0 || !std::isfinite(conf_threshold) ||
        conf_threshold < 0.0f || conf_threshold > 1.0f) {
        return false;
    }

    try {
        candidates.reserve(
            candidates.size() + static_cast<size_t>(contract.anchors));
        for (int64_t anchor = 0; anchor < contract.anchors; ++anchor) {
            float best_confidence =
                -std::numeric_limits<float>::infinity();
            int best_class = -1;
            for (int64_t class_index = 0;
                 class_index < contract.class_count; ++class_index) {
                const float confidence = prediction_data[
                    (4 + class_index) * contract.anchors + anchor];
                if (std::isfinite(confidence) &&
                    confidence > best_confidence) {
                    best_confidence = confidence;
                    best_class = static_cast<int>(class_index);
                }
            }
            if (best_class < 0 || best_confidence < conf_threshold) continue;

            SegmentationCandidate candidate;
            if (!make_xywh_detection(
                    prediction_data[anchor],
                    prediction_data[contract.anchors + anchor],
                    prediction_data[2 * contract.anchors + anchor],
                    prediction_data[3 * contract.anchors + anchor],
                    best_confidence, best_class,
                    candidate.detection)) {
                continue;
            }
            candidate.anchor_index = anchor;
            candidates.push_back(candidate);
        }
        return true;
    } catch (...) {
        candidates.clear();
        return false;
    }
}

bool resolve_pose_contract(
        const std::vector<int64_t>& prediction_shape,
        OutputFormat requested,
        int64_t keypoint_count,
        int64_t keypoint_dimensions,
        PoseContract& contract) noexcept {
    contract = {};
    if ((requested != OutputFormat::AUTO &&
         requested != OutputFormat::CHANNEL_FIRST) ||
        prediction_shape.size() != 3 || prediction_shape[0] != 1 ||
        prediction_shape[1] <= 0 || prediction_shape[2] <= 0 ||
        keypoint_count <= 0 ||
        (keypoint_dimensions != 2 && keypoint_dimensions != 3) ||
        keypoint_count > std::numeric_limits<int64_t>::max() /
            keypoint_dimensions) {
        return false;
    }

    const int64_t keypoint_features =
        keypoint_count * keypoint_dimensions;
    if (keypoint_features > std::numeric_limits<int64_t>::max() - 4 ||
        prediction_shape[1] <= 4 + keypoint_features) {
        return false;
    }

    contract.class_count =
        prediction_shape[1] - 4 - keypoint_features;
    contract.keypoint_count = keypoint_count;
    contract.keypoint_dimensions = keypoint_dimensions;
    contract.anchors = prediction_shape[2];
    return contract.class_count > 0;
}

bool decode_pose_output(
        const float* prediction_data,
        const std::vector<int64_t>& prediction_shape,
        const PoseContract& contract,
        float conf_threshold,
        std::vector<PoseCandidate>& candidates) noexcept {
    if (!prediction_data || prediction_shape.size() != 3 ||
        prediction_shape[0] != 1 ||
        contract.keypoint_count <= 0 ||
        (contract.keypoint_dimensions != 2 &&
         contract.keypoint_dimensions != 3) ||
        contract.keypoint_count > std::numeric_limits<int64_t>::max() /
            contract.keypoint_dimensions ||
        prediction_shape[1] !=
            4 + contract.class_count +
                contract.keypoint_count * contract.keypoint_dimensions ||
        prediction_shape[2] != contract.anchors ||
        contract.class_count <= 0 || contract.anchors <= 0 ||
        !std::isfinite(conf_threshold) || conf_threshold < 0.0f ||
        conf_threshold > 1.0f) {
        return false;
    }

    try {
        candidates.reserve(
            candidates.size() + static_cast<size_t>(contract.anchors));
        for (int64_t anchor = 0; anchor < contract.anchors; ++anchor) {
            float best_confidence =
                -std::numeric_limits<float>::infinity();
            int best_class = -1;
            for (int64_t class_index = 0;
                 class_index < contract.class_count; ++class_index) {
                const float confidence = prediction_data[
                    (4 + class_index) * contract.anchors + anchor];
                if (std::isfinite(confidence) &&
                    confidence > best_confidence) {
                    best_confidence = confidence;
                    best_class = static_cast<int>(class_index);
                }
            }
            if (best_class < 0 || best_confidence < conf_threshold) continue;

            PoseCandidate candidate;
            if (!make_xywh_detection(
                    prediction_data[anchor],
                    prediction_data[contract.anchors + anchor],
                    prediction_data[2 * contract.anchors + anchor],
                    prediction_data[3 * contract.anchors + anchor],
                    best_confidence, best_class,
                    candidate.detection)) {
                continue;
            }
            candidate.anchor_index = anchor;
            candidates.push_back(candidate);
        }
        return true;
    } catch (...) {
        candidates.clear();
        return false;
    }
}

bool resolve_obb_contract(
        const std::vector<int64_t>& prediction_shape,
        OutputFormat requested,
        ObbContract& contract) noexcept {
    contract = {};
    if ((requested != OutputFormat::AUTO &&
         requested != OutputFormat::CHANNEL_FIRST) ||
        prediction_shape.size() != 3 || prediction_shape[0] != 1 ||
        prediction_shape[1] <= 5 || prediction_shape[2] <= 0) {
        return false;
    }
    contract.class_count = prediction_shape[1] - 5;
    contract.anchors = prediction_shape[2];
    return contract.class_count > 0;
}

bool decode_obb_output(
        const float* prediction_data,
        const std::vector<int64_t>& prediction_shape,
        const ObbContract& contract,
        float conf_threshold,
        std::vector<ObbCandidate>& candidates) noexcept {
    if (!prediction_data || prediction_shape.size() != 3 ||
        prediction_shape[0] != 1 ||
        prediction_shape[1] != 5 + contract.class_count ||
        prediction_shape[2] != contract.anchors ||
        contract.class_count <= 0 || contract.anchors <= 0 ||
        !std::isfinite(conf_threshold) || conf_threshold < 0.0f ||
        conf_threshold > 1.0f) {
        return false;
    }

    try {
        candidates.reserve(
            candidates.size() + static_cast<size_t>(contract.anchors));
        const int64_t angle_feature = 4 + contract.class_count;
        for (int64_t anchor = 0; anchor < contract.anchors; ++anchor) {
            float best_confidence =
                -std::numeric_limits<float>::infinity();
            int best_class = -1;
            for (int64_t class_index = 0;
                 class_index < contract.class_count; ++class_index) {
                const float confidence = prediction_data[
                    (4 + class_index) * contract.anchors + anchor];
                if (std::isfinite(confidence) &&
                    confidence > best_confidence) {
                    best_confidence = confidence;
                    best_class = static_cast<int>(class_index);
                }
            }
            if (best_class < 0 || best_confidence < conf_threshold) continue;

            const float center_x = prediction_data[anchor];
            const float center_y =
                prediction_data[contract.anchors + anchor];
            const float width =
                prediction_data[2 * contract.anchors + anchor];
            const float height =
                prediction_data[3 * contract.anchors + anchor];
            const float angle = prediction_data[
                angle_feature * contract.anchors + anchor];
            if (!std::isfinite(center_x) || !std::isfinite(center_y) ||
                !std::isfinite(width) || !std::isfinite(height) ||
                !std::isfinite(angle) || width <= 0.0f ||
                height <= 0.0f) {
                continue;
            }

            ObbCandidate candidate;
            candidate.detection.center_x = center_x;
            candidate.detection.center_y = center_y;
            candidate.detection.width = width;
            candidate.detection.height = height;
            candidate.detection.angle_radians = angle;
            candidate.detection.confidence = best_confidence;
            candidate.detection.class_id = best_class;
            candidates.push_back(candidate);
        }
        return true;
    } catch (...) {
        candidates.clear();
        return false;
    }
}

void nms(std::vector<Detection>& dets,
         float nms_threshold,
         int top_k) noexcept {
    if (dets.empty()) return;
    if (!std::isfinite(nms_threshold) || nms_threshold < 0.0f ||
        nms_threshold > 1.0f || top_k <= 0) {
        dets.clear();
        return;
    }

    try {
        std::vector<Detection> output;
        std::vector<unsigned char> suppressed;
        output.reserve(std::min(dets.size(), static_cast<size_t>(top_k)));
        suppressed.reserve(dets.size());
        nms_into(dets, nms_threshold, top_k, output, suppressed);
        dets = std::move(output);
    } catch (...) {
        dets.clear();
    }
}

bool finalize_detections(std::vector<Detection>& candidates,
                         OutputFormat format,
                         float nms_threshold,
                         int top_k,
                         const LetterBoxInfo& info,
                         std::vector<Detection>& output,
                         std::vector<unsigned char>& suppressed) noexcept {
    output.clear();
    if (top_k <= 0 || !std::isfinite(nms_threshold) ||
        nms_threshold < 0.0f || nms_threshold > 1.0f) {
        return false;
    }

    try {
        if (format == OutputFormat::END_TO_END) {
            const size_t count = std::min(
                candidates.size(), static_cast<size_t>(top_k));
            if (candidates.size() > count) {
                std::partial_sort(
                    candidates.begin(), candidates.begin() + count,
                    candidates.end(),
                    [](const Detection& a, const Detection& b) {
                        return a.confidence > b.confidence;
                    });
            }
            output.assign(candidates.begin(), candidates.begin() + count);
        } else {
            nms_into(candidates, nms_threshold, top_k, output, suppressed);
        }

        return scale_detections(output, info);
    } catch (...) {
        output.clear();
        return false;
    }
}

bool scale_detections(std::vector<Detection>& dets,
                      const LetterBoxInfo& info) noexcept {
    if (!valid_letterbox(info)) {
        dets.clear();
        return false;
    }

    size_t valid_count = 0;
    for (const Detection& detection : dets) {
        Detection scaled;
        if (scale_detection(detection, info, scaled)) {
            dets[valid_count++] = scaled;
        }
    }
    dets.resize(valid_count);
    return true;
}

} // namespace detector::detail
