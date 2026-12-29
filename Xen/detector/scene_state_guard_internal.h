#ifndef XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H
#define XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H

#include "detector/detector.h"

#include <cmath>
#include <cstdint>
#include <vector>
#include <opencv2/core.hpp>

namespace detector::detail {

// 轻量闪光白屏状态感知守卫（零额外推理，320x320 按 16px 网格采样 400 像素，耗时 < 5us）：
// 仅在画面几乎全白且极低方差（排除明亮天空、雪地图或含暗部人物轮廓的正常高亮场景）时判定白屏，
// 用于在吃全白闪光弹瞬间自动抑制 Aim/Trigger 的白屏噪点或残留幽灵框。
inline constexpr int kFlashbangGridStep = 16;
inline constexpr std::uint8_t kFlashbangBrightChannelMin = 235;
inline constexpr float kFlashbangMinMeanLuma = 242.0f;
inline constexpr float kFlashbangMinBrightRatio = 0.92f;
inline constexpr float kFlashbangMaxLumaStddev = 14.0f;

struct SceneStateMetrics {
    bool evaluated = false;
    bool flashbang_whiteout = false;
    float mean_luma = 0.0f;
    float luma_stddev = 0.0f;
    float bright_pixel_ratio = 0.0f;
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

    for (int y = step_y / 2; y < bgr_image.rows; y += step_y) {
        const auto* row = bgr_image.ptr<cv::Vec3b>(y);
        for (int x = step_x / 2; x < bgr_image.cols; x += step_x) {
            const cv::Vec3b& px = row[x];
            const double b = static_cast<double>(px[0]);
            const double g = static_cast<double>(px[1]);
            const double r = static_cast<double>(px[2]);
            const double luma = 0.114 * b + 0.587 * g + 0.299 * r;
            sum_luma += luma;
            sum_sq += luma * luma;
            if (px[0] >= kFlashbangBrightChannelMin &&
                px[1] >= kFlashbangBrightChannelMin &&
                px[2] >= kFlashbangBrightChannelMin) {
                ++bright_count;
            }
            ++count;
        }
    }
    if (count <= 0) return metrics;

    const double mean = sum_luma / static_cast<double>(count);
    const double var = std::max(0.0, (sum_sq / static_cast<double>(count)) - mean * mean);
    const double stddev = std::sqrt(var);
    const double bright_ratio = static_cast<double>(bright_count) / static_cast<double>(count);

    metrics.evaluated = true;
    metrics.sampled_pixels = count;
    metrics.mean_luma = static_cast<float>(mean);
    metrics.luma_stddev = static_cast<float>(stddev);
    metrics.bright_pixel_ratio = static_cast<float>(bright_ratio);
    metrics.flashbang_whiteout =
        metrics.mean_luma >= kFlashbangMinMeanLuma &&
        metrics.bright_pixel_ratio >= kFlashbangMinBrightRatio &&
        metrics.luma_stddev <= kFlashbangMaxLumaStddev;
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

} // namespace detector::detail

#endif // XEN_DETECTOR_SCENE_STATE_GUARD_INTERNAL_H
