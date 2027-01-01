#ifndef AIM_IMPL_INTERNAL_H
#define AIM_IMPL_INTERNAL_H

#include "aim/aim.h"
#include "aim/aim_config_internal.h"
#include "aim/aim_prediction_internal.h"
#include "aim/human_trajectory_internal.h"
#include "log/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace aim::detail {

struct TrackingControlStage;

// 固定 240 Hz 下 51 个连续观测约覆盖 0.21 秒。窗口长度用于分离短周期
// 人体轮廓形变与轨迹平移，不代表人物速度档位；拟合仍使用真实采集时间。
inline constexpr std::size_t kTrackHorizontalTrendSampleCount = 51;
inline constexpr std::size_t kTrackHorizontalTrendMinimumSampleCount = 5;
inline constexpr std::size_t kTrackHorizontalRawMotionSampleCount = 3;
// 新身份接管的工程候选过渡时间，不代表人类反应或物理到位时间。
inline constexpr float kTargetTransitionSeconds = 0.100f;
inline constexpr float kTrackHorizontalRecentMotionMaximumPredictionRatio = 0.25f;
inline constexpr float kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio = 0.60f;
inline constexpr float kTrackHorizontalTrendChangePointMaximumRoiWidthRatio = 0.02f;
inline constexpr std::size_t kTrackHorizontalTrendChangePointConfirmSampleCount = 3;

inline constexpr float kInvalidAssignmentCost = 1000000.0f;
inline constexpr float kUnmatchedAssignmentCost = 1.05f;
inline constexpr float kSelectedTrackIdentityBias = 0.15f;
inline constexpr float kSelectedTrackAssociationBias = 0.20f;
inline constexpr float kTrackPositionAlphaHigh = 0.72f;
inline constexpr float kTrackPositionAlphaLow = 0.45f;
inline constexpr float kTrackVelocityBetaHigh = 0.10f;
inline constexpr float kTrackVelocityBetaLow = 0.04f;
inline constexpr float kTrackAimShapeAlphaHigh = 0.12f;
inline constexpr float kTrackAimShapeAlphaLow = 0.06f;
inline constexpr float kTrackAimVerticalShapeAlpha = 0.50f;
inline constexpr float kTrackCoherentDeformationMaximumTargetDiagonal = 0.04f;
inline constexpr float kTrackCoherentDeformationMinimumShapeChangeTargetDiagonal = 0.0005f;
inline constexpr float kTrackCoherentDeformationMinimumShapeChangePixels = 0.05f;
inline constexpr float kTrackPartialVisibilityStableEdgeMaximumResidualRatio = 0.25f;
inline constexpr float kTrackPartialVisibilityMaximumWidthRatio = 0.75f;
inline constexpr int kTrackPartialVisibilityConfirmFrames = 3;
inline constexpr int kTrackCoherentDeformationHoldFrames = 10;
inline constexpr float kTrackDeformationVelocityBetaScaleMinimum = 0.08f;
inline constexpr float kTrackDeformationVelocityBetaScaleMaximum = 0.40f;
inline constexpr float kTrackHorizontalVelocityBetaScaleMinimum = 0.02f;
inline constexpr float kTrackHorizontalVelocityBetaScaleMaximum = 1.00f;
inline constexpr float kHorizontalTranslationEvidenceConsistencyMinimum = 0.70f;
inline constexpr float kTrackHorizontalManeuverVelocitySeedGain = 0.15f;
inline constexpr float kTrackHorizontalVelocityAnchorGainPerSecond = 40.0f;
inline constexpr int kTrackHorizontalVelocityIsolationFrames = 5;
inline constexpr int kTrackHorizontalTrendObservationIsolationFrames = 3;
inline constexpr int kTrackHorizontalManeuverFrames = 10;
inline constexpr float kMaxTrackSpeedDiagonalsPerSecond = 6.0f;
inline constexpr float kMaxObservationAgeSeconds = std::chrono::duration<float>(AimFrame::kObservationHorizon).count();
inline constexpr float kControllerFeedforwardObserverGainPerSecond = 20.0f;
inline constexpr float kControllerFeedforwardVelocityScale = 2.00f;
inline constexpr float kControllerMovingHoldBiasMaximumCounts = 0.15f;
inline constexpr float kControllerFeedforwardLeakPerSecond = 1.5f;
inline constexpr float kControllerFeedforwardMaximumCounts = 4.0f;
inline constexpr float kControllerIntegralMinimumErrorPixels = 2.0f;
inline constexpr std::size_t kControllerCommandHistoryCapacity = 64;
inline constexpr float kControllerCommandHistoryMaximumAgeSeconds = 0.10f;
inline constexpr float kControllerPendingCommandResponse = 0.15f;
inline constexpr float kTrackingIntegralGainPerSecond = 12.0f;
inline constexpr float kTrackingIntegralLeakPerSecond = 6.0f;
inline constexpr float kTrackingAntiWindupGainPerSecond = 30.0f;
inline constexpr float kTrackingVerticalIntegralMaximumCounts = 4.0f;
inline constexpr float kTrackingTargetMotionFilterTimeSeconds = 0.008f;
inline constexpr float kTrackingErrorDerivativeFilterTimeSeconds = 0.020f;
inline constexpr float kTrackingErrorDerivativeGainSeconds = 0.002f;
inline constexpr float kPredictionPendingProjectionResponse = 0.12f;
inline constexpr float kPredictionDirectFeedforwardMinimumDeltaSeconds = 0.008f;
inline constexpr float kPredictionDirectFeedforwardScale = 1.10f;
inline constexpr int kPredictionOppositePublicBrakeMaximumFrames = 0;
inline constexpr float kPredictionAdditionalHorizonScale = 1.50f;
inline constexpr float kGeometricProjectionMaximumSeconds = 0.032f;
inline constexpr float kPredictionWorldMotionGainPerSecond = 18.0f;
inline constexpr float kPredictionWorldMotionReleasePerSecond = 120.0f;
inline constexpr float kPredictionOffsetMaximumSlewDiagonalsPerSecond = 1.5f;
inline constexpr float kPredictionPullbackHoldTimeoutSeconds = 0.30f;
inline constexpr int kPredictionStaticReleaseConfirmFrames = 12;
inline constexpr float kPredictionStaticReleaseConfirmSeconds = 12.0f / 240.0f;
inline constexpr float kPredictionWorldMotionMinimumCounts = 0.25f;
inline constexpr float kPredictionHorizontalMotionEstablishmentSeconds = 0.055f;
inline constexpr float kPredictionVerticalMotionEstablishmentSeconds = 0.080f;
inline constexpr int kPredictionEstablishmentLowMotionGraceFrames = 1;
inline constexpr auto kPredictionLeadReentryDuration = std::chrono::milliseconds(40);
inline constexpr auto kPredictionLeadRearmCenteredDuration = std::chrono::milliseconds(50);
inline constexpr float kPredictionLeadRampPerSecond = 50.0f;
inline constexpr float kImmMahalanobisGateChi2 = 16.0f;

