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
// 近景贴墙/箱体/立柱/酒桶/门缝无头假身体框守卫（ROI 无量纲几何）：
// 仅拦截无同阵营头框的近景静态背景假框：
//   1. conf < 0.85 且 宽 > 25% ROI 且 高 > 65% ROI（贴墙砖面、A区三箱迷彩捆绑带等）；
//   2. conf < 0.85 且 高 > 85% ROI（贯通整高 ROI 的拱门石柱/箱体金属立柱/木箱竖棱等）；
//   3. conf < 0.65 且 宽 > 17% ROI 且 高 > 52% ROI（香蕉道石墙角、A二楼楼梯墙、酒窖木桶架、自行车铁桶等）；
//   4. conf < 0.80 且 高 > 18% ROI 且 高宽比 h/w > 5.0（极细长无头外墙石柱、灯柱、远古遗迹匪口墙边、商店门缝阴影等）；
//   5. conf < 0.70 且 宽 > 1.15 * 高（无头横躺尸体、矮箱子、垃圾桶等扁平静态假框）；
// 放行伴随同阵营头框或高置信度的真实贴脸/门洞/蹲姿敌人。
inline constexpr float kTallHeadlessBodyMinWidthRatio = 0.25f;
inline constexpr float kTallHeadlessBodyMinHeightRatio = 0.65f;
inline constexpr float kFullSpanHeadlessBodyMinHeightRatio = 0.85f;
inline constexpr float kGiantHeadlessBodyMaxConfidence = 0.85f;
inline constexpr float kMidLowConfHeadlessBodyMinWidthRatio = 0.17f;
inline constexpr float kMidLowConfHeadlessBodyMinHeightRatio = 0.52f;
inline constexpr float kMidLowConfHeadlessBodyMaxConfidence = 0.65f;
inline constexpr float kThinPillarHeadlessBodyMinHeightRatio = 0.18f;
inline constexpr float kThinPillarHeadlessBodyMinAspectRatio = 5.0f;
inline constexpr float kThinPillarHeadlessBodyMaxConfidence = 0.80f;
inline constexpr float kFlatHeadlessBodyMinWidthRatio = 0.16f;
inline constexpr float kFlatHeadlessBodyMinWidthOverHeight = 1.45f;
inline constexpr float kFlatHeadlessBodyMaxConfidence = 0.60f;
inline constexpr float kExtremeFlatHeadlessBodyMinWidthRatio = 0.14f;
inline constexpr float kExtremeFlatHeadlessBodyMinWidthOverHeight = 1.85f;
inline constexpr float kExtremeFlatHeadlessBodyMaxConfidence = 0.68f;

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

inline bool has_associated_same_faction_head(
        const Detection& body,
        std::size_t body_index,
        std::span<const Detection> detections,
        std::span<const int> head_class_ids,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids,
        float min_head_confidence = 0.0f) noexcept {
    const float body_h = body.y2 - body.y1;
    if (!(body_h > 0.0f)) return false;
    for (std::size_t i = 0; i < detections.size(); ++i) {
        if (i == body_index) continue;
        const Detection& head = detections[i];
        if (!class_id_in_list(head_class_ids, head.class_id)) continue;
        if (!finite_positive_box(head)) continue;
        if (!std::isfinite(head.confidence) || head.confidence < min_head_confidence) continue;
        if (!same_faction_classes(head.class_id, body.class_id, ct_class_ids, t_class_ids)) {
            continue;
        }
        const float hcx = (head.x1 + head.x2) * 0.5f;
        const float hcy = (head.y1 + head.y2) * 0.5f;
        if (hcx >= body.x1 && hcx <= body.x2 &&
            hcy >= body.y1 - 0.10f * body_h && hcy <= body.y1 + 0.50f * body_h) {
            return true;
        }
    }
    return false;
}

