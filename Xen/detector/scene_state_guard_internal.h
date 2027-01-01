#ifndef XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H
#define XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H

#include "detector/detector.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include <opencv2/core.hpp>

namespace detector::detail {

// 轻量场景状态感知守卫（零额外推理，320x320 按 16px 网格采样 400 像素，耗时 < 5us）：
// 1. 全白闪光白屏态：几乎全白且极低方差（排除明亮天空/含暗部轮廓），清空全部检测框；
// 2. 浓烟盲区遮挡态：大面积低饱和灰雾且极低方差（排除高对比灰墙），仅抑制低置信噪声框，
//    高置信清晰敌人完整放行；
// 3. 火焰强光比例：仅作轻量诊断透出（molotov_glare_ratio）。
inline constexpr int kFlashbangGridStep = 16;
inline constexpr std::uint8_t kFlashbangBrightChannelMin = 235;
inline constexpr float kFlashbangMinMeanLuma = 242.0f;
inline constexpr float kFlashbangMinBrightRatio = 0.92f;
inline constexpr float kFlashbangMaxLumaStddev = 14.0f;

inline constexpr int kSmokeMaxChannelSpread = 18;
inline constexpr float kSmokeMinLuma = 65.0f;
inline constexpr float kSmokeMaxLuma = 220.0f;
inline constexpr float kSmokeMinLowSatRatio = 0.94f;
inline constexpr float kSmokeMaxLumaStddev = 16.0f;
inline constexpr float kSmokeLowConfSuppressThreshold = 0.55f;

inline constexpr std::uint8_t kMolotovMinR = 190;
inline constexpr int kMolotovMinRBDelta = 75;
inline constexpr std::uint8_t kMolotovMinG = 60;
inline constexpr float kMolotovGlareLogThreshold = 0.25f;

inline constexpr int kGsiFlashWhiteoutMin = 200;
inline constexpr int kGsiSmokeOccludedMin = 150;

// 可选 GSI 本地玩家环境提示（仅当快照身份匹配、玩家存活且未过期时 valid=true）。
struct GsiSceneHints {
    bool valid = false;
    bool has_flashed = false;
    bool has_smoked = false;
    int flashed = 0;
    int smoked = 0;
    int burning = 0;
};

struct SceneStateMetrics {
    bool evaluated = false;
    bool flashbang_whiteout = false;
    bool dense_smoke_occluded = false;
    float mean_luma = 0.0f;
    float luma_stddev = 0.0f;
    float bright_pixel_ratio = 0.0f;
    float low_sat_gray_ratio = 0.0f;
    float molotov_glare_ratio = 0.0f;
    std::uint32_t smoke_suppressed_count = 0;
    int sampled_pixels = 0;
};

inline SceneStateMetrics evaluate_scene_state(const cv::Mat& bgr_image) noexcept {
    SceneStateMetrics metrics;
    if (bgr_image.empty() || bgr_image.type() != CV_8UC3 ||
        bgr_image.rows < kFlashbangGridStep || bgr_image.cols < kFlashbangGridStep) {
        return metrics;
    }

    const int step_y = std::max(1, kFlashbangGridStep);
    const int step_x = std::max(1, kFlashbangGridStep);
    double sum_luma = 0.0;
    double sum_sq = 0.0;
    int count = 0;
    int bright_count = 0;
    int low_sat_gray_count = 0;
    int molotov_count = 0;

    for (int y = step_y / 2; y < bgr_image.rows; y += step_y) {
        const auto* row = bgr_image.ptr<cv::Vec3b>(y);
        for (int x = step_x / 2; x < bgr_image.cols; x += step_x) {
            const cv::Vec3b& px = row[x];
            const std::uint8_t b8 = px[0];
            const std::uint8_t g8 = px[1];
            const std::uint8_t r8 = px[2];
            const double b = static_cast<double>(b8);
            const double g = static_cast<double>(g8);
            const double r = static_cast<double>(r8);
            const double luma = 0.114 * b + 0.587 * g + 0.299 * r;
            sum_luma += luma;
            sum_sq += luma * luma;
            if (b8 >= kFlashbangBrightChannelMin &&
                g8 >= kFlashbangBrightChannelMin &&
                r8 >= kFlashbangBrightChannelMin) {
                ++bright_count;
            }
            const int max_ch = std::max({static_cast<int>(b8), static_cast<int>(g8), static_cast<int>(r8)});
            const int min_ch = std::min({static_cast<int>(b8), static_cast<int>(g8), static_cast<int>(r8)});
            if (max_ch - min_ch <= kSmokeMaxChannelSpread) {
                ++low_sat_gray_count;
            }
            if (r8 >= kMolotovMinR &&
                static_cast<int>(r8) - static_cast<int>(b8) >= kMolotovMinRBDelta &&
                g8 >= kMolotovMinG) {
                ++molotov_count;
            }
            ++count;
        }
    }
    if (count <= 0) return metrics;

    const double mean = sum_luma / static_cast<double>(count);
    const double var = std::max(0.0, (sum_sq / static_cast<double>(count)) - mean * mean);
    const double stddev = std::sqrt(var);
    const double bright_ratio = static_cast<double>(bright_count) / static_cast<double>(count);
    const double low_sat_ratio = static_cast<double>(low_sat_gray_count) / static_cast<double>(count);
    const double molotov_ratio = static_cast<double>(molotov_count) / static_cast<double>(count);

    metrics.evaluated = true;
    metrics.sampled_pixels = count;
    metrics.mean_luma = static_cast<float>(mean);
    metrics.luma_stddev = static_cast<float>(stddev);
    metrics.bright_pixel_ratio = static_cast<float>(bright_ratio);
    metrics.low_sat_gray_ratio = static_cast<float>(low_sat_ratio);
    metrics.molotov_glare_ratio = static_cast<float>(molotov_ratio);
    metrics.flashbang_whiteout =
        metrics.mean_luma >= kFlashbangMinMeanLuma &&
        metrics.bright_pixel_ratio >= kFlashbangMinBrightRatio &&
        metrics.luma_stddev <= kFlashbangMaxLumaStddev;
    metrics.dense_smoke_occluded =
        !metrics.flashbang_whiteout &&
        metrics.low_sat_gray_ratio >= kSmokeMinLowSatRatio &&
        metrics.mean_luma >= kSmokeMinLuma &&
        metrics.mean_luma <= kSmokeMaxLuma &&
        metrics.luma_stddev <= kSmokeMaxLumaStddev;
    return metrics;
}

inline bool suppress_flashbang_whiteout_detections(
        const cv::Mat& bgr_image,
        std::vector<Detection>& detections,
        SceneStateMetrics* metrics_out = nullptr) noexcept {
    const SceneStateMetrics metrics = evaluate_scene_state(bgr_image);
    if (metrics_out) *metrics_out = metrics;
    if (!metrics.flashbang_whiteout) return false;
    detections.clear();
    return true;
}

inline bool apply_scene_state_guard(
        const cv::Mat& bgr_image,
        std::vector<Detection>& detections,
        SceneStateMetrics* metrics_out = nullptr,
        const GsiSceneHints& gsi_hints = {}) noexcept {
    SceneStateMetrics metrics = evaluate_scene_state(bgr_image);
    if (gsi_hints.valid) {
        if (gsi_hints.has_flashed) {
            if (gsi_hints.flashed >= kGsiFlashWhiteoutMin) {
                metrics.flashbang_whiteout = true;
            } else if (gsi_hints.flashed == 0) {
                // GSI 明确确认未致盲时防止亮白墙/天空误触发视觉白屏清框。
                metrics.flashbang_whiteout = false;
            }
        }
        // 仅在身处烟内时增强抑制；smoked == 0 不关闭视觉浓烟守卫（站在烟外直视烟墙时 GSI 仍为 0）。
        if (!metrics.flashbang_whiteout && gsi_hints.has_smoked && gsi_hints.smoked >= kGsiSmokeOccludedMin) {
            metrics.dense_smoke_occluded = true;
        }
    }
    bool modified = false;
    if (metrics.flashbang_whiteout) {
        if (!detections.empty()) {
            detections.clear();
        }
        modified = true;
    } else if (metrics.dense_smoke_occluded) {
        const auto old_size = detections.size();
        std::erase_if(detections, [](const Detection& d) noexcept {
            return d.confidence < kSmokeLowConfSuppressThreshold;
        });
        metrics.smoke_suppressed_count = static_cast<std::uint32_t>(old_size - detections.size());
        modified = metrics.smoke_suppressed_count > 0;
    }
    if (metrics_out) *metrics_out = metrics;
    return modified;
}

} // namespace detector::detail

#endif // XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H