struct Observation {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float aim_x = 0.0f;
    float aim_y = 0.0f;
    float aim_ratio_x = 0.5f;
    float aim_ratio_y = 0.5f;
    float confidence = 0.0f;
    bool head_only = false;
    bool aim_from_head = false;
    bool head_aim = false;
};

struct HorizontalTrendHistory {
    std::array<std::chrono::steady_clock::time_point, kTrackHorizontalTrendSampleCount> captured_at{};
    std::array<float, kTrackHorizontalTrendSampleCount> center_x_ratio{};
    std::size_t next = 0;
    std::size_t count = 0;
};

struct HorizontalTrendChangePoint {
    std::array<std::chrono::steady_clock::time_point, kTrackHorizontalTrendChangePointConfirmSampleCount> captured_at{};
    std::array<float, kTrackHorizontalTrendChangePointConfirmSampleCount> center_x_ratio{};
    float side = 0.0f;
    std::size_t count = 0;
};

struct HorizontalRawMotionHistory {
    std::array<float, kTrackHorizontalRawMotionSampleCount> velocity_x{};
    std::size_t next = 0;
    std::size_t count = 0;
};

struct AxisMotionEvidence {
    std::chrono::steady_clock::time_point last_at{};
    float last_position_ratio = 0.0f;
    float consistent_elapsed_seconds = 0.0f;
    float consistent_displacement_ratio = 0.0f;
    float zero_gap_elapsed_seconds = 0.0f;
    float direction = 0.0f;
    bool initialized = false;
};

struct HorizontalDirectionHistory {
    std::array<float, kTrackHorizontalTrendSampleCount> center_x_ratio{};
    std::array<float, kTrackHorizontalTrendSampleCount> center_y_ratio{};
    std::size_t next = 0;
    std::size_t count = 0;
    double travelled_distance_x = 0.0;
    double travelled_distance_y = 0.0;
    AxisMotionEvidence motion_x{};
    AxisMotionEvidence motion_y{};
};

struct CurrentBodyAnchor {
    float x = 0.0f;
    float visible_min_x = 0.0f;
    float visible_max_x = 0.0f;
};

// 双模型交互多模型卡尔曼滤波器（Model 0: 匀速 CV，Model 1: 机动急停/变向），
// 将中心位置与速度状态 (pos, vel) 与检测框宽高形变解耦。
struct AxisImmKalman {
    std::array<float, 2> pos{0.0f, 0.0f};
    std::array<float, 2> vel{0.0f, 0.0f};
    std::array<float, 2> p_pp{16.0f, 16.0f};
    std::array<float, 2> p_pv{0.0f, 0.0f};
    std::array<float, 2> p_vv{400.0f, 900.0f};
    std::array<float, 2> prob{0.75f, 0.25f};
    float innovation_var = 16.0f;
    bool initialized = false;
};

