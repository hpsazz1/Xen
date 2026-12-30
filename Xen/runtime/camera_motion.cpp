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

// 消除 CS2 开镜瞄准镜贯穿 ROI 中心的静止黑色横竖十字准星线对频域相位相关的零位移钉死污染：
// 仅在检测到中心行/列相对上下左右侧翼存在显著全跨度暗带（>=22 灰度级跌落且暗线均值 < 48）时，
// 在内部灰度工作副本上用紧邻真实背景像素线性插值修补该十字窄带（不触碰原始输入帧，未开镜帧零改动）。
void suppress_scope_crosshair_lines(cv::Mat& gray) noexcept {
    if (gray.rows < 64 || gray.cols < 64 || gray.type() != CV_8UC1) return;
    const int cy = gray.rows / 2;
    const int cx = gray.cols / 2;
    auto row_mean = [&](int r) -> double {
        return cv::mean(gray.row(r))[0];
    };
    auto col_mean = [&](int c) -> double {
        return cv::mean(gray.col(c))[0];
    };
    int best_r = cy;
    double min_r_mean = 255.0;
    for (int r = cy - 2; r <= cy + 2; ++r) {
        const double m = row_mean(r);
        if (m < min_r_mean) { min_r_mean = m; best_r = r; }
    }
    int best_c = cx;
    double min_c_mean = 255.0;
    for (int c = cx - 2; c <= cx + 2; ++c) {
        const double m = col_mean(c);
        if (m < min_c_mean) { min_c_mean = m; best_c = c; }
    }
    const double flank_r = 0.25 * (
        row_mean(cy - 12) + row_mean(cy - 8) + row_mean(cy + 8) + row_mean(cy + 12));
    const double flank_c = 0.25 * (
        col_mean(cx - 12) + col_mean(cx - 8) + col_mean(cx + 8) + col_mean(cx + 12));
    if (min_r_mean < 48.0 && min_c_mean < 52.0 &&
        (flank_r - min_r_mean) >= 22.0 && (flank_c - min_c_mean) >= 22.0) {
        const int r_top = std::max(0, best_r - 3);
        const int r_bot = std::min(gray.rows - 1, best_r + 3);
        for (int r = r_top + 1; r < r_bot; ++r) {
            const float alpha = static_cast<float>(r - r_top) / static_cast<float>(r_bot - r_top);
            const std::uint8_t* top_ptr = gray.ptr<std::uint8_t>(r_top);
            const std::uint8_t* bot_ptr = gray.ptr<std::uint8_t>(r_bot);
            std::uint8_t* dst_ptr = gray.ptr<std::uint8_t>(r);
            for (int x = 0; x < gray.cols; ++x) {
                dst_ptr[x] = static_cast<std::uint8_t>(
                    std::lround((1.0f - alpha) * top_ptr[x] + alpha * bot_ptr[x]));
            }
        }
        const int c_left = std::max(0, best_c - 3);
        const int c_right = std::min(gray.cols - 1, best_c + 3);
        for (int y = 0; y < gray.rows; ++y) {
            std::uint8_t* row_ptr = gray.ptr<std::uint8_t>(y);
            const float lv = static_cast<float>(row_ptr[c_left]);
            const float rv = static_cast<float>(row_ptr[c_right]);
            for (int c = c_left + 1; c < c_right; ++c) {
                const float alpha = static_cast<float>(c - c_left) / static_cast<float>(c_right - c_left);
                row_ptr[c] = static_cast<std::uint8_t>(std::lround((1.0f - alpha) * lv + alpha * rv));
            }
        }
    }
}
} // namespace

void CameraMotionEstimator::reset() noexcept {
    initialized_ = false;
    prepared_ready_ = false;
    prepared_has_early_result_ = false;
    prepared_can_measure_ = false;
    previous_sequence_ = 0;
    previous_at_ = {};
    if (++epoch_ == 0) ++epoch_;
}

void CameraMotionEstimator::discard_prepared() noexcept {
    prepared_ready_ = false;
    prepared_has_early_result_ = false;
    prepared_can_measure_ = false;
    reset();
}

