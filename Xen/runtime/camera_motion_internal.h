#ifndef RUNTIME_CAMERA_MOTION_INTERNAL_H
#define RUNTIME_CAMERA_MOTION_INTERNAL_H

#include <array>
#include <cstdint>

#include "aim/aim.h"
#include "capture/capture.h"

namespace runtime::detail {

struct CameraMotionMeasurement {
    AimBackgroundMotionX motion;
    std::uint64_t observation_epoch = 0;
    double elapsed_ms = 0.0;
};

// 仅持有自有的小块灰度/频域工作区，不延长 Capture 槽位生命周期。
class CameraMotionEstimator final {
public:
    CameraMotionEstimator() = default;
    CameraMotionEstimator(const CameraMotionEstimator&) = delete;
    CameraMotionEstimator& operator=(const CameraMotionEstimator&) = delete;
    void reset() noexcept;
    void prepare(
        const CapturedFrame& captured, const AimFrame& frame_meta,
        bool clock_reset = false) noexcept;
    CameraMotionMeasurement finalize(
        const std::vector<Detection>& detections) noexcept;
    void discard_prepared() noexcept;
    CameraMotionMeasurement observe(
        const CapturedFrame& captured, const AimFrame& frame,
        bool clock_reset = false) noexcept;

private:
    static constexpr std::size_t kGridCols = 4;
    static constexpr std::size_t kGridRows = 3;
    static constexpr std::size_t kPatchCount = kGridCols * kGridRows;

    struct PreparedPatch {
        cv::Rect rect{};
        bool textured = false;
        bool valid_shift = false;
        double dx = 0.0;
        double dy = 0.0;
        double response = 0.0;
    };

    cv::Mat previous_gray_;
    cv::Mat current_gray_;
    cv::Mat previous_float_;
    cv::Mat current_float_;
    cv::Mat window_;
    std::array<bool, kPatchCount> previous_foreground_{};
    std::array<double, 8> geometry_{};
    std::uint64_t epoch_ = 1;
    std::uint64_t previous_sequence_ = 0;
    std::chrono::steady_clock::time_point previous_at_{};
    bool previous_source_time_valid_ = false;
    std::uint64_t previous_source_session_ = 0;
    SourceTimeBasis previous_source_basis_ = SourceTimeBasis::UNAVAILABLE;
    bool initialized_ = false;

    bool prepared_ready_ = false;
    bool prepared_has_early_result_ = false;
    bool prepared_can_measure_ = false;
    CameraMotionMeasurement prepared_result_{};
    std::array<PreparedPatch, kPatchCount> prepared_patches_{};
    std::array<double, 8> prepared_geometry_{};
    std::uint64_t prepared_sequence_ = 0;
    std::chrono::steady_clock::time_point prepared_at_{};
    bool prepared_source_time_valid_ = false;
    std::uint64_t prepared_source_session_ = 0;
    SourceTimeBasis prepared_source_basis_ = SourceTimeBasis::UNAVAILABLE;
    int prepared_width_ = 0;
    int prepared_height_ = 0;
};

} // namespace runtime::detail

#endif