struct Track {
    std::uint64_t id = 0;
    TrackState state = TrackState::TENTATIVE;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float horizontal_reference_x = 0.0f;
    float aim_y = 0.0f;
    float aim_ratio_x = 0.5f;
    float aim_ratio_y = 0.5f;
    float vx = 0.0f;
    float vy = 0.0f;
    float confidence = 0.0f;
    int hits = 0;
    int lost_frames = 0;
    bool predicted = false;
    bool head_only = false;
    bool aim_from_head = false;
    bool head_aim = false;
    float prediction_dt = 1.0f / 240.0f;
    std::chrono::steady_clock::time_point state_at{};
    int head_aim_loss_hold_frames = 0;
    int shape_deformation_x_frames = 0;
    int shape_deformation_y_frames = 0;
    int horizontal_center_trend_frames = 0;
    int partial_visibility_x_frames = 0;
    float partial_visibility_x_side = 0.0f;
    float accepted_partial_visibility_x_width = 0.0f;
    float accepted_partial_visibility_x_side = 0.0f;
    float partial_visibility_x_reference_width = 0.0f;
    int horizontal_velocity_isolation_frames = 0;
    int horizontal_trend_observation_isolation_frames = 0;
    int horizontal_maneuver_frames = 0;
    float horizontal_maneuver_direction = 0.0f;
    float horizontal_translation_evidence_x = 0.0f;
    float horizontal_control_translation_evidence_x = 0.0f;
    float horizontal_raw_left_motion_x = 0.0f;
    float horizontal_raw_right_motion_x = 0.0f;
    float last_observation_x1 = 0.0f;
    float last_observation_x2 = 0.0f;
    float last_observation_aim_x = 0.0f;
    std::chrono::steady_clock::time_point last_observation_at{};
    std::uint64_t last_observation_sequence = 0;
    std::uint64_t last_observation_epoch = 0;
    std::uint64_t raw_previous_sequence = 0;
    std::uint64_t raw_previous_epoch = 0;
    std::chrono::steady_clock::time_point raw_previous_at{};
    bool raw_observation_pair_valid = false;
    bool horizontal_observation_initialized = false;
    bool last_observation_head_only = false;
    bool horizontal_trend_rebuilding_from_partial = false;
    bool partial_visibility_x_recovery_pending = false;
    int pose_deformation_y_frames = 0;
    HorizontalTrendHistory horizontal_trend{};
    HorizontalTrendChangePoint horizontal_trend_change{};
    HorizontalRawMotionHistory horizontal_raw_motion{};
    HorizontalDirectionHistory horizontal_direction{};
    float predicted_motion_x = 0.0f;
    float horizontal_prediction_unsupported_seconds = 0.0f;
    bool matched_observation_valid = false;
    float matched_observation_x1 = 0.0f;
    float matched_observation_y1 = 0.0f;
    float matched_observation_x2 = 0.0f;
    float matched_observation_y2 = 0.0f;
    bool matched_observation_head_only = false;
    bool matched_observation_aim_from_head = false;
    std::optional<CurrentBodyAnchor> current_body_anchor;
    AxisImmKalman imm_x{};
    AxisImmKalman imm_y{};
    float filtered_width = 0.0f;
    float filtered_height = 0.0f;
    float reference_body_height = 0.0f;
    float reference_y1 = 0.0f;
    float reference_body_y2 = 0.0f;
    float reference_body_aspect = 0.0f;
    float collapse_last_height = 0.0f;
    float last_observation_y1 = 0.0f;
    float cumulative_world_y1_drop = 0.0f;
    int collapse_steps = 0;
    int flat_collapse_frames = 0;
    bool collapsed = false;
};

struct IssuedCommand {
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point issued_at{};
    std::chrono::steady_clock::time_point backend_completed_at{};
    float dx_counts = 0.0f;
    float dy_counts = 0.0f;
    bool backend_completed = false;
};

inline bool zero_anchor_command_visible(
        std::chrono::steady_clock::time_point effect,
        std::uint64_t command_sequence, std::chrono::steady_clock::time_point capture,
        std::uint64_t source_sequence, bool zero_delay) noexcept {
    return effect < capture || (effect == capture &&
        (!zero_delay || command_sequence < source_sequence));
}

struct ZeroAnchorHistoryCoverage {
    std::chrono::steady_clock::time_point first_issued_at{};
    std::uint64_t first_sequence = 0;
    std::chrono::steady_clock::time_point evicted_latest_at{};
    std::uint64_t evicted_latest_sequence = 0;
    bool initialized = false;
    bool evicted = false;
};

template<std::size_t Capacity>
bool source_pair_has_proven_zero_commands(const AimFrame& frame, const Track& track,
        float delay_ms, const std::array<IssuedCommand, Capacity>& commands,
        std::size_t next, std::size_t count, const ZeroAnchorHistoryCoverage& coverage) noexcept {
    if (!track.raw_observation_pair_valid ||
        track.raw_previous_epoch != frame.observation_epoch ||
        frame.captured_at <= track.raw_previous_at ||
        track.horizontal_raw_left_motion_x != 0.0f ||
        track.horizontal_raw_right_motion_x != 0.0f ||
        !std::isfinite(delay_ms) || delay_ms < 0.0f || count == 0 || count > Capacity || !coverage.initialized)
        return false;
    const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(delay_ms / 1000.0f));
    if (!zero_anchor_command_visible(coverage.first_issued_at + delay, coverage.first_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f))
        return false;
    if (coverage.evicted && !zero_anchor_command_visible(
            coverage.evicted_latest_at + delay, coverage.evicted_latest_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f))
        return false;
    for (std::size_t offset = 0; offset < count; ++offset) {
        const auto& entry = commands[(next + Capacity - 1U - offset) % Capacity];
        const auto effect = entry.issued_at + delay;
        const bool before = zero_anchor_command_visible(effect, entry.sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f);
        const bool now = zero_anchor_command_visible(effect, entry.sequence,
            frame.captured_at, frame.sequence, delay_ms == 0.0f);
        if (!before && now && entry.dx_counts != 0.0f) return false;
    }
    return true;
}