void CameraMotionEstimator::prepare(
    const CapturedFrame& captured, const AimFrame& frame_meta,
    bool clock_reset) noexcept {
    prepared_ready_ = true;
    prepared_has_early_result_ = false;
    prepared_can_measure_ = false;
    prepared_result_ = {};
    auto& motion = prepared_result_.motion;
    motion.sequence = frame_meta.sequence;
    motion.captured_at = frame_meta.captured_at;
    const auto finish_early = [&]() {
        prepared_result_.observation_epoch = epoch_;
        motion.observation_epoch = epoch_;
        prepared_has_early_result_ = true;
        prepared_ready_ = true;
    };
    try {
        if (clock_reset) reset();
        if (captured.storage != CapturedFrameStorage::CPU_BGR) {
            reset();
            motion.status = AimBackgroundMotionStatus::UNSUPPORTED;
            finish_early();
            return;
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
            frame_meta.roi_width != captured.width || frame_meta.roi_height != captured.height ||
            !std::all_of(geometry.begin(), geometry.end(),
                         [](double value) { return std::isfinite(value); }) ||
            captured.source_pixels_per_pixel_x <= 0.0 ||
            captured.source_pixels_per_pixel_y <= 0.0 ||
            frame_meta.source_pixels_per_roi_pixel_x !=
                static_cast<float>(captured.source_pixels_per_pixel_x) ||
            frame_meta.source_pixels_per_roi_pixel_y !=
                static_cast<float>(captured.source_pixels_per_pixel_y)) {
            reset();
            motion.status = AimBackgroundMotionStatus::INVALID_GEOMETRY;
            finish_early();
            return;
        }
        const auto expected_at = captured.timing.source_time_timing_valid
            ? captured.timing.source_time_at : captured.timing.captured_at;
        if (frame_meta.sequence == 0 || frame_meta.sequence != captured.timing.sequence ||
            frame_meta.captured_at == std::chrono::steady_clock::time_point{} ||
            frame_meta.captured_at != expected_at ||
            (initialized_ && (frame_meta.sequence <= previous_sequence_ ||
                              frame_meta.captured_at <= previous_at_))) {
            reset();
            motion.status = AimBackgroundMotionStatus::INVALID_PAIR;
            finish_early();
            return;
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
        const int cell_width = captured.width / static_cast<int>(kGridCols);
        const int cell_height = captured.height / static_cast<int>(kGridRows);
        for (std::size_t row = 0; row < kGridRows; ++row) {
            for (std::size_t col = 0; col < kGridCols; ++col) {
                auto& cell = prepared_patches_[row * kGridCols + col];
                cell = {};
                cell.rect = cv::Rect(
                    static_cast<int>(col) * cell_width,
                    static_cast<int>(row) * cell_height,
                    cell_width, cell_height);
            }
        }
        cv::cvtColor(captured.bgr, current_gray_, cv::COLOR_BGR2GRAY);
        suppress_scope_crosshair_lines(current_gray_);
        prepared_geometry_ = geometry;
        prepared_sequence_ = frame_meta.sequence;
        prepared_at_ = frame_meta.captured_at;
        prepared_source_time_valid_ = captured.timing.source_time_timing_valid;
        prepared_source_session_ = captured.timing.source_clock_session_id;
        prepared_source_basis_ = captured.timing.source_time_basis;
        prepared_width_ = captured.width;
        prepared_height_ = captured.height;
        if (initialized_) {
            prepared_can_measure_ = true;
            motion.previous_sequence = previous_sequence_;
            motion.previous_captured_at = previous_at_;
            if (window_.size() != prepared_patches_[0].rect.size()) {
                cv::createHanningWindow(window_, prepared_patches_[0].rect.size(), CV_32F);
            }
            for (std::size_t index = 0; index < kPatchCount; ++index) {
                if (previous_foreground_[index]) continue;
                auto& cell = prepared_patches_[index];
                const cv::Mat prev_patch = previous_gray_(cell.rect);
                const cv::Mat curr_patch = current_gray_(cell.rect);
                if (!has_texture(prev_patch) || !has_texture(curr_patch)) continue;
                cell.textured = true;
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
                    cell.valid_shift = true;
                    cell.dx = shift.x;
                    cell.dy = shift.y;
                    cell.response = response;
                }
            }
        }
        prepared_ready_ = true;
    } catch (...) {
        reset();
        motion.status = AimBackgroundMotionStatus::ESTIMATION_FAILED;
        finish_early();
    }
}

CameraMotionMeasurement CameraMotionEstimator::finalize(
    const std::vector<Detection>& detections) noexcept {
    const auto started = std::chrono::steady_clock::now();
    CameraMotionMeasurement result = prepared_result_;
    const bool ready = prepared_ready_;
    const bool early = prepared_has_early_result_;
    const bool can_measure = prepared_can_measure_;
    prepared_ready_ = false;
    prepared_has_early_result_ = false;
    prepared_can_measure_ = false;
    const auto finish = [&]() {
        result.observation_epoch = epoch_;
        result.motion.observation_epoch = epoch_;
        result.elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        return result;
    };
    if (!ready) {
        result.motion.status = AimBackgroundMotionStatus::ESTIMATION_FAILED;
        return finish();
    }
    if (early) {
        return finish();
    }
    try {
        std::array<bool, kPatchCount> foreground{};
        for (std::size_t index = 0; index < kPatchCount; ++index) {
            foreground[index] = std::any_of(
                detections.begin(), detections.end(),
                [&](const Detection& detection) {
                    return intersects(detection, prepared_patches_[index].rect);
                });
        }
        auto& motion = result.motion;
        if (can_measure) {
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
                const auto& cell = prepared_patches_[index];
                if (!cell.textured) continue;
                ++textured_cells;
                if (cell.valid_shift) {
                    candidates.push_back({cell.dx, cell.dy, cell.response});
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
                    std::min(prepared_width_, prepared_height_) * kPatchAgreementRoiRatio,
                    0.35 * std::hypot(med_x, med_y));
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
        geometry_ = prepared_geometry_;
        previous_sequence_ = prepared_sequence_;
        previous_at_ = prepared_at_;
        previous_source_time_valid_ = prepared_source_time_valid_;
        previous_source_session_ = prepared_source_session_;
        previous_source_basis_ = prepared_source_basis_;
        initialized_ = true;
        return finish();
    } catch (...) {
        reset();
        result.motion.status = AimBackgroundMotionStatus::ESTIMATION_FAILED;
        return finish();
    }
}

CameraMotionMeasurement CameraMotionEstimator::observe(
    const CapturedFrame& captured, const AimFrame& frame,
    bool clock_reset) noexcept {
    const auto started = std::chrono::steady_clock::now();
    prepare(captured, frame, clock_reset);
    auto result = finalize(frame.detections);
    result.elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    return result;
}

} // namespace runtime::detail