// 过滤近距离贴墙/箱体/立柱产生的无头中低置信高大假身体框，保留带同阵营头框或高置信度贴脸真敌。
inline bool is_giant_phantom_body(
        const Detection& box,
        std::size_t index,
        std::span<const Detection> detections,
        std::span<const int> person_class_ids,
        std::span<const int> head_class_ids,
        std::span<const int> ct_class_ids,
        std::span<const int> t_class_ids,
        int roi_width,
        int roi_height,
        float min_head_confidence = 0.0f) noexcept {
    if (roi_width <= 0 || roi_height <= 0) return false;
    if (!class_id_in_list(person_class_ids, box.class_id)) return false;
    if (!finite_positive_box(box)) return false;
    if (!std::isfinite(box.confidence) || box.confidence >= kGiantHeadlessBodyMaxConfidence) {
        return false;
    }
    const float width = box.x2 - box.x1;
    const float height = box.y2 - box.y1;
    const float roi_w = static_cast<float>(roi_width);
    const float roi_h = static_cast<float>(roi_height);
    const bool tall_wide_background =
        width > kTallHeadlessBodyMinWidthRatio * roi_w &&
        height > kTallHeadlessBodyMinHeightRatio * roi_h;
    const bool full_span_vertical_strip =
        height > kFullSpanHeadlessBodyMinHeightRatio * roi_h;
    const bool mid_low_conf_background =
        box.confidence < kMidLowConfHeadlessBodyMaxConfidence &&
        width > kMidLowConfHeadlessBodyMinWidthRatio * roi_w &&
        height > kMidLowConfHeadlessBodyMinHeightRatio * roi_h;
    const bool thin_vertical_pillar =
        box.confidence < kThinPillarHeadlessBodyMaxConfidence &&
        height > kThinPillarHeadlessBodyMinHeightRatio * roi_h &&
        height > kThinPillarHeadlessBodyMinAspectRatio * width;
    const bool flat_corpse_or_prop =
        (box.confidence < kFlatHeadlessBodyMaxConfidence &&
         width > kFlatHeadlessBodyMinWidthRatio * roi_w &&
         width > kFlatHeadlessBodyMinWidthOverHeight * height) ||
        (box.confidence < kExtremeFlatHeadlessBodyMaxConfidence &&
         width > kExtremeFlatHeadlessBodyMinWidthRatio * roi_w &&
         width > kExtremeFlatHeadlessBodyMinWidthOverHeight * height);
    if (!tall_wide_background && !full_span_vertical_strip &&
        !mid_low_conf_background && !thin_vertical_pillar &&
        !flat_corpse_or_prop) {
        return false;
    }
    return !has_associated_same_faction_head(
        box, index, detections, head_class_ids, ct_class_ids, t_class_ids,
        min_head_confidence);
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
        std::vector<Detection>* raw_detections_out = nullptr,
        float min_head_confidence = 0.0f) {
    if (detections.empty() || roi_width <= 0 || roi_height <= 0 ||
        (head_class_ids.empty() && person_class_ids.empty())) {
        return 0;
    }
    const float roi_w = static_cast<float>(roi_width);
    const float roi_h = static_cast<float>(roi_height);
    const float roi_area = roi_w * roi_h;
    bool any_oversized_head = false;
    bool any_oversized_body = false;
    for (const Detection& box : detections) {
        if (!finite_positive_box(box)) continue;
        const float w = box.x2 - box.x1;
        const float h = box.y2 - box.y1;
        if (class_id_in_list(head_class_ids, box.class_id)) {
            if (w > kMaxHeadBoxRoiDimensionRatio * roi_w ||
                h > kMaxHeadBoxRoiDimensionRatio * roi_h ||
                (w * h) > kMaxHeadBoxRoiAreaRatio * roi_area) {
                any_oversized_head = true;
            }
        } else if (class_id_in_list(person_class_ids, box.class_id)) {
            if (std::isfinite(box.confidence) && box.confidence < kGiantHeadlessBodyMaxConfidence &&
                ((w > kTallHeadlessBodyMinWidthRatio * roi_w &&
                  h > kTallHeadlessBodyMinHeightRatio * roi_h) ||
                 h > kFullSpanHeadlessBodyMinHeightRatio * roi_h ||
                 (box.confidence < kMidLowConfHeadlessBodyMaxConfidence &&
                  w > kMidLowConfHeadlessBodyMinWidthRatio * roi_w &&
                  h > kMidLowConfHeadlessBodyMinHeightRatio * roi_h) ||
                 (box.confidence < kThinPillarHeadlessBodyMaxConfidence &&
                  h > kThinPillarHeadlessBodyMinHeightRatio * roi_h &&
                  h > kThinPillarHeadlessBodyMinAspectRatio * w) ||
                 (box.confidence < kFlatHeadlessBodyMaxConfidence &&
                  w > kFlatHeadlessBodyMinWidthRatio * roi_w &&
                  w > kFlatHeadlessBodyMinWidthOverHeight * h) ||
                 (box.confidence < kExtremeFlatHeadlessBodyMaxConfidence &&
                  w > kExtremeFlatHeadlessBodyMinWidthRatio * roi_w &&
                  w > kExtremeFlatHeadlessBodyMinWidthOverHeight * h))) {
                any_oversized_body = true;
            }
        }
    }
    if (!any_oversized_head && !any_oversized_body) return 0;

    std::array<std::uint8_t, 128> stack_remove{};
    std::vector<std::uint8_t> heap_remove;
    const auto remove_matching = [&](auto&& predicate, bool& raw_saved) -> std::uint32_t {
        std::uint8_t* remove_flags = stack_remove.data();
        if (detections.size() > stack_remove.size()) {
            heap_remove.assign(detections.size(), 0);
            remove_flags = heap_remove.data();
        } else {
            std::fill_n(remove_flags, detections.size(), static_cast<std::uint8_t>(0));
        }
        std::uint32_t stage_filtered = 0;
        for (std::size_t i = 0; i < detections.size(); ++i) {
            if (predicate(detections[i], i)) {
                remove_flags[i] = 1;
                ++stage_filtered;
            }
        }
        if (stage_filtered == 0) return 0;
        if (raw_detections_out && !raw_saved) {
            *raw_detections_out = detections;
            raw_saved = true;
        }
        std::size_t write_index = 0;
        for (std::size_t i = 0; i < detections.size(); ++i) {
            if (!remove_flags[i]) {
                if (write_index != i) detections[write_index] = detections[i];
                ++write_index;
            }
        }
        detections.resize(write_index);
        return stage_filtered;
    };

    // 两阶段过滤：先清除孤立幻影头框，再在剩余检测上清除无头巨型假身体框，
    // 防止幻影头框反过来保护同位置幻影身体框。
    bool raw_saved = false;
    std::uint32_t total_filtered = 0;
    if (any_oversized_head) {
        total_filtered += remove_matching(
            [&](const Detection& box, std::size_t idx) {
                return is_giant_phantom_head(
                    box, idx, detections, person_class_ids, head_class_ids,
                    ct_class_ids, t_class_ids, roi_width, roi_height,
                    min_body_confidence);
            },
            raw_saved);
    }
    if (any_oversized_body && !detections.empty()) {
        total_filtered += remove_matching(
            [&](const Detection& box, std::size_t idx) {
                return is_giant_phantom_body(
                    box, idx, detections, person_class_ids, head_class_ids,
                    ct_class_ids, t_class_ids, roi_width, roi_height,
                    min_head_confidence);
            },
            raw_saved);
    }
    return total_filtered;
}

} // namespace detector::detail

#endif