template<std::size_t Capacity>
std::optional<float> source_pair_command_sum_x(const AimFrame& frame, const Track& track,
        float delay_ms, const std::array<IssuedCommand, Capacity>& commands,
        std::size_t next, std::size_t count, const ZeroAnchorHistoryCoverage& coverage) noexcept {
    if (!track.raw_observation_pair_valid || track.raw_previous_epoch != frame.observation_epoch ||
        frame.captured_at <= track.raw_previous_at || !std::isfinite(delay_ms) || delay_ms < 0.0f ||
        count == 0 || count > Capacity || !coverage.initialized) return std::nullopt;
    const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(delay_ms / 1000.0f));
    if (!zero_anchor_command_visible(coverage.first_issued_at + delay, coverage.first_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f)) return std::nullopt;
    if (coverage.evicted && !zero_anchor_command_visible(coverage.evicted_latest_at + delay,
            coverage.evicted_latest_sequence, track.raw_previous_at, track.raw_previous_sequence,
            delay_ms == 0.0f)) return std::nullopt;
    double sum = 0.0;
    for (std::size_t offset = 0; offset < count; ++offset) {
        const auto& entry = commands[(next + Capacity - 1U - offset) % Capacity];
        const auto effect = entry.issued_at + delay;
        const bool before = zero_anchor_command_visible(effect, entry.sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f);
        const bool now = zero_anchor_command_visible(effect, entry.sequence,
            frame.captured_at, frame.sequence, delay_ms == 0.0f);
        if (!before && now) sum += entry.dx_counts;
    }
    if (!std::isfinite(sum) || std::fabs(sum) > std::numeric_limits<float>::max()) return std::nullopt;
    return static_cast<float>(sum);
}

struct PendingIssuedCommandInventory {
    float net_x = 0.0f;
    float net_y = 0.0f;
    float absolute_x = 0.0f;
    float absolute_y = 0.0f;
    float backend_completed_weighted_x = 0.0f;
    bool has_positive_x = false;
    bool has_negative_x = false;
};

struct HorizontalTrendEstimate {
    bool valid = false;
    float position_ratio = 0.0f;
    float velocity_ratio = 0.0f;
};

bool finite_box(const Detection& detection) noexcept;
bool contains_class(const std::vector<int>& classes, int class_id);
float box_iou(const Track& track, const Observation& observation) noexcept;
float center_distance(float x1, float y1, float x2, float y2) noexcept;
float clamp_delta_seconds(double value) noexcept;
void clamp_vector(float& x, float& y, float maximum) noexcept;
void clamp_tracking_vector_preserving_y(float& x, float& y, float maximum) noexcept;
void clamp_tracking_command_preserving_y(int& x, int& y, float maximum) noexcept;
void clamp_tracking_vector(float& x, float& y, float maximum) noexcept;
void clamp_tracking_command(int& x, int& y, float maximum) noexcept;
void move_vector_toward(float target_x, float target_y, float maximum_delta,
                        float& current_x, float& current_y) noexcept;
float common_edge_motion(float first_residual, float second_residual) noexcept;
void clear_horizontal_trend_change_point(Track& track) noexcept;
void reset_horizontal_trend(Track& track) noexcept;
void append_horizontal_trend(Track& track, std::chrono::steady_clock::time_point captured_at,
                             float center_x_ratio) noexcept;
bool latest_horizontal_trend_center_x_ratio(const Track& track, float& center_x_ratio) noexcept;
HorizontalTrendEstimate estimate_horizontal_trend(
    const Track& track, std::chrono::steady_clock::time_point estimated_at) noexcept;
void reset_horizontal_geometry_history(Track& track) noexcept;
void reset_horizontal_direction_history(Track& track) noexcept;
void update_axis_motion_evidence(AxisMotionEvidence& evidence, float position_ratio,
                                 std::chrono::steady_clock::time_point captured_at) noexcept;
void append_horizontal_direction_history(Track& track, std::chrono::steady_clock::time_point captured_at,
                                         float center_x_ratio, float center_y_ratio,
                                         float motion_center_y_ratio) noexcept;
bool axis_motion_is_consistent_for(const Track& track, bool vertical,
                                   float minimum_seconds, float minimum_displacement_ratio) noexcept;
float horizontal_direction_efficiency(const Track& track) noexcept;
float horizontal_direction_path_share(const Track& track) noexcept;
void append_horizontal_trend_change_candidate(Track& track, float side,
                                            std::chrono::steady_clock::time_point captured_at,
                                            float center_x_ratio) noexcept;
