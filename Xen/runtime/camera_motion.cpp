#include "runtime/camera_motion_internal.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <opencv2/imgproc.hpp>

namespace runtime::detail {
namespace {
constexpr double kMinimumGrayDeviation = 1.0;
constexpr double kMinimumPhaseResponse = 0.5;
constexpr double kPatchAgreementRoiRatio = 0.5 / 320.0;

bool intersects(const Detection& detection, const cv::Rect& patch) noexcept {
    // 不可信框不能作为“此处没有前景”的依据；不限类别或置信度。
    if (!std::isfinite(detection.x1) || !std::isfinite(detection.y1) ||
        !std::isfinite(detection.x2) || !std::isfinite(detection.y2) ||
        detection.x1 >= detection.x2 || detection.y1 >= detection.y2) {
        return true;
    }
    return std::max<double>(detection.x1, patch.x) <
               std::min<double>(detection.x2, patch.x + patch.width) &&
           std::max<double>(detection.y1, patch.y) <
               std::min<double>(detection.y2, patch.y + patch.height);
}

bool has_texture(const cv::Mat& gray) {
    cv::Scalar mean, deviation;
    cv::meanStdDev(gray, mean, deviation);
    return deviation[0] >= kMinimumGrayDeviation;
}
} // namespace

void CameraMotionEstimator::reset() noexcept {
    initialized_ = false;
    previous_sequence_ = 0;
    previous_at_ = {};
    if (++epoch_ == 0) ++epoch_;
}

CameraMotionMeasurement CameraMotionEstimator::observe(
    const CapturedFrame& captured, const AimFrame& frame,
    bool clock_reset) noexcept {
    const auto started = std::chrono::steady_clock::now();
    CameraMotionMeasurement result;
    auto& motion = result.motion;
    motion.sequence = frame.sequence;
    motion.captured_at = frame.captured_at;
    const auto finish = [&]() {
        result.observation_epoch = epoch_;
        motion.observation_epoch = epoch_;
        result.elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        return result;
    };
    try {
        if (clock_reset) reset();
        if (captured.storage != CapturedFrameStorage::CPU_BGR) {
            reset();
            motion.status = AimBackgroundMotionStatus::UNSUPPORTED;
            return finish();
        }
        const std::array<double, 8> geometry{
            static_cast<double>(captured.width),
            static_cast<double>(captured.height),
            static_cast<double>(captured.source_width),
            static_cast<double>(captured.source_height),
            captured.roi_x, captured.roi_y,
            captured.source_pixels_per_pixel_x,
            captured.source_pixels_per_pixel_y};
        if (captured.bgr.empty() || captured.bgr.type() != CV_8UC3 ||
            captured.bgr.cols != captured.width ||
            captured.bgr.rows != captured.height ||
            captured.width < 16 || captured.height < 16 ||
            captured.source_width <= 0 || captured.source_height <= 0 ||
            frame.roi_width != captured.width || frame.roi_height != captured.height ||
            !std::all_of(geometry.begin(), geometry.end(),
                         [](double value) { return std::isfinite(value); }) ||
            captured.source_pixels_per_pixel_x <= 0.0 ||
            captured.source_pixels_per_pixel_y <= 0.0 ||
            frame.source_pixels_per_roi_pixel_x !=
                static_cast<float>(captured.source_pixels_per_pixel_x) ||
            frame.source_pixels_per_roi_pixel_y !=
                static_cast<float>(captured.source_pixels_per_pixel_y)) {
            reset();
            motion.status = AimBackgroundMotionStatus::INVALID_GEOMETRY;
            return finish();
        }
        const auto expected_at = captured.timing.source_time_timing_valid
            ? captured.timing.source_time_at : captured.timing.captured_at;
        if (frame.sequence == 0 || frame.sequence != captured.timing.sequence ||
            frame.captured_at == std::chrono::steady_clock::time_point{} ||
            frame.captured_at != expected_at ||
            (initialized_ && (frame.sequence <= previous_sequence_ ||
                              frame.captured_at <= previous_at_))) {
            reset();
            motion.status = AimBackgroundMotionStatus::INVALID_PAIR;
            return finish();
        }
        motion.status = AimBackgroundMotionStatus::WARMING;
        if (initialized_ && geometry != geometry_) {
            reset();
            motion.status = AimBackgroundMotionStatus::INVALID_GEOMETRY;
        }
        if (initialized_ &&
            (captured.timing.source_time_timing_valid != previous_source_time_valid_ ||
             captured.timing.source_clock_session_id != previous_source_session_ ||
             captured.timing.source_time_basis != previous_source_basis_)) {
            reset();
        }
        std::array<cv::Rect, kPatchCount> patches{};
        const int cell_width = captured.width / static_cast<int>(kGridCols);
        const int cell_height = captured.height / static_cast<int>(kGridRows);
        for (std::size_t row = 0; row < kGridRows; ++row) {
            for (std::size_t col = 0; col < kGridCols; ++col) {
                patches[row * kGridCols + col] = cv::Rect(
                    static_cast<int>(col) * cell_width,
                    static_cast<int>(row) * cell_height,
                    cell_width, cell_height);
            }
        }
        cv::cvtColor(captured.bgr, current_gray_, cv::COLOR_BGR2GRAY);
        std::array<bool, kPatchCount> foreground{};
        for (std::size_t index = 0; index < kPatchCount; ++index) {
            foreground[index] = std::any_of(
                frame.detections.begin(), frame.detections.end(),
                [&](const Detection& detection) {
                    return intersects(detection, patches[index]);
                });
        }
        if (initialized_) {
            motion.previous_sequence = previous_sequence_;
            motion.previous_captured_at = previous_at_;
            if (window_.size() != patches[0].size()) {
                cv::createHanningWindow(window_, patches[0].size(), CV_32F);
            }
            struct PatchShift {
                double dx = 0.0;
                double dy = 0.0;
                double response = 0.0;
            };
            std::vector<PatchShift> candidates;
            candidates.reserve(kPatchCount);
            int clean_cells = 0;
            int textured_cells = 0;
            for (std::size_t index = 0; index < kPatchCount; ++index) {
                if (foreground[index] || previous_foreground_[index]) continue;
                ++clean_cells;
                const cv::Mat prev_patch = previous_gray_(patches[index]);
                const cv::Mat curr_patch = current_gray_(patches[index]);
                if (!has_texture(prev_patch) || !has_texture(curr_patch)) continue;
                ++textured_cells;
                // phaseCorrelate 可能原地乘窗，每对都从未加窗灰度重建。
                prev_patch.convertTo(previous_float_, CV_32F);
                curr_patch.convertTo(current_float_, CV_32F);
                double response = 0.0;
                cv::Point2d shift = cv::phaseCorrelate(
                    previous_float_, current_float_, window_, &response);
                if (std::isfinite(response) &&
                    response >= kMinimumPhaseResponse &&
                    std::isfinite(shift.x) &&
                    std::isfinite(shift.y) &&
                    std::fabs(shift.x) < cell_width * 0.5 &&
                    std::fabs(shift.y) < cell_height * 0.5) {
                    // 相同灰度输入的观测位移严格为零，避免加窗相关的浮点残差携带虚假方向。
                    if (cv::norm(prev_patch, curr_patch, cv::NORM_INF) == 0.0) {
                        shift = cv::Point2d{};
                    }
                    candidates.push_back({shift.x, shift.y, response});
                }
            }
            if (clean_cells < 2) {
                motion.status = AimBackgroundMotionStatus::FOREGROUND;
            } else if (textured_cells < 2) {
                motion.status = AimBackgroundMotionStatus::LOW_TEXTURE;
            } else if (candidates.size() < 2) {
                motion.status = AimBackgroundMotionStatus::INCONSISTENT;
            } else {
                const auto median_of = [](std::vector<double>& values) {
                    std::sort(values.begin(), values.end());
                    const std::size_t n = values.size();
                    return (n % 2 == 1)
                        ? values[n / 2]
                        : 0.5 * (values[n / 2 - 1] + values[n / 2]);
                };
                std::vector<double> xs;
                std::vector<double> ys;
                xs.reserve(candidates.size());
                ys.reserve(candidates.size());
                for (const auto& c : candidates) {
                    xs.push_back(c.dx);
                    ys.push_back(c.dy);
                }
                const double med_x = median_of(xs);
                const double med_y = median_of(ys);
                const double agreement = std::max(
                    std::min(captured.width, captured.height) * kPatchAgreementRoiRatio,
                    0.20 * std::hypot(med_x, med_y));
                std::vector<PatchShift> inliers;
                inliers.reserve(candidates.size());
                double max_disagreement = 0.0;
                for (const auto& c : candidates) {
                    const double err_x = std::fabs(c.dx - med_x);
                    const double err_y = std::fabs(c.dy - med_y);
                    max_disagreement = std::max({max_disagreement, err_x, err_y});
                    if (err_x <= agreement && err_y <= agreement) {
                        inliers.push_back(c);
                    }
                }
                motion.disagreement_roi_pixels = static_cast<float>(max_disagreement);
                motion.usable_patch_count = static_cast<int>(inliers.size());
                if (inliers.size() >= 2 && inliers.size() * 2 > candidates.size()) {
                    double sum_dx = 0.0;
                    double min_resp = inliers[0].response;
                    for (const auto& c : inliers) {
                        sum_dx += c.dx;
                        min_resp = std::min(min_resp, c.response);
                    }
                    motion.min_response = static_cast<float>(min_resp);
                    motion.dx_roi_pixels = static_cast<float>(
                        sum_dx / static_cast<double>(inliers.size()));
                    motion.status = AimBackgroundMotionStatus::VALID;
                } else {
                    motion.status = AimBackgroundMotionStatus::INCONSISTENT;
                }
            }
        }
        // 无效测量也推进图像身份；后续只比较真实相邻消费图，不复用旧位移。
        std::swap(previous_gray_, current_gray_);
        previous_foreground_ = foreground;
        geometry_ = geometry;
        previous_sequence_ = frame.sequence;
        previous_at_ = frame.captured_at;
        previous_source_time_valid_ = captured.timing.source_time_timing_valid;
        previous_source_session_ = captured.timing.source_clock_session_id;
        previous_source_basis_ = captured.timing.source_time_basis;
        initialized_ = true;
        return finish();
    } catch (...) {
        reset();
        motion.status = AimBackgroundMotionStatus::ESTIMATION_FAILED;
        return finish();
    }
}

} // namespace runtime::detail
