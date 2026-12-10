#ifndef XEN_DETECTOR_HEAD_GEOMETRY_GUARD_INTERNAL_H
#define XEN_DETECTOR_HEAD_GEOMETRY_GUARD_INTERNAL_H

#include "detector/detector.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace detector::detail {

inline constexpr float kMaxHeadBoxRoiDimensionRatio = 0.45f;
inline constexpr float kMaxHeadBoxRoiAreaRatio = 0.20f;

inline bool class_id_in_list(std::span<const int> ids, int class_id) noexcept {
    return std::find(ids.begin(), ids.end(), class_id) != ids.end();
}

inline bool finite_positive_box(const Detection& box) noexcept {
    return std::isfinite(box.x1) && std::isfinite(box.y1) &&
        std::isfinite(box.x2) && std::isfinite(box.y2) &&
        box.x2 > box.x1 && box.y2 > box.y1;
}

inline bool same_faction_classes(
        int head_class_id,
        int body_class_id,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids) noexcept {
    if (ct_class_ids.empty() && t_class_ids.empty()) return true;
    const bool head_ct = class_id_in_list(ct_class_ids, head_class_id);
    const bool head_t = class_id_in_list(t_class_ids, head_class_id);
    const bool body_ct = class_id_in_list(ct_class_ids, body_class_id);
    const bool body_t = class_id_in_list(t_class_ids, body_class_id);
    if (head_ct || head_t) {
        return (head_ct && body_ct) || (head_t && body_t);
    }
    return !body_ct && !body_t;
}

inline bool has_containing_same_faction_body(
        const Detection& head,
        std::size_t head_index,
        std::span<const Detection> detections,
        std::span<const int> person_class_ids,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids,
        float min_body_confidence = 0.0f) noexcept {
    const float head_area = (head.x2 - head.x1) * (head.y2 - head.y1);
    for (std::size_t i = 0; i < detections.size(); ++i) {
        if (i == head_index) continue;
        const Detection& body = detections[i];
        if (!class_id_in_list(person_class_ids, body.class_id)) continue;
        if (!finite_positive_box(body)) continue;
        if (!std::isfinite(body.confidence) || body.confidence < min_body_confidence) continue;
        if (!same_faction_classes(head.class_id, body.class_id, ct_class_ids, t_class_ids)) {
            continue;
        }
        const float body_area = (body.x2 - body.x1) * (body.y2 - body.y1);
        if (!(body_area > head_area)) continue;
        if (body.x1 <= head.x1 && body.y1 <= head.y1 &&
            body.x2 >= head.x2 && body.y2 >= head.y2) {
            return true;
        }
    }
    return false;
}

// 过滤覆盖大片背景的孤立幻影头框，保留被更大同阵营身体框包容的极近距离真头框。
inline bool is_giant_phantom_head(
        const Detection& box,
        std::size_t index,
        std::span<const Detection> detections,
        std::span<const int> person_class_ids,
        std::span<const int> head_class_ids,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids,
        int roi_width,
        int roi_height,
        float min_body_confidence = 0.0f) noexcept {
    if (roi_width <= 0 || roi_height <= 0) return false;
    if (!class_id_in_list(head_class_ids, box.class_id)) return false;
    if (!finite_positive_box(box)) return false;
    const float width = box.x2 - box.x1;
    const float height = box.y2 - box.y1;
    const float roi_w = static_cast<float>(roi_width);
    const float roi_h = static_cast<float>(roi_height);
    const float roi_area = roi_w * roi_h;
    const bool oversized =
        width > kMaxHeadBoxRoiDimensionRatio * roi_w ||
        height > kMaxHeadBoxRoiDimensionRatio * roi_h ||
        (width * height) > kMaxHeadBoxRoiAreaRatio * roi_area;
    if (!oversized) return false;
    return !has_containing_same_faction_body(
        box, index, detections, person_class_ids, ct_class_ids, t_class_ids,
        min_body_confidence);
}

inline std::uint32_t filter_giant_phantom_heads_in_place(
        std::vector<Detection>& detections,
        std::span<const int> person_class_ids,
        std::span<const int> head_class_ids,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids,
        int roi_width,
        int roi_height,
        float min_body_confidence = 0.0f,
        std::vector<Detection>* raw_detections_out = nullptr) {
    if (detections.empty() || roi_width <= 0 || roi_height <= 0 || head_class_ids.empty()) {
        return 0;
    }
    const float roi_w = static_cast<float>(roi_width);
    const float roi_h = static_cast<float>(roi_height);
    const float roi_area = roi_w * roi_h;
    bool any_oversized = false;
    for (const Detection& box : detections) {
        if (!class_id_in_list(head_class_ids, box.class_id) || !finite_positive_box(box)) continue;
        const float w = box.x2 - box.x1;
        const float h = box.y2 - box.y1;
        if (w > kMaxHeadBoxRoiDimensionRatio * roi_w ||
            h > kMaxHeadBoxRoiDimensionRatio * roi_h ||
            (w * h) > kMaxHeadBoxRoiAreaRatio * roi_area) {
            any_oversized = true;
            break;
        }
    }
    if (!any_oversized) return 0;

    std::array<std::uint8_t, 128> stack_remove{};
    std::vector<std::uint8_t> heap_remove;
    std::uint8_t* remove_flags = stack_remove.data();
    if (detections.size() > stack_remove.size()) {
        heap_remove.assign(detections.size(), 0);
        remove_flags = heap_remove.data();
    }

    std::uint32_t filtered_count = 0;
    for (std::size_t i = 0; i < detections.size(); ++i) {
        if (is_giant_phantom_head(
                detections[i], i, detections, person_class_ids, head_class_ids,
                ct_class_ids, t_class_ids, roi_width, roi_height, min_body_confidence)) {
            remove_flags[i] = 1;
            ++filtered_count;
        }
    }
    if (filtered_count == 0) return 0;
    if (raw_detections_out) {
        *raw_detections_out = detections;
    }

    std::size_t write_index = 0;
    for (std::size_t i = 0; i < detections.size(); ++i) {
        if (!remove_flags[i]) {
            if (write_index != i) detections[write_index] = detections[i];
            ++write_index;
        }
    }
    detections.resize(write_index);
    return filtered_count;
}

} // namespace detector::detail

#endif