void commit_horizontal_trend_change_point(Track& track) noexcept;
void reset_horizontal_raw_motion(Track& track) noexcept;
void append_horizontal_raw_motion(Track& track, float velocity_x) noexcept;
float median_horizontal_raw_velocity_x(const Track& track) noexcept;
bool latest_two_horizontal_raw_motion_same_direction(const Track& track, float direction) noexcept;
float horizontal_prediction_unsupported_weight(const Track& track, float predicted_velocity_x) noexcept;
float normalized_position(float value, float minimum, float maximum) noexcept;
std::pair<float, float> point_from_ratio(float x1, float y1, float x2, float y2,
                                         float ratio_x, float ratio_y) noexcept;
float current_horizontal_aim_x(const Track& track) noexcept;
std::vector<int> minimum_cost_assignment(const std::vector<std::vector<float>>& costs);

void imm_kalman_init(AxisImmKalman& kf, float pos, float vel = 0.0f) noexcept;
std::pair<float, float> imm_kalman_predict(
    AxisImmKalman& kf, float dt, float q_cv, float q_maneuver) noexcept;
std::pair<float, float> imm_kalman_update(
    AxisImmKalman& kf, float z, float r_var) noexcept;
float imm_kalman_mahalanobis_sq(
    const AxisImmKalman& kf, float z, float r_var) noexcept;

} // namespace aim::detail

struct Aim::Impl {
    explicit Impl(const AimConfig& value) : config(value) {}

    struct ElapsedDwell final {
        ElapsedDwell() noexcept = default;
        ElapsedDwell(const ElapsedDwell&) = delete;
        ElapsedDwell& operator=(const ElapsedDwell&) = delete;
        ElapsedDwell(ElapsedDwell&&) = delete;
        ElapsedDwell& operator=(ElapsedDwell&&) = delete;

        [[nodiscard]] bool observe_qualifying_sample(
                std::chrono::steady_clock::time_point captured_at,
                std::chrono::steady_clock::duration required_duration) noexcept {
            if (!started_) {
                started_ = true;
                started_at_ = captured_at;
                last_captured_at_ = captured_at;
            } else if (captured_at <= last_captured_at_) {
                started_at_ = captured_at;
                last_captured_at_ = captured_at;
                return false;
            } else {
                last_captured_at_ = captured_at;
            }
            return captured_at - started_at_ >= required_duration;
        }

        void reset() noexcept {
            started_ = false;
            started_at_ = {};
            last_captured_at_ = {};
        }

    private:
        bool started_ = false;
        std::chrono::steady_clock::time_point started_at_{};
        std::chrono::steady_clock::time_point last_captured_at_{};
    };

    struct DirectionalElapsedDwell final {
        DirectionalElapsedDwell() noexcept = default;
        DirectionalElapsedDwell(const DirectionalElapsedDwell&) = delete;
        DirectionalElapsedDwell& operator=(const DirectionalElapsedDwell&) = delete;
        DirectionalElapsedDwell(DirectionalElapsedDwell&&) = delete;
        DirectionalElapsedDwell& operator=(DirectionalElapsedDwell&&) = delete;

        [[nodiscard]] bool observe_qualifying_sample(
                std::chrono::steady_clock::time_point captured_at,
                std::chrono::steady_clock::duration required_duration,
                float direction_x,
                float direction_y) noexcept {
            const auto axis_sign = [](float value) {
                return value < 0.0f ? -1 : value > 0.0f ? 1 : 0;
            };
            const int direction_sign_x = axis_sign(direction_x);
            const int direction_sign_y = axis_sign(direction_y);
            constexpr int kAxisX = 1;
            constexpr int kAxisY = 2;
            const int current_axes =
                (direction_sign_x != 0 ? kAxisX : 0) |
                (direction_sign_y != 0 ? kAxisY : 0);
            if (current_axes == 0) {
                reset();
                return false;
            }
            int continuing_axes = 0;
            if ((witness_axes_ & kAxisX) != 0 && direction_sign_x == witness_direction_x_) continuing_axes |= kAxisX;
            if ((witness_axes_ & kAxisY) != 0 && direction_sign_y == witness_direction_y_) continuing_axes |= kAxisY;
            if (witness_axes_ == 0 || continuing_axes == 0) {
                dwell_.reset();
                witness_axes_ = current_axes;
                witness_direction_x_ = direction_sign_x;
                witness_direction_y_ = direction_sign_y;
            } else {
                witness_axes_ = continuing_axes;
            }
            return dwell_.observe_qualifying_sample(captured_at, required_duration);
        }

        void reset() noexcept {
            dwell_.reset();
            witness_axes_ = 0;
            witness_direction_x_ = 0;
            witness_direction_y_ = 0;
        }

    private:
        ElapsedDwell dwell_;
        int witness_axes_ = 0;
        int witness_direction_x_ = 0;
        int witness_direction_y_ = 0;
    };

    struct PredictionLeadTimingState final {
        PredictionLeadTimingState() noexcept = default;
        PredictionLeadTimingState(const PredictionLeadTimingState&) = delete;
        PredictionLeadTimingState& operator=(const PredictionLeadTimingState&) = delete;
        PredictionLeadTimingState(PredictionLeadTimingState&&) = delete;
        PredictionLeadTimingState& operator=(PredictionLeadTimingState&&) = delete;

        DirectionalElapsedDwell delay_candidate;
        ElapsedDwell no_delay_centered;
        DirectionalElapsedDwell no_delay_candidate;

        void reset_no_delay() noexcept {
            no_delay_centered.reset();
            no_delay_candidate.reset();
        }
        void reset() noexcept {
            delay_candidate.reset();
            reset_no_delay();
        }
    };

    AimConfig config;

    // --- TrackerState ---
    struct CollapsedZone {
        float x1 = 0.0f;
        float y1 = 0.0f;
        float x2 = 0.0f;
        float y2 = 0.0f;
        std::chrono::steady_clock::time_point expires_at{};
        float reference_body_height = 0.0f;
        float reference_y1 = 0.0f;
    };
    std::vector<aim::detail::Track> tracks;
    std::vector<CollapsedZone> collapsed_zones;
    std::uint64_t next_track_id = 1;
    std::uint64_t last_sequence = 0;
    std::chrono::steady_clock::time_point last_captured_at{};
    std::chrono::steady_clock::time_point last_control_at{};
    std::uint64_t selected_track_id = 0;
    std::uint64_t leading_track_id = 0;
    int leading_frames = 0;
    int switch_cooldown = 0;
    float acquisition_range_radius = 0.0f;
    float active_range_radius = 0.0f;
    bool range_locked = false;
    bool range_allows_control = false;

    // --- ObserverState ---
    float tracking_previous_error_x = 0.0f;
    float tracking_previous_control_center_x = 0.0f;
    float tracking_error_derivative_x = 0.0f;
    bool tracking_error_derivative_initialized = false;
    float tracking_target_velocity_counts_per_second_x = 0.0f;
    float tracking_previous_velocity_measurement_x = 0.0f;
    bool tracking_previous_velocity_measurement_valid_x = false;
    std::chrono::steady_clock::time_point tracking_velocity_measurement_source_at_x{};
    std::uint64_t tracking_velocity_measurement_epoch_x = 0;
    float tracking_velocity_measurement_scale_x = 0.0f;
    bool tracking_velocity_measurement_background_x = false;
    bool tracking_world_motion_observed_x = false;
    std::uint8_t consecutive_inconsistent_bg_frames_x = 0;
    float world_motion_measurement_x = 0.0f;
    float world_motion_measurement_y = 0.0f;
    float online_plant_pixels_per_count_x = 0.0f;
    int online_plant_samples = 0;

    // --- ControllerState ---
    std::uint64_t controller_track_id = 0;
    float filtered_x = 0.0f;
    float tracking_filtered_integral_x = 0.0f;
    float tracking_filtered_proportional_x = 0.0f;
    float filtered_y = 0.0f;
    float shaped_x = 0.0f;
    float shaped_y = 0.0f;
    bool recoil_y_owned = false;
    std::chrono::steady_clock::time_point recoil_owned_started_at{};
    std::chrono::steady_clock::time_point recoil_released_at{};
    bool recoil_release_ramp_active = false;
    bool recoil_spray_transfer_transition = false;
    aim::detail::HumanTrajectoryGenerator human_trajectory{};
    std::chrono::steady_clock::time_point last_pistol_shot_at{};
    bool pistol_shot_seen = false;
    float fast_pistol_burst_heat = 0.0f;
    std::chrono::steady_clock::time_point last_fast_pistol_update_at{};
    std::chrono::steady_clock::time_point last_bolt_sniper_shot_at{};
    bool bolt_sniper_shot_seen = false;
    bool pistol_reaim_brake_triggered = false;
    bool previous_pistol_cycle_moving = false;
    float active_pistol_gain_scale = 1.0f;
    float active_pistol_cap = 0.0f;
    bool active_pistol_freeze_integral = false;
    aim::detail::HumanStepGuidance active_human_guidance{};
    struct ModelResidualX {
        bool active = false;
        bool background_active = false;
        float previous_source_p = 0.0f;
        float counts = 0.0f;
        float float_total_rate = 0.0f;
        float float_nominal_rate = 0.0f;
        float float_position_counts = 0.0f;
    } model_residual_x;
    float feedforward_x = 0.0f;
    float feedforward_y = 0.0f;
    std::array<aim::detail::IssuedCommand, aim::detail::kControllerCommandHistoryCapacity> issued_commands{};
    std::size_t issued_command_next = 0;
    std::size_t issued_command_count = 0;
    aim::detail::ZeroAnchorHistoryCoverage zero_anchor_history{};
    float previous_command_x = 0.0f;
    float previous_command_y = 0.0f;
    float ramped_command_x = 0.0f;
    float ramped_command_y = 0.0f;
    std::chrono::steady_clock::time_point controller_at{};
    bool controller_initialized = false;
    bool controller_lock_active = false;
    bool controller_has_history = false;
    float target_transition_duration_seconds() const noexcept {
        return std::isfinite(config.target_transition_ms) && config.target_transition_ms > 0.0f
            ? config.target_transition_ms / 1000.0f : 0.0f;
    }
    std::uint64_t held_control_track_id = 0;
    std::uint64_t held_control_epoch = 0;
    float target_transition_seconds = aim::detail::kTargetTransitionSeconds;
    bool activation_frame_seen = false;
    bool previous_frame_locked = false;
    bool target_transition_gap = false;
    std::chrono::steady_clock::time_point target_transition_at{};
    struct VerticalTakeover {
        float elapsed = aim::detail::kTargetTransitionSeconds;
        float duration = aim::detail::kTargetTransitionSeconds;
        bool pending = false;
        bool gap = false;
        std::chrono::steady_clock::time_point at{};
    } vertical_takeover;
    bool shaper_initialized = false;

    // --- QuantizerState ---
    float residual_x = 0.0f;
    int quantization_request_direction_x = 0;
    float residual_y = 0.0f;

    // --- PredictionState ---
    float prediction_axis_measurement_x = 0.0f;
    float prediction_y_feedforward = 0.0f;
    float prediction_y_measurement = 0.0f;
    bool frame_prediction_enabled = false;
    bool prediction_source_gap_preserved = false;
    std::chrono::steady_clock::time_point prediction_last_valid_source_at{};
    std::uint64_t prediction_policy_track_id = 0;
    std::uint64_t prediction_policy_epoch = 0;
    float prediction_world_velocity_x = 0.0f;
    float prediction_world_velocity_y = 0.0f;
    aim::detail::AxisMotionEvidence prediction_world_interval_evidence{};
    float prediction_world_interval_position = 0.0f;
    float prediction_world_interval_velocity = 0.0f;
    float prediction_filtered_left_vel_roi = 0.0f;
    float prediction_filtered_right_vel_roi = 0.0f;
    int prediction_recent_raw_common_hits = 0;
    float prediction_motion_candidate_x_seconds = 0.0f;
    float prediction_motion_candidate_y_seconds = 0.0f;
    int prediction_candidate_low_motion_x_frames = 0;
    int prediction_candidate_low_motion_y_frames = 0;
    bool prediction_external_motion_evidence_x = false;
    bool prediction_external_motion_evidence_y = false;
    bool prediction_forecast_applied = false;
    float prediction_offset_x = 0.0f;
    float prediction_offset_y = 0.0f;
    float prediction_control_offset_x = 0.0f;
    float prediction_control_offset_y = 0.0f;
    float prediction_pending_projection_x = 0.0f;
    int prediction_opposite_public_brake_x_frames = 0;
    int prediction_low_motion_x_frames = 0;
    int prediction_low_motion_y_frames = 0;
    std::uint64_t lead_track_id = 0;
    bool lead_active = false;
    bool lead_axis_active_x = false;
    bool lead_axis_active_y = false;
    bool lead_ever_activated = false;
    bool lead_rearm_ready = true;
    bool prediction_pullback_hold_x = false;
    bool prediction_pullback_hold_y = false;
    float prediction_pullback_direction_x = 0.0f;
    float prediction_pullback_direction_y = 0.0f;
    float prediction_pullback_hold_time_x = 0.0f;
    float prediction_pullback_hold_time_y = 0.0f;
    PredictionLeadTimingState lead_timing;
    float lead_direction_x = 0.0f;
    float lead_direction_y = 0.0f;
    float delay_lead_scale = 0.0f;
    AimStatus logged_status = AimStatus::NOT_RUN;

    float effective_plant_source_pixels_per_count_x() const noexcept {
        if (config.adapt_plant_scale && online_plant_samples >= 4 &&
            std::isfinite(online_plant_pixels_per_count_x) &&
            online_plant_pixels_per_count_x > 0.05f) {
            return online_plant_pixels_per_count_x;
        }
        if (config.plant_source_pixels_per_count_x > 0.0f) {
            return config.plant_source_pixels_per_count_x;
        }
        return config.counts_per_pixel_x > 0.0f ? 1.0f / config.counts_per_pixel_x : 1.0f;
    }

    struct LeadProjection {
        float base_x = 0.0f;
        float base_y = 0.0f;
        float delay_compensated_x = 0.0f;
        float delay_compensated_y = 0.0f;
        float delay_x = 0.0f;
        float delay_y = 0.0f;
        float delay_seconds_x = 0.0f;
        float delay_seconds_y = 0.0f;
        float modelled_response_x_counts = 0.0f;
        float final_x = 0.0f;
        float final_y = 0.0f;
        float observation_age_seconds = 0.0f;
        bool delay_active = false;
        bool active = false;
    };

    struct PredictionBackgroundPairX {
        float world_left_dx_roi = 0.0f;
        float world_right_dx_roi = 0.0f;
        float source_dt = 0.0f;
        float world_velocity_roi = 0.0f;
        float measurement_counts = 0.0f;
        bool valid = false;
    };

    struct TrackingWorldObservationContext final {
        float controller_dt;
        float current_common_motion_x;
        float current_common_consistency;
        float delayed_command_x;
        float tracking_plant_pixels_per_count_x;
    };

    void log_status_transition(AimStatus status, std::uint64_t sequence, const char* reason) noexcept;
    bool valid_config() const noexcept;
    bool valid_frame_order(const AimFrame& frame, std::chrono::steady_clock::time_point control_at) const noexcept;
    void commit_frame_order(const AimFrame& frame, std::chrono::steady_clock::time_point control_at) noexcept;

    std::vector<aim::detail::Observation> build_observations(const AimFrame& frame) const;
    void predict_tracks(std::chrono::steady_clock::time_point now, float diagonal) noexcept;
    void update_matched_track(aim::detail::Track& track, const aim::detail::Observation& observation,
                              float diagonal, float roi_width, const AimFrame& frame) noexcept;
    void associate_stage(const std::vector<aim::detail::Observation>& observations,
                         bool high_stage, bool tentative_stage,
                         float diagonal, float roi_width,
                         std::vector<bool>& track_matched,
                         std::vector<bool>& observation_matched,
                         const AimFrame& frame);
    void update_tracks(const std::vector<aim::detail::Observation>& observations, const AimFrame& frame);
    std::uint64_t next_track_id_advance() noexcept;
    aim::detail::Track* select_target(const AimFrame& frame) noexcept;

    void record_issued_command(const AimFrame& frame, std::chrono::steady_clock::time_point issued_at,
                               float dx_counts, float dy_counts) noexcept;
    bool record_backend_completed_command(std::uint64_t sequence,
                                          std::chrono::steady_clock::time_point backend_completed_at,
                                          int dx_counts, int dy_counts) noexcept;
    std::pair<float, float> issued_command_at_delay(std::chrono::steady_clock::time_point query_at,
                                                    float delay_seconds) const noexcept;
    std::pair<float, float> delayed_issued_command(std::chrono::steady_clock::time_point query_at) const noexcept;
    aim::detail::PendingIssuedCommandInventory pending_issued_command_inventory(
        std::chrono::steady_clock::time_point query_at) const noexcept;
    aim::detail::PendingIssuedCommandInventory execution_command_inventory(
        const AimFrame& frame, std::chrono::steady_clock::time_point at) const noexcept;

    PredictionBackgroundPairX prediction_background_pair_x(
        const AimFrame& frame, const aim::detail::Track& track) const noexcept;
    std::pair<float, float> stable_prediction_world_velocity(
        const AimFrame& frame, const aim::detail::Track& track) noexcept;
    void reset_controller() noexcept;
    void clear_prediction_policy_state() noexcept;
    void prepare_prediction_policy(const AimFrame& frame, const aim::detail::Track& track) noexcept;

    LeadProjection projected_aim_point(const AimFrame& frame, const aim::detail::Track& track,
                                       std::chrono::steady_clock::time_point control_at) noexcept;

    static AimBackgroundMotionUse paired_background_use_x(
        const AimFrame& frame, const aim::detail::Track& track) noexcept;
    void update_tracking_world_observation_x(
        const AimFrame& frame, const aim::detail::Track& track,
        const TrackingWorldObservationContext& context,
        AimControlDiagnostics& diagnostics) noexcept;
    void begin_vertical_takeover(std::chrono::steady_clock::time_point at) noexcept;
    float vertical_takeover_limit(const AimFrame& frame, float roi_error,
                                  std::chrono::steady_clock::time_point at) noexcept;
    void update_prediction_y_observer(const AimFrame& frame, const aim::detail::Track& track,
                                      std::chrono::steady_clock::time_point at) noexcept;

    void compute_tracking_demand(const AimFrame& frame, const aim::detail::Track& track,
                                 float feedback_target_x, float feedback_target_y,
                                 std::chrono::steady_clock::time_point current_controller_at,
                                 aim::detail::TrackingControlStage& stage,
                                 AimControlDiagnostics& diagnostics) noexcept;
    void filter_and_shape_tracking(const AimFrame& frame, const aim::detail::Track& track,
                                   float feedback_target_x, float feedback_target_y,
                                   std::chrono::steady_clock::time_point current_controller_at,
                                   aim::detail::TrackingControlStage& stage,
                                   AimControlDiagnostics& diagnostics) noexcept;
    void quantize_and_clamp_tracking(const AimFrame& frame,
                                     aim::detail::TrackingControlStage& stage,
                                     AimControlDiagnostics& diagnostics,
                                     AimCommand& command) noexcept;
    bool commit_tracking_diagnostics(const AimFrame& frame,
                                     std::chrono::steady_clock::time_point current_controller_at,
                                     const aim::detail::TrackingControlStage& stage,
                                     AimControlDiagnostics& diagnostics,
                                     AimCommand& command) noexcept;
    bool control_tracking(const AimFrame& frame, const aim::detail::Track& track,
                          float feedback_target_x, float feedback_target_y,
                          std::chrono::steady_clock::time_point current_controller_at,
                          AimControlDiagnostics& diagnostics, AimCommand& command) noexcept;
    bool control(const AimFrame& frame, const aim::detail::Track& track,
                 float base_x, float base_y, float tracking_x, float tracking_y,
                 float aim_x, float aim_y, float modelled_response_x_counts,
                 std::chrono::steady_clock::time_point current_controller_at,
                 AimControlDiagnostics& diagnostics, AimCommand& command) noexcept;
    void reset_all() noexcept;
};

#endif // AIM_IMPL_INTERNAL_H
