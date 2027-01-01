#include "aim/aim_impl_internal.h"

namespace aim::detail {

struct TrackingControlStage final {
    enum class FilterUpdate { Reset, Initialize, Smooth };

    bool coordinated_path = false;
    bool radial_vector_clamp = false;
    float controller_dt = 0.0f;

    // 阶段 1：误差、观测导数、残差角色与原需求
    float error_x = 0.0f;
    float error_y = 0.0f;
    float execution_error_x = 0.0f;
    bool recoil_x_transfer_active = false;
    float x_error_magnitude = 0.0f;
    float x_error_direction = 0.0f;
    float vertical_error_magnitude = 0.0f;
    float current_common_motion_x = 0.0f;
    float current_common_consistency = 0.0f;
    bool use_current_common_motion_x = false;
    float tracking_plant_pixels_per_count_x = 1.0f;
    float pending_alignment_weight = 1.0f;
    float opening_x_weight = 0.0f;
    float proportional_x = 0.0f;
    float proportional_y = 0.0f;
    float target_motion_position_headroom_x = 0.0f;
    float target_motion_maintenance_magnitude_x = 0.0f;
    bool background_role = false;
    bool residual_role = false;
    float nominal_request = 0.0f;
    float residual_position_request = 0.0f;
    float residual_pi_request = 0.0f;
    double proposed_residual_counts = 0.0;
    float anti_windup_alpha = 0.0f;
    float desired_x = 0.0f;
    float desired_y = 0.0f;
    float tracking_integral_input_x = 0.0f;
    float tracking_proportional_input_x = 0.0f;

    // 阶段 2：滤波与整形输出
    FilterUpdate x_filter_update = FilterUpdate::Reset;
    FilterUpdate y_filter_update = FilterUpdate::Reset;
    float applied_maintenance_request_x = 0.0f;

    // 阶段 3：量化缓存
    int independently_rounded_x = 0;
    int quantized_command_x = 0;
    int quantized_command_y = 0;
};

} // namespace aim::detail

using namespace aim::detail;

namespace {

inline void limit_tracking_vector_stage(bool coordinated_path, float& x, float& y, float maximum) noexcept {
    if (coordinated_path) clamp_tracking_vector(x, y, maximum);
    else clamp_tracking_vector_preserving_y(x, y, maximum);
}

inline void limit_tracking_command_stage(bool coordinated_path, int& x, int& y, float maximum) noexcept {
    if (coordinated_path) clamp_tracking_command(x, y, maximum);
    else clamp_tracking_command_preserving_y(x, y, maximum);
}

inline bool representable_float(double value) noexcept {
    return std::isfinite(value) &&
        std::fabs(value) <= static_cast<double>(std::numeric_limits<float>::max());
}

} // namespace

// 阶段 1：计算误差、目标运动世界观测、前馈/积分/延迟补偿与原始追踪需求
void Aim::Impl::compute_tracking_demand(
    const AimFrame& frame, const Track& track,
    float feedback_target_x, float feedback_target_y,
    std::chrono::steady_clock::time_point current_controller_at,
    TrackingControlStage& stage,
    AimControlDiagnostics& diagnostics) noexcept {
    const bool taking_control_edge =
        frame.lock_active && !controller_lock_active && controller_has_history;
    if (taking_control_edge) {
        model_residual_x = {};
        feedforward_x = 0.0f;
        feedforward_y = 0.0f;
        filtered_x = 0.0f;
        filtered_y = 0.0f;
        shaped_x = 0.0f;
        shaped_y = 0.0f;
        tracking_filtered_integral_x = 0.0f;
        tracking_filtered_proportional_x = 0.0f;
        residual_x = 0.0f;
        residual_y = 0.0f;
        quantization_request_direction_x = 0;
    }
    stage.error_x = (feedback_target_x - frame.control_center_x) *
        frame.source_pixels_per_roi_pixel_x;
    // 压枪占Y期间，武器后坐力与压枪曲线主控高频弹道（严格正交铁律）：
    // 1. X轴：起压 90ms 内平滑过渡横向增益至 0.78x（不暴力清零积分与速度前馈），扫射转火大偏移时放宽至 0.92x；
    // 2. Y轴：100% 归训练好的弹道曲线，Aim 绝不做任何 Y 轴临时调整（error_y 恒为 0）。
    if (frame.recoil_y_owned) {
        const float recoil_deadzone_x = std::max(config.deadzone_pixels, 2.5f);
        const float raw_abs_x = std::fabs(stage.error_x);
        const float transfer_thr = std::max(recoil_deadzone_x + 4.0f, config.recoil_x_transfer_threshold_pixels);
        const float elapsed_recoil_ms =
            recoil_owned_started_at != std::chrono::steady_clock::time_point{} &&
            current_controller_at >= recoil_owned_started_at
            ? static_cast<float>(std::chrono::duration<double, std::milli>(
                  current_controller_at - recoil_owned_started_at).count())
            : 90.0f;
        const float ramp_weight = std::clamp(elapsed_recoil_ms / 90.0f, 0.0f, 1.0f);
        const float steady_x_gain = 1.0f - 0.22f * ramp_weight;
        if (raw_abs_x <= recoil_deadzone_x) {
            stage.error_x = 0.0f;
            filtered_x = 0.0f;
            tracking_filtered_proportional_x = 0.0f;
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
            tracking_filtered_integral_x = 0.0f;
        } else if (raw_abs_x <= transfer_thr) {
            stage.error_x = std::copysign(
                (raw_abs_x - recoil_deadzone_x) * steady_x_gain,
                stage.error_x);
        } else {
            stage.recoil_x_transfer_active = true;
            const float base_part = (transfer_thr - recoil_deadzone_x) * steady_x_gain;
            const float extra_part = (raw_abs_x - transfer_thr) * 0.92f;
            stage.error_x = std::copysign(base_part + extra_part, stage.error_x);
        }
    }
    const float raw_error_y = (feedback_target_y - frame.control_center_y) *
        frame.source_pixels_per_roi_pixel_y;
    if (frame.recoil_y_owned) {
        stage.error_y = 0.0f;
        filtered_y = 0.0f;
        feedforward_y = 0.0f;
        residual_y = 0.0f;
    } else {
        float y_error = raw_error_y;
        if (recoil_release_ramp_active &&
            recoil_released_at != std::chrono::steady_clock::time_point{}) {
            const float release_ms = std::max(0.0f, static_cast<float>(
                std::chrono::duration<double, std::milli>(
                    current_controller_at - recoil_released_at).count()));
            if (release_ms < 150.0f) {
                y_error *= std::clamp(release_ms / 150.0f, 0.0f, 1.0f);
            } else {
                recoil_release_ramp_active = false;
            }
        }
        stage.error_y = y_error;
    }
    if (active_pistol_gain_scale < 0.999f) {
        stage.error_x *= active_pistol_gain_scale;
        stage.error_y *= active_pistol_gain_scale;
        if (active_pistol_freeze_integral) {
            feedforward_x = 0.0f;
            feedforward_y = 0.0f;
            tracking_filtered_integral_x = 0.0f;
            model_residual_x.counts = 0.0f;
        }
    }
    const float tracking_center_x = current_horizontal_aim_x(track);
    const float track_center_error_x = (tracking_center_x - frame.control_center_x) *
        frame.source_pixels_per_roi_pixel_x;
    const bool tracking_motion_initialized = tracking_error_derivative_initialized;
    const double track_center_motion_x = tracking_motion_initialized
        ? static_cast<double>(track_center_error_x) - tracking_previous_error_x
        : 0.0f;
    stage.current_common_motion_x = common_edge_motion(
            track.horizontal_raw_left_motion_x,
            track.horizontal_raw_right_motion_x) *
        frame.source_pixels_per_roi_pixel_x;
    stage.current_common_consistency = std::clamp(
        std::fabs(track.horizontal_control_translation_evidence_x), 0.0f, 1.0f);
    const auto [delayed_command_x, delayed_command_y] =
        delayed_issued_command(current_controller_at);
    stage.tracking_plant_pixels_per_count_x = effective_plant_source_pixels_per_count_x();
    const TrackingWorldObservationContext world_observation_context{
        stage.controller_dt, stage.current_common_motion_x, stage.current_common_consistency,
        delayed_command_x, stage.tracking_plant_pixels_per_count_x};
    update_tracking_world_observation_x(frame, track, world_observation_context, diagnostics);
    stage.use_current_common_motion_x =
        stage.current_common_motion_x != 0.0f && stage.current_common_consistency > 0.0f;
    const bool derivative_epoch_changed = track.raw_previous_epoch != frame.observation_epoch;
    const bool measured_zero_motion_x = track.raw_observation_pair_valid &&
        !derivative_epoch_changed && track.raw_previous_at < frame.captured_at &&
        track.horizontal_raw_left_motion_x == 0.0f &&
        track.horizontal_raw_right_motion_x == 0.0f;
    if (tracking_motion_initialized && !derivative_epoch_changed) {
        const double derivative_motion_x = measured_zero_motion_x
            ? (static_cast<double>(tracking_previous_control_center_x) - frame.control_center_x) *
                  frame.source_pixels_per_roi_pixel_x
            : stage.use_current_common_motion_x
            ? static_cast<double>(stage.current_common_motion_x) * stage.current_common_consistency *
                  stage.current_common_consistency
            : track_center_motion_x;
        const float derivative_dt = measured_zero_motion_x
            ? std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count()
            : diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
            ? std::chrono::duration<float>(frame.background_motion_x.captured_at -
                  frame.background_motion_x.previous_captured_at).count()
            : stage.controller_dt;
        const double derivative_denominator =
            static_cast<double>(kTrackingErrorDerivativeFilterTimeSeconds) + derivative_dt;
        const double derivative_candidate =
            (static_cast<double>(kTrackingErrorDerivativeFilterTimeSeconds) *
                 tracking_error_derivative_x + derivative_motion_x) / derivative_denominator;
        const bool derivative_valid = std::isfinite(derivative_motion_x) &&
            std::isfinite(derivative_dt) && derivative_dt > 0.0f &&
            std::isfinite(derivative_candidate) &&
            std::fabs(derivative_candidate) <= std::numeric_limits<float>::max();
        tracking_error_derivative_x = derivative_valid
            ? static_cast<float>(derivative_candidate) : 0.0f;
    } else {
        tracking_error_derivative_x = 0.0f;
        tracking_error_derivative_initialized = true;
    }
    tracking_previous_error_x = track_center_error_x;
    tracking_previous_control_center_x = frame.control_center_x;
    const auto pending = execution_command_inventory(frame, current_controller_at);
    const float vertical_reference_error_x =
        (track.horizontal_reference_x - frame.control_center_x) *
        frame.source_pixels_per_roi_pixel_x;
    stage.vertical_error_magnitude =
        std::hypot(vertical_reference_error_x, stage.error_y);
    const float vertical_feedback_magnitude = std::fabs(stage.error_y);
    const float active_error_scale = vertical_feedback_magnitude > 0.0f
        ? std::max(0.0f, 1.0f - config.deadzone_pixels / vertical_feedback_magnitude) : 0.0f;
    const float regularized_error_scale =
        (active_human_guidance.flick_active && !frame.recoil_y_owned)
        ? active_error_scale
        : (active_error_scale * active_error_scale * active_error_scale);
    stage.x_error_magnitude = std::fabs(stage.error_x);
    const float active_x_error_scale = stage.x_error_magnitude > 0.0f
        ? std::max(0.0f, 1.0f - config.deadzone_pixels / stage.x_error_magnitude) : 0.0f;
    stage.x_error_direction = stage.error_x > 0.0f ? 1.0f : (stage.error_x < 0.0f ? -1.0f : 0.0f);
    stage.pending_alignment_weight = pending.absolute_x > 0.0f
        ? std::clamp(0.5f * (1.0f + stage.x_error_direction * pending.net_x / pending.absolute_x), 0.0f, 1.0f)
        : 1.0f;
    stage.opening_x_weight = stage.error_x * stage.current_common_motion_x > 0.0f
        ? stage.current_common_consistency * stage.current_common_consistency * stage.pending_alignment_weight : 0.0f;
    const float regularized_x_error_scale =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
        ? active_x_error_scale
        : active_x_error_scale * active_x_error_scale *
            (active_x_error_scale + stage.opening_x_weight * (1.0f - active_x_error_scale));
    stage.proportional_x = stage.error_x * regularized_x_error_scale * config.counts_per_pixel_x;
    stage.proportional_y = stage.error_y * regularized_error_scale * config.counts_per_pixel_y;
    stage.target_motion_position_headroom_x = std::max(
        0.0f, stage.x_error_magnitude / stage.tracking_plant_pixels_per_count_x);
    stage.target_motion_maintenance_magnitude_x = std::max(
        0.0f, stage.x_error_direction * tracking_target_velocity_counts_per_second_x * stage.controller_dt);

    stage.background_role = diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED;
    if (stage.background_role) {
        consecutive_inconsistent_bg_frames_x = 0;
    } else if (tracking_world_motion_observed_x && consecutive_inconsistent_bg_frames_x < 255) {
        ++consecutive_inconsistent_bg_frames_x;
    } else {
        consecutive_inconsistent_bg_frames_x = 255;
    }
    const bool brief_bg_gap =
        frame.lock_active &&
        !stage.background_role &&
        config.enable_delay_compensation &&
        tracking_world_motion_observed_x &&
        consecutive_inconsistent_bg_frames_x <= 3;
    const bool high_speed_brief_bg_gap =
        brief_bg_gap && std::fabs(tracking_target_velocity_counts_per_second_x) >= 250.0f;
    const bool source_role_changed = model_residual_x.active &&
        model_residual_x.background_active != stage.background_role;
    const float transition_snapshot = shaped_x;
    double proposed_m = static_cast<double>(tracking_target_velocity_counts_per_second_x) * stage.controller_dt;
    if (!stage.background_role && std::isfinite(proposed_m)) {
        proposed_m = static_cast<double>(stage.x_error_direction) * std::max(
            0.0, static_cast<double>(stage.x_error_direction) * proposed_m);
    }
    double proposed_position_request = stage.proportional_x;
    double diagnostic_world_preview = 0.0;
    double diagnostic_unseen = 0.0;
    double unseen_y_counts = 0.0;
    {
        const double delay_seconds = static_cast<double>(config.control_delay_ms) / 1000.0;
        const double horizon_seconds = delay_seconds + std::max(0.0,
            std::chrono::duration<double>(current_controller_at - frame.captured_at).count());
        const auto cutoff = frame.captured_at - std::chrono::duration_cast<
            std::chrono::steady_clock::duration>(std::chrono::duration<double>(delay_seconds));
        double unseen_counts = 0.0;
        for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
            const auto& entry = issued_commands[(issued_command_next + issued_commands.size() -
                1U - offset) % issued_commands.size()];
            const auto effective_at = entry.issued_at;
            if (effective_at <= cutoff) continue;
            if (effective_at <= current_controller_at) {
                unseen_counts += entry.dx_counts;
                unseen_y_counts += entry.dy_counts;
            }
        }
        if (const auto external = external_motion_issued_sum(frame.external_motion, cutoff, current_controller_at)) {
            unseen_counts += external->first;
            unseen_y_counts += external->second;
        }
        diagnostic_world_preview = config.enable_delay_compensation && stage.background_role
            ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds : 0.0;
        diagnostic_unseen = unseen_counts;
        double effective_unseen_counts = unseen_counts;
        if (brief_bg_gap &&
            std::fabs(tracking_target_velocity_counts_per_second_x) >= 250.0f &&
            unseen_counts * static_cast<double>(tracking_target_velocity_counts_per_second_x) > 0.0) {
            const double raw_execution_error = static_cast<double>(stage.error_x) -
                unseen_counts * stage.tracking_plant_pixels_per_count_x;
            if (raw_execution_error * static_cast<double>(tracking_target_velocity_counts_per_second_x) < 0.0) {
                const double expected_target_travel =
                    std::fabs(static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds);
                const double excess_unseen = std::max(0.0, std::fabs(unseen_counts) - expected_target_travel);
                effective_unseen_counts = std::copysign(excess_unseen, unseen_counts);
            }
        }
        const double execution_error = static_cast<double>(stage.error_x) +
            (diagnostic_world_preview - effective_unseen_counts) *
                stage.tracking_plant_pixels_per_count_x;
        stage.execution_error_x = std::isfinite(execution_error)
            ? static_cast<float>(execution_error) : stage.error_x;
        const double magnitude = std::fabs(execution_error);
        const double scale = magnitude > 0.0
            ? std::max(0.0, 1.0 - static_cast<double>(config.deadzone_pixels) / magnitude) : 0.0;
        proposed_position_request = execution_error * scale * config.counts_per_pixel_x;
    }
    const double mapped_total = static_cast<double>(transition_snapshot) +
        static_cast<double>(stage.proportional_x) - model_residual_x.previous_source_p;
    const double min_residual_driver_x =
        static_cast<double>(config.deadzone_pixels) * config.counts_per_pixel_x;
    const double residual_integral_driver_x =
        (stage.background_role && config.enable_delay_compensation &&
         std::fabs(stage.proportional_x) > 5.0f)
        ? (static_cast<double>(stage.proportional_x) * proposed_position_request < 0.0
            ? 0.0
            : std::copysign(
                  std::min(std::fabs(static_cast<double>(stage.proportional_x)),
                           std::max(std::fabs(proposed_position_request), min_residual_driver_x)),
                  static_cast<double>(stage.proportional_x)))
        : static_cast<double>(stage.proportional_x);
    stage.proposed_residual_counts = model_residual_x.active && !source_role_changed
        ? static_cast<double>(model_residual_x.counts) +
            residual_integral_driver_x * kTrackingIntegralGainPerSecond * stage.controller_dt
        : (model_residual_x.active
            ? mapped_total - proposed_position_request - proposed_m
            : static_cast<double>(transition_snapshot) -
                model_residual_x.float_position_counts - proposed_m);
    if (frame.lock_active && source_role_changed && stage.background_role && config.enable_delay_compensation &&
        std::fabs(tracking_target_velocity_counts_per_second_x) >= 250.0f &&
        stage.proposed_residual_counts * proposed_m < 0.0 &&
        (static_cast<double>(stage.error_x) * proposed_m >= 0.0 || stage.x_error_magnitude <= 6.0f)) {
        stage.proposed_residual_counts = 0.0;
    }
    const bool moving_supported_residual =
        stage.proposed_residual_counts * static_cast<double>(tracking_target_velocity_counts_per_second_x) > 0.0;
    if (!stage.background_role &&
        static_cast<double>(stage.error_x) * stage.proposed_residual_counts <= 0.0 &&
        stage.x_error_magnitude > config.deadzone_pixels &&
        !((lead_active || high_speed_brief_bg_gap) && moving_supported_residual)) {
        stage.proposed_residual_counts = 0.0;
    }
    if (std::isfinite(stage.proposed_residual_counts)) {
        stage.proposed_residual_counts = std::clamp(stage.proposed_residual_counts,
            -static_cast<double>(config.max_counts_per_frame),
            static_cast<double>(config.max_counts_per_frame));
    }
    const double proposed_pi = proposed_position_request + stage.proposed_residual_counts;
    const double proposed_aw_bound = std::fabs(stage.proposed_residual_counts) +
        (static_cast<double>(config.max_counts_per_frame) + std::fabs(proposed_m) +
            std::fabs(proposed_pi));
    stage.residual_role = representable_float(proposed_position_request) &&
        representable_float(proposed_m) &&
        representable_float(stage.proposed_residual_counts) && representable_float(proposed_pi) &&
        representable_float(proposed_pi + proposed_m) &&
        representable_float(static_cast<double>(stage.proportional_x) / stage.controller_dt) &&
        representable_float(proposed_aw_bound);
    stage.nominal_request = stage.residual_role ? static_cast<float>(proposed_m) : 0.0f;
    stage.residual_position_request = stage.residual_role
        ? static_cast<float>(proposed_position_request) : stage.proportional_x;
    diagnostics.execution_proportional_x_counts = stage.residual_position_request;
    diagnostics.residual_role_x = stage.residual_role;
    diagnostics.residual_background_role_x = stage.residual_role && stage.background_role;
    diagnostics.execution_world_preview_x_counts = stage.residual_role ? diagnostic_world_preview : 0.0;
    diagnostics.execution_unseen_command_x_counts = stage.residual_role ? diagnostic_unseen : 0.0;
    const bool role_changed = stage.residual_role != model_residual_x.active;
    if (role_changed || (stage.residual_role && source_role_changed)) {
        if (stage.residual_role) {
            filtered_x = static_cast<float>(proposed_pi);
            tracking_filtered_proportional_x = stage.residual_position_request;
            tracking_filtered_integral_x = static_cast<float>(proposed_pi) - stage.residual_position_request;
        } else {
            feedforward_x = std::clamp(transition_snapshot - stage.proportional_x,
                -config.max_counts_per_frame, config.max_counts_per_frame);
            filtered_x = transition_snapshot;
        }
        model_residual_x.active = stage.residual_role;
    }
    if (stage.residual_role) {
        model_residual_x.counts = static_cast<float>(stage.proposed_residual_counts);
        model_residual_x.background_active = stage.background_role;
    }
    if (!stage.residual_role && stage.error_x * feedforward_x <= 0.0f &&
        stage.x_error_magnitude > config.deadzone_pixels) {
        feedforward_x = 0.0f;
    }
    if (feedforward_y != 0.0f && stage.error_y * feedforward_y <= 0.0f) {
        feedforward_y = 0.0f;
    }
    const bool use_vertical_plant = config.plant_source_pixels_per_count_y > 0.0f &&
        config.enable_delay_compensation && config.control_delay_ms > 0.0f;
    const double execution_error_y = use_vertical_plant
        ? static_cast<double>(stage.error_y) - unseen_y_counts * config.plant_source_pixels_per_count_y
        : static_cast<double>(stage.error_y);
    float execution_proportional_y = stage.proportional_y;
    if (use_vertical_plant) {
        const double exec_mag_y = std::fabs(execution_error_y);
        const double exec_scale_y = exec_mag_y > 0.0
            ? std::max(0.0, 1.0 - static_cast<double>(config.deadzone_pixels) / exec_mag_y) : 0.0;
        const double exec_reg_y = (active_human_guidance.flick_active && !frame.recoil_y_owned)
            ? exec_scale_y
            : (exec_scale_y * exec_scale_y * exec_scale_y);
        const double raw_exec_prop_y = execution_error_y * exec_reg_y * config.counts_per_pixel_y;
        execution_proportional_y = static_cast<double>(stage.error_y) * execution_error_y > 0.0
            ? static_cast<float>(std::copysign(
                  std::min(std::fabs(static_cast<double>(stage.proportional_y)), std::fabs(raw_exec_prop_y)),
                  stage.proportional_y))
            : 0.0f;
    }
    const float integral_leak = std::exp(-kTrackingIntegralLeakPerSecond * stage.controller_dt);
    const float x_integral_leak = integral_leak;
    const float x_integral_dt = stage.controller_dt;
    const float integral_driver_x = stage.proportional_x;
    if (!stage.residual_role) {
        feedforward_x = feedforward_x * x_integral_leak +
            integral_driver_x * kTrackingIntegralGainPerSecond * x_integral_dt;
    }
    const float integral_driver_y = use_vertical_plant &&
        (static_cast<double>(stage.error_y) * execution_error_y <= 0.0 ||
         std::fabs(execution_error_y) <= static_cast<double>(config.deadzone_pixels))
        ? 0.0f
        : execution_proportional_y;
    feedforward_y = feedforward_y * integral_leak +
        integral_driver_y * kTrackingIntegralGainPerSecond * stage.controller_dt;
    if (use_vertical_plant && static_cast<double>(stage.error_y) * execution_error_y <= 0.0) {
        feedforward_y = 0.0f;
    }
    feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
    feedforward_y = std::clamp(feedforward_y, -kTrackingVerticalIntegralMaximumCounts,
                               kTrackingVerticalIntegralMaximumCounts);

    const float observation_age_seconds = static_cast<float>(std::clamp(
        std::chrono::duration<double>(current_controller_at - frame.captured_at).count(),
        0.0, static_cast<double>(kMaxObservationAgeSeconds)));
    const float source_phase_horizon_seconds = config.enable_delay_compensation ? observation_age_seconds : 0.0f;
    const float opening_error_slope_x = std::max(0.0f, stage.x_error_direction * tracking_error_derivative_x);
    const float source_phase_displacement_x = std::min(
        stage.x_error_magnitude, opening_error_slope_x * source_phase_horizon_seconds);
    const float source_phase_request_magnitude_x = std::min(
        std::fabs(stage.proportional_x),
        source_phase_displacement_x * active_x_error_scale * active_x_error_scale *
            stage.opening_x_weight * config.counts_per_pixel_x);
    const float source_phase_request_x = stage.x_error_direction * source_phase_request_magnitude_x;
    diagnostics.observer_phase_command_x_counts = stage.residual_role ? 0.0f : source_phase_request_x;

    stage.tracking_integral_input_x = feedforward_x;
    stage.tracking_proportional_input_x = stage.residual_role ? stage.residual_position_request : stage.proportional_x;
    stage.residual_pi_request = stage.residual_position_request + model_residual_x.counts;
    const float effective_max_counts = frame.is_sniper
        ? std::max(config.max_counts_per_frame, 11.5f)
        : config.max_counts_per_frame;
    const float unconstrained_x = stage.residual_role ? stage.residual_pi_request :
        stage.proportional_x + feedforward_x + source_phase_request_x;
    const float unconstrained_y = execution_proportional_y + feedforward_y;
    stage.desired_x = unconstrained_x;
    stage.desired_y = unconstrained_y;
    limit_tracking_vector_stage(stage.radial_vector_clamp, stage.desired_x, stage.desired_y, effective_max_counts);
    if (unconstrained_x != 0.0f) {
        stage.tracking_integral_input_x *= stage.desired_x / unconstrained_x;
        stage.tracking_proportional_input_x *= stage.desired_x / unconstrained_x;
    }
    const float tracking_before_history_x = stage.desired_x;
    stage.anti_windup_alpha = 1.0f - std::exp(-kTrackingAntiWindupGainPerSecond * stage.controller_dt);
    if (!stage.residual_role) feedforward_x += (stage.desired_x - unconstrained_x) * stage.anti_windup_alpha;
    feedforward_y += (stage.desired_y - unconstrained_y) * stage.anti_windup_alpha;
    feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
    feedforward_y = std::clamp(feedforward_y, -kTrackingVerticalIntegralMaximumCounts,
                               kTrackingVerticalIntegralMaximumCounts);

    if (stage.desired_x != 0.0f) {
        const float request_direction = stage.desired_x > 0.0f ? 1.0f : -1.0f;
        const float opposed_completed_x = std::max(
            0.0f, -request_direction * pending.backend_completed_weighted_x);
        if (opposed_completed_x > 0.0f) {
            const float requested_magnitude = std::fabs(stage.desired_x);
            float history_adjusted_x = stage.desired_x * requested_magnitude /
                (requested_magnitude + opposed_completed_x);
            if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED) {
                const float proportional_after_cap_x = unconstrained_x != 0.0f
                    ? stage.proportional_x * tracking_before_history_x / unconstrained_x : 0.0f;
                const float extra_request_x = stage.desired_x - proportional_after_cap_x;
                const float available_extra = std::max(0.0f, request_direction * extra_request_x);
                const float history_reduction = requested_magnitude - std::fabs(history_adjusted_x);
                const float applied_history_reduction = std::min(history_reduction, available_extra);
                history_adjusted_x = stage.desired_x - request_direction * applied_history_reduction;
                if (available_extra > 0.0f) {
                    stage.tracking_integral_input_x *=
                        1.0f - applied_history_reduction / available_extra;
                }
            }
            feedforward_x += (history_adjusted_x - stage.desired_x) * stage.anti_windup_alpha;
            feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
            stage.desired_x = history_adjusted_x;
        }
    }
    if (tracking_before_history_x != 0.0f &&
        diagnostics.background_motion_use_x != AimBackgroundMotionUse::CONSUMED) {
        stage.tracking_integral_input_x *= stage.desired_x / tracking_before_history_x;
        stage.tracking_proportional_input_x *= stage.desired_x / tracking_before_history_x;
    }
    diagnostics.proportional_x_counts = stage.proportional_x;
    diagnostics.feedforward_x_counts = stage.residual_role ? model_residual_x.counts : feedforward_x;
    diagnostics.desired_before_reverse_x_counts = unconstrained_x;
    diagnostics.delayed_command_x_counts = delayed_command_x;
    diagnostics.pending_net_x_counts = pending.net_x;
    diagnostics.pending_absolute_x_counts = pending.absolute_x;
    diagnostics.pending_positive_x = pending.has_positive_x;
    diagnostics.pending_negative_x = pending.has_negative_x;
    diagnostics.history_adjusted_x_counts = stage.desired_x;
    diagnostics.error_derivative_x_source_pixels_per_second = tracking_error_derivative_x;
    diagnostics.opening_weight_x = stage.opening_x_weight;

    if (stage.residual_role) {
        stage.desired_x = stage.residual_pi_request;
        stage.tracking_proportional_input_x = stage.residual_position_request;
        stage.tracking_integral_input_x = model_residual_x.counts;
    }
}

// 阶段 2：平滑滤波、运动维持、导数阻尼、软区、坐标协同、接管与输出速率限幅整形
void Aim::Impl::filter_and_shape_tracking(
    const AimFrame& frame, const Track& track,
    float feedback_target_x, float feedback_target_y,
    std::chrono::steady_clock::time_point current_controller_at,
    TrackingControlStage& stage,
    AimControlDiagnostics& diagnostics) noexcept {
    using FilterUpdate = TrackingControlStage::FilterUpdate;

    const float effective_max_counts = frame.is_sniper
        ? std::max(config.max_counts_per_frame, 11.5f)
        : config.max_counts_per_frame;
    float effective_smoothing = frame.is_sniper
        ? std::max(config.smoothing, 0.48f)
        : config.smoothing;
    if (!frame.is_sniper && frame.roi_height > 0 && track.y2 > track.y1) {
        const float box_h_ratio = (track.y2 - track.y1) / static_cast<float>(frame.roi_height);
        if (box_h_ratio > 0.48f) {
            const float boost = std::clamp((box_h_ratio - 0.48f) / 0.30f, 0.0f, 1.0f) * 0.08f;
            effective_smoothing = std::min(std::min(0.78f, config.smoothing + 0.08f),
                                           effective_smoothing + boost);
        }
    }
    const float vertical_allowance = vertical_takeover_limit(frame,
        feedback_target_y - frame.control_center_y, current_controller_at);
    float transition_duration = target_transition_duration_seconds() *
        (frame.is_sniper ? 0.72f : 1.0f);
    if (frame.recoil_y_owned && recoil_spray_transfer_transition && transition_duration > 0.0f) {
        transition_duration = std::max(0.015f, transition_duration * 0.55f);
    }
    const bool target_transition_active = frame.lock_active &&
        transition_duration > 0.0f &&
        target_transition_seconds < transition_duration;
    float target_transition_weight = 1.0f;
    if (target_transition_active) {
        const auto interval = current_controller_at - target_transition_at;
        const float active_dt = target_transition_gap || interval > AimFrame::kObservationHorizon
            ? 0.0f : std::max(0.0f, std::chrono::duration<float>(interval).count());
        target_transition_gap = false;
        target_transition_at = current_controller_at;
        target_transition_seconds = std::min(transition_duration,
            target_transition_seconds + active_dt);
        target_transition_weight = target_transition_seconds / transition_duration;
        if (target_transition_seconds >= transition_duration) {
            recoil_spray_transfer_transition = false;
        }
        const float original_x = stage.desired_x;
        const float original_y = stage.desired_y;
        stage.desired_x *= target_transition_weight;
        stage.desired_y *= target_transition_weight;
        limit_tracking_vector_stage(stage.radial_vector_clamp, stage.desired_x, stage.desired_y, effective_max_counts);
        if (original_x != 0.0f) {
            stage.tracking_integral_input_x *= stage.desired_x / original_x;
            stage.tracking_proportional_input_x *= stage.desired_x / original_x;
        }
        if (!stage.residual_role) feedforward_x += (stage.desired_x - original_x) * stage.anti_windup_alpha;
        feedforward_y = std::clamp(
            feedforward_y + (stage.desired_y - original_y) * stage.anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts,
            kTrackingVerticalIntegralMaximumCounts);
    }
    const bool taking_control = frame.lock_active && !controller_lock_active && controller_has_history;
    if (taking_control && config.output_slew_counts_per_second > 0.0f) {
        previous_command_x = 0.0f;
        previous_command_y = 0.0f;
        ramped_command_x = 0.0f;
        ramped_command_y = 0.0f;
    }
    const bool initialize_filter = !controller_initialized || taking_control;
    const float initial_filter_weight = taking_control && !target_transition_active
        ? effective_smoothing : 1.0f;
    if (taking_control) {
        const float requested_x = stage.desired_x;
        limit_tracking_vector_stage(stage.radial_vector_clamp, stage.desired_x, stage.desired_y, effective_max_counts);
        if (requested_x != 0.0f) {
            stage.tracking_integral_input_x *= stage.desired_x / requested_x;
            stage.tracking_proportional_input_x *= stage.desired_x / requested_x;
        }
        filtered_x = filtered_y = 0.0f;
        tracking_filtered_integral_x = tracking_filtered_proportional_x = 0.0f;
        residual_x = residual_y = 0.0f;
        quantization_request_direction_x = 0;
    }
    const auto filter_axis = [&](float desired, float error, float& filtered) {
        if (filtered != 0.0f && filtered * error <= 0.0f) {
            filtered = 0.0f;
            return FilterUpdate::Reset;
        }
        if (initialize_filter) {
            filtered = desired * initial_filter_weight;
            return FilterUpdate::Initialize;
        }
        const float candidate = filtered + (desired - filtered) * effective_smoothing;
        if (candidate * desired < 0.0f) {
            filtered = 0.0f;
            return FilterUpdate::Reset;
        }
        filtered = candidate;
        return FilterUpdate::Smooth;
    };
    if (stage.residual_role || stage.x_error_magnitude <= config.deadzone_pixels) {
        filtered_x = !initialize_filter
            ? filtered_x + (stage.desired_x - filtered_x) * effective_smoothing
            : stage.desired_x * initial_filter_weight;
        stage.x_filter_update = !initialize_filter ? FilterUpdate::Smooth : FilterUpdate::Initialize;
    } else {
        stage.x_filter_update = filter_axis(stage.desired_x, stage.error_x, filtered_x);
    }
    switch (stage.x_filter_update) {
    case FilterUpdate::Reset:
        tracking_filtered_integral_x = 0.0f;
        tracking_filtered_proportional_x = 0.0f;
        break;
    case FilterUpdate::Initialize:
        tracking_filtered_integral_x = stage.tracking_integral_input_x * initial_filter_weight;
        tracking_filtered_proportional_x = stage.tracking_proportional_input_x * initial_filter_weight;
        break;
    case FilterUpdate::Smooth:
        tracking_filtered_integral_x +=
            (stage.tracking_integral_input_x - tracking_filtered_integral_x) * effective_smoothing;
        tracking_filtered_proportional_x +=
            (stage.tracking_proportional_input_x - tracking_filtered_proportional_x) * effective_smoothing;
        break;
    }
    stage.y_filter_update = filter_axis(stage.desired_y, stage.error_y, filtered_y);
    controller_initialized = true;
    controller_lock_active = frame.lock_active;
    controller_has_history = true;
    const float tracking_before_filter_cap_x = filtered_x;
    const float filter_y_limit = effective_max_counts * target_transition_weight;
    const float filter_y_before = std::clamp(filtered_y, -filter_y_limit, filter_y_limit);
    limit_tracking_vector_stage(stage.radial_vector_clamp, filtered_x, filtered_y, filter_y_limit);
    feedforward_y = std::clamp(feedforward_y + (filtered_y - filter_y_before) * stage.anti_windup_alpha,
        -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    if (tracking_before_filter_cap_x != 0.0f) {
        tracking_filtered_integral_x *= filtered_x / tracking_before_filter_cap_x;
        tracking_filtered_proportional_x *= filtered_x / tracking_before_filter_cap_x;
    }
    diagnostics.filter_reset_x = stage.x_filter_update == FilterUpdate::Reset;
    diagnostics.pre_eligibility_filtered_x_counts = filtered_x;
    diagnostics.filtered_integral_x_counts = tracking_filtered_integral_x;
    const float eligible_target_motion_magnitude_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            stage.x_filter_update != FilterUpdate::Reset
        ? stage.target_motion_maintenance_magnitude_x
        : stage.target_motion_maintenance_magnitude_x * stage.pending_alignment_weight;
    diagnostics.target_motion_maintenance_x_counts =
        stage.x_error_direction * eligible_target_motion_magnitude_x;
    const float same_direction_integral_x = std::max(0.0f, stage.x_error_direction * tracking_filtered_integral_x);
    const float preserved_integral_magnitude_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
        ? std::min(same_direction_integral_x, std::max(0.0f,
              stage.x_error_direction * tracking_target_velocity_counts_per_second_x * stage.controller_dt))
        : same_direction_integral_x;
    const float current_position_filtered_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            stage.x_filter_update != FilterUpdate::Reset
        ? filtered_x - tracking_filtered_proportional_x + stage.tracking_proportional_input_x
        : filtered_x;
    const float eligible_filtered_x = stage.x_error_direction * std::min(
        std::max(0.0f, stage.x_error_direction * current_position_filtered_x),
        std::max(stage.target_motion_position_headroom_x, preserved_integral_magnitude_x));
    const float opening_motion_headroom_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            stage.x_filter_update != FilterUpdate::Reset
        ? stage.opening_x_weight * std::max(0.0f,
              eligible_target_motion_magnitude_x - stage.target_motion_position_headroom_x)
        : 0.0f;
    const float remaining_motion_headroom_x = std::max(
        0.0f, stage.target_motion_position_headroom_x + opening_motion_headroom_x -
            std::max(0.0f, stage.x_error_direction * eligible_filtered_x));
    const float integral_x_toward_target = std::max(0.0f, stage.x_error_direction * feedforward_x);
    const float target_motion_request_magnitude_x = std::min(
        remaining_motion_headroom_x,
        std::max(0.0f, eligible_target_motion_magnitude_x -
            integral_x_toward_target * (1.0f - stage.opening_x_weight)));
    const float target_motion_request_x = stage.x_error_direction * target_motion_request_magnitude_x;
    stage.applied_maintenance_request_x = target_motion_request_x;
    float motion_compensated_x = eligible_filtered_x + stage.applied_maintenance_request_x;
    float current_supported_maintenance_x = 0.0f;
    if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            stage.x_filter_update != FilterUpdate::Reset) {
        const float world_common = common_edge_motion(
            track.horizontal_raw_left_motion_x - frame.background_motion_x.dx_roi_pixels,
            track.horizontal_raw_right_motion_x - frame.background_motion_x.dx_roi_pixels);
        if (world_common * tracking_target_velocity_counts_per_second_x > 0.0f) {
            const float observation_dt = std::chrono::duration<float>(
                frame.background_motion_x.captured_at -
                frame.background_motion_x.previous_captured_at).count();
            const float current_supported_motion = std::fabs(0.5f * (
                track.horizontal_raw_left_motion_x + track.horizontal_raw_right_motion_x) -
                frame.background_motion_x.dx_roi_pixels) *
                frame.source_pixels_per_roi_pixel_x / stage.tracking_plant_pixels_per_count_x *
                stage.controller_dt / observation_dt;
            const float supported_maintenance = std::copysign(current_supported_motion, world_common);
            if (std::isfinite(current_supported_motion)) {
                current_supported_maintenance_x = supported_maintenance;
                if (world_common * stage.error_x != 0.0f) {
                    const float maintenance_direction = std::copysign(1.0f, supported_maintenance);
                    const float integral_credit = std::min(
                        std::max(0.0f, maintenance_direction * tracking_filtered_integral_x),
                        std::max(0.0f, maintenance_direction * eligible_filtered_x));
                    stage.applied_maintenance_request_x = maintenance_direction * std::max(
                        0.0f, std::fabs(supported_maintenance) - integral_credit);
                    motion_compensated_x = eligible_filtered_x + stage.applied_maintenance_request_x;
                    // 目标已明显偏离（>4px）时，禁止与误差反向的维护项把控制命令推向远离目标的方向（防止开镜光流失真反向漂移），
                    // 同时保留同向 PI 追赶分量，避免清零造成大误差死锁滞后。
                    if ((config.human_trajectory_enabled || frame.is_sniper) &&
                        world_common * stage.error_x < 0.0f &&
                        std::fabs(stage.error_x) > std::max(config.deadzone_pixels * 2.0f, 4.0f) &&
                        motion_compensated_x * stage.error_x < 0.0f) {
                        motion_compensated_x = (eligible_filtered_x * stage.error_x > 0.0f)
                            ? eligible_filtered_x : 0.0f;
                        stage.applied_maintenance_request_x = 0.0f;
                    }
                    diagnostics.target_motion_maintenance_x_counts = supported_maintenance;
                }
            }
        }
    }
    const float residual_position_direction = stage.background_role
        ? (stage.residual_position_request > 0.0f ? 1.0f : (stage.residual_position_request < 0.0f ? -1.0f : 0.0f))
        : stage.x_error_direction;
    const float projected_pi = residual_position_direction *
        std::max(0.0f, residual_position_direction * filtered_x);
    float residual_eligible_pi = stage.background_role && !config.enable_delay_compensation
        ? filtered_x : projected_pi;
    float residual_eligible_p = tracking_filtered_proportional_x *
        (filtered_x != 0.0f ? residual_eligible_pi / filtered_x : 1.0f);
    if (stage.residual_role && stage.background_role && config.enable_delay_compensation) {
        const float projected_p = residual_position_direction *
            std::max(0.0f, residual_position_direction * tracking_filtered_proportional_x);
        const float separated_pi = projected_p + tracking_filtered_integral_x;
        const float extra_pi = separated_pi - projected_pi;
        const bool supported_direction =
            extra_pi * stage.nominal_request > 0.0f || extra_pi * stage.error_x > 0.0f;
        float support = supported_direction && std::fabs(extra_pi) > 1e-6f
            ? std::min(1.0f, std::fabs(stage.nominal_request) / std::fabs(extra_pi)) : 0.0f;
        // 消除横移视差跟枪时 |execution_error_x| 刚落入 (0, deadzone] 瞬间将同侧积分从 100% 阶跃斩零引发的 ~30Hz 锯齿抖动：
        // 仅当源误差仍显著位于死区外 (> 2.5*deadzone)、在途指令尚未覆盖源误差 (execution_error_x 与 error_x 同向)
        // 且积分与源误差同向时，按 |execution_error_x| / deadzone 线性连续承接同侧积分，严保静态归零与零过冲契约。
        if (config.deadzone_pixels > 0.0f &&
            residual_position_direction == 0.0f &&
            std::fabs(stage.error_x) > 2.5f * config.deadzone_pixels &&
            stage.execution_error_x * stage.error_x > 0.0f &&
            tracking_filtered_integral_x * stage.error_x > 0.0f &&
            extra_pi * stage.error_x > 0.0f) {
            const float parallax_hold = std::clamp(
                std::fabs(stage.execution_error_x) / config.deadzone_pixels, 0.0f, 1.0f);
            support = std::max(support, parallax_hold);
        }
        residual_eligible_pi += support * extra_pi;
        residual_eligible_p += support * (projected_p - residual_eligible_p);
    }
    if (stage.residual_role) {
        stage.applied_maintenance_request_x = stage.nominal_request;
        motion_compensated_x = residual_eligible_pi + stage.nominal_request;
        if ((config.human_trajectory_enabled || frame.is_sniper) &&
            !lead_active &&
            std::fabs(stage.error_x) > std::max(config.deadzone_pixels * 2.0f, 3.5f) &&
            motion_compensated_x * stage.error_x < 0.0f) {
            motion_compensated_x = (residual_eligible_pi * stage.error_x > 0.0f)
                ? residual_eligible_pi : 0.0f;
            stage.applied_maintenance_request_x = 0.0f;
        }
    }
    const float allocation_total_before_cap = motion_compensated_x;
    const float allocation_m_before_cap = stage.residual_role ? stage.nominal_request : 0.0f;
    const float floating_position_before_cap = stage.residual_role
        ? residual_eligible_p
        : (current_position_filtered_x != 0.0f
            ? (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                    stage.x_filter_update != FilterUpdate::Reset
                ? stage.tracking_proportional_input_x : tracking_filtered_proportional_x) *
                (eligible_filtered_x / current_position_filtered_x)
            : 0.0f);
    float motion_compensated_y = filtered_y;
    if (motion_compensated_y * stage.error_y > 0.0f) {
        float unseen_y = 0.0f;
        const auto cutoff = frame.captured_at - std::chrono::duration_cast<
            std::chrono::steady_clock::duration>(std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
        for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
            const auto& entry = issued_commands[(issued_command_next + issued_commands.size() - 1U - offset) % issued_commands.size()];
            const auto stamp = entry.issued_at;
            if (stamp <= cutoff) continue;
            if (stamp <= current_controller_at) unseen_y += entry.dy_counts;
        }
        if (const auto external = external_motion_issued_sum(frame.external_motion, cutoff, current_controller_at))
            unseen_y += static_cast<float>(external->second);
        const float direction_y = stage.error_y > 0.0f ? 1.0f : -1.0f;
        const float total_y_budget_counts = config.plant_source_pixels_per_count_y > 0.0f
            ? std::fabs(stage.error_y) / config.plant_source_pixels_per_count_y
            : std::fabs(stage.error_y) * config.counts_per_pixel_y / kControllerPendingCommandResponse;
        const float remaining_y_counts = std::max(0.0f,
            total_y_budget_counts - std::max(0.0f, direction_y * unseen_y));
        const float constrained_y = direction_y * std::min(std::fabs(motion_compensated_y), remaining_y_counts);
        feedforward_y = std::clamp(feedforward_y + (constrained_y - motion_compensated_y) * stage.anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
        motion_compensated_y = constrained_y;
    }
    const float allocation_y_before = std::clamp(motion_compensated_y,
        -effective_max_counts, effective_max_counts);
    limit_tracking_vector_stage(stage.radial_vector_clamp, motion_compensated_x, motion_compensated_y, effective_max_counts);
    feedforward_y = std::clamp(feedforward_y + (motion_compensated_y - allocation_y_before) * stage.anti_windup_alpha,
        -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    const float accepted_maintenance_after_cap_x = stage.residual_role
        ? allocation_m_before_cap * (allocation_total_before_cap != 0.0f
              ? motion_compensated_x / allocation_total_before_cap : 1.0f)
        : motion_compensated_x - eligible_filtered_x;
    const float reported_filtered_x = stage.residual_role
        ? motion_compensated_x - accepted_maintenance_after_cap_x : eligible_filtered_x;
    diagnostics.modelled_response_x_counts = accepted_maintenance_after_cap_x;
    const float error_direction_x = stage.error_x > 0.0f ? 1.0f : (stage.error_x < 0.0f ? -1.0f : 0.0f);
    const float same_direction_request_x = std::max(0.0f, error_direction_x * motion_compensated_x);
    const bool derivative_closing_evidence_x =
        !stage.use_current_common_motion_x || stage.error_x * stage.current_common_motion_x < 0.0f;
    const float closing_slope_x = derivative_closing_evidence_x
        ? std::max(0.0f, -error_direction_x * tracking_error_derivative_x) : 0.0f;
    const float damping_zone_weight = (config.human_trajectory_enabled || frame.is_sniper)
        ? std::clamp((36.0f - std::fabs(stage.error_x)) / 14.0f, 0.0f, 1.0f)
        : 1.0f;
    const float derivative_damping_x = std::min(
        same_direction_request_x,
        kTrackingErrorDerivativeGainSeconds * closing_slope_x *
            config.counts_per_pixel_x * damping_zone_weight);
    diagnostics.closing_response_tapered_x = false;
    shaped_x = motion_compensated_x - error_direction_x * derivative_damping_x;
    shaped_y = motion_compensated_y;
    const float before_transition_x = shaped_x;
    const float before_transition_y = shaped_y;
    if (target_transition_active) {
        limit_tracking_vector_stage(stage.radial_vector_clamp, shaped_x, shaped_y, effective_max_counts * target_transition_weight);
    }
    const float transition_accept_x = before_transition_x != 0.0f ? shaped_x / before_transition_x : 1.0f;
    const float zone_radius = std::min(frame.roi_width, frame.roi_height) *
        0.5f * config.soft_zone_radius_percent / 100.0f;
    const auto zone_strength = [&](float roi_error) {
        if (zone_radius <= 0.0f || config.soft_zone_min_strength == 1.0f) return 1.0f;
        const float t = std::clamp(std::fabs(roi_error) / zone_radius, 0.0f, 1.0f);
        return config.soft_zone_min_strength + (1.0f - config.soft_zone_min_strength) * t * t * (3.0f - 2.0f * t);
    };
    float soft_x = zone_strength(feedback_target_x - frame.control_center_x);
    if (soft_x < 1.0f) {
        float capture_weight_x = 0.0f;
        if (track.matched_observation_valid) {
            const float center_x = 0.5f * (track.matched_observation_x1 + track.matched_observation_x2);
            const float half_width = (track.matched_observation_x2 - track.matched_observation_x1) *
                config.body_aim_range_percent / 200.0f;
            float safe_min_x = center_x - half_width;
            float safe_max_x = center_x + half_width;
            if (track.current_body_anchor && !track.matched_observation_head_only) {
                safe_min_x = std::max(safe_min_x, track.current_body_anchor->visible_min_x);
                safe_max_x = std::min(safe_max_x, track.current_body_anchor->visible_max_x);
            }
            if (std::isfinite(safe_min_x) && std::isfinite(safe_max_x) && safe_max_x > safe_min_x) {
                const float safe_center = 0.5f * (safe_min_x + safe_max_x);
                const float safe_half_width = 0.5f * (safe_max_x - safe_min_x);
                const float depth = std::clamp(
                    1.0f - std::fabs(frame.control_center_x - safe_center) / safe_half_width, 0.0f, 1.0f);
                capture_weight_x = depth * depth * (3.0f - 2.0f * depth);
            }
        }
        soft_x = 1.0f - capture_weight_x * (1.0f - soft_x);
    }
    float soft_y = zone_strength(feedback_target_y - frame.control_center_y);
    shaped_x *= soft_x;
    shaped_y *= soft_y;
    float accepted_soft_maintenance = accepted_maintenance_after_cap_x * transition_accept_x * soft_x;
    float soft_allocation_accept_x = 1.0f;
    if (soft_x < 1.0f && stage.residual_role && stage.background_role &&
            stage.nominal_request != 0.0f && current_supported_maintenance_x != 0.0f) {
        const float supported_fraction = static_cast<float>(std::clamp(
            static_cast<double>(current_supported_maintenance_x) / stage.nominal_request, 0.0, 1.0));
        const float restored_maintenance = accepted_maintenance_after_cap_x *
            transition_accept_x * supported_fraction * (1.0f - soft_x);
        shaped_x += restored_maintenance;
        accepted_soft_maintenance += restored_maintenance;
        const float requested_soft_x = shaped_x;
        const float allocation_limit = effective_max_counts * target_transition_weight;
        limit_tracking_vector_stage(stage.radial_vector_clamp, shaped_x, shaped_y, allocation_limit);
        soft_allocation_accept_x = requested_soft_x != 0.0f
            ? shaped_x / requested_soft_x : (allocation_limit > 0.0f ? 1.0f : 0.0f);
        accepted_soft_maintenance *= soft_allocation_accept_x;
    }
    float position_accept_x = 1.0f;
    const float supported_maintenance_fraction = stage.residual_role && stage.background_role && stage.nominal_request != 0.0f
        ? static_cast<float>(std::clamp(static_cast<double>(current_supported_maintenance_x) /
            stage.nominal_request, 0.0, 1.0)) : 0.0f;
    const float protected_maintenance = accepted_maintenance_after_cap_x *
        transition_accept_x * supported_maintenance_fraction * soft_allocation_accept_x;
    const float position_x = shaped_x - protected_maintenance;
    const float reference_x = stage.error_x;
    const float reference_y = stage.error_y;
    const bool suppress_x_for_small_y =
        (config.human_trajectory_enabled || frame.is_sniper) &&
        std::fabs(reference_x) > 2.2f * std::fabs(reference_y) &&
        std::fabs(shaped_y) < 1.2f;
    if (stage.coordinated_path && !suppress_x_for_small_y &&
        position_x * reference_x > 0.0f && shaped_y * reference_y > 0.0f) {
        const float progress = std::min(position_x / reference_x, shaped_y / reference_y);
        const auto axis_weight = [&](float error) {
            if (config.deadzone_pixels <= 0.0f) return 1.0f;
            const float t = std::clamp(
                (std::fabs(error) - 2.0f * config.deadzone_pixels) / (6.0f * config.deadzone_pixels),
                0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        const float weight = std::min(axis_weight(stage.error_x), axis_weight(stage.error_y));
        const float synchronized_x = position_x + weight * (reference_x * progress - position_x);
        shaped_y += weight * (reference_y * progress - shaped_y);
        position_accept_x = synchronized_x / position_x;
        shaped_x = synchronized_x + protected_maintenance;
        if ((config.human_trajectory_enabled || frame.is_sniper) &&
            !lead_active &&
            std::fabs(stage.error_x) > std::max(config.deadzone_pixels * 2.0f, 3.5f) &&
            shaped_x * stage.error_x < 0.0f) {
            shaped_x = (synchronized_x * stage.error_x > 0.0f) ? synchronized_x : 0.0f;
            accepted_soft_maintenance = shaped_x - synchronized_x;
        } else {
            accepted_soft_maintenance = protected_maintenance +
                (accepted_soft_maintenance - protected_maintenance) * position_accept_x;
        }
        const float requested_x = shaped_x;
        limit_tracking_vector_stage(stage.radial_vector_clamp, shaped_x, shaped_y, effective_max_counts * target_transition_weight);
        const float accept = requested_x != 0.0f ? shaped_x / requested_x : 1.0f;
        accepted_soft_maintenance *= accept;
        soft_allocation_accept_x *= accept;
    }
    const float takeover_accept = std::fabs(shaped_y) > vertical_allowance
        ? vertical_allowance / std::fabs(shaped_y) : 1.0f;
    shaped_x *= takeover_accept;
    shaped_y *= takeover_accept;
    accepted_soft_maintenance *= takeover_accept;
    soft_allocation_accept_x *= takeover_accept;
    if (!stage.residual_role && shaped_x != before_transition_x) {
        feedforward_x = std::clamp(feedforward_x + (shaped_x - before_transition_x) * stage.anti_windup_alpha,
            -effective_max_counts, effective_max_counts);
    }
    if (shaped_y != before_transition_y) {
        feedforward_y = std::clamp(feedforward_y + (shaped_y - before_transition_y) * stage.anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    }
    diagnostics.modelled_response_x_counts = accepted_soft_maintenance;
    const double floating_position_after = static_cast<double>(floating_position_before_cap) *
        (allocation_total_before_cap != 0.0f ? motion_compensated_x / allocation_total_before_cap : 1.0f) -
        error_direction_x * derivative_damping_x;
    const float accepted_position_x = representable_float(floating_position_after)
        ? static_cast<float>(floating_position_after) * transition_accept_x * soft_x *
            soft_allocation_accept_x * position_accept_x : 0.0f;
    if (stage.residual_role) {
        const float accepted_m = accepted_soft_maintenance;
        const float accepted_pi = shaped_x - accepted_m;
        const double raw_aw_delta = (stage.background_role
            ? static_cast<double>(accepted_pi) - accepted_position_x - stage.proposed_residual_counts
            : static_cast<double>(accepted_pi) - stage.residual_pi_request) * stage.anti_windup_alpha;
        double next_residual = static_cast<double>(model_residual_x.counts) + raw_aw_delta;
        if (frame.lock_active && target_transition_active &&
            static_cast<double>(stage.error_x) * next_residual < 0.0 &&
            static_cast<double>(stage.error_x) * static_cast<double>(model_residual_x.counts) >= 0.0) {
            next_residual = 0.0;
        }
        model_residual_x.counts = static_cast<float>(std::clamp(
            next_residual,
            -static_cast<double>(effective_max_counts),
            static_cast<double>(effective_max_counts)));
        model_residual_x.float_total_rate = shaped_x / stage.controller_dt;
        model_residual_x.float_nominal_rate = accepted_m / stage.controller_dt;
    }

    model_residual_x.float_position_counts = accepted_position_x;
    model_residual_x.previous_source_p = stage.proportional_x;
    shaper_initialized = true;
    if (stage.y_filter_update == FilterUpdate::Reset) residual_y = 0.0f;
    const bool output_slew_enabled = config.output_slew_counts_per_second > 0.0f;
    const float effective_slew_cps = frame.is_sniper && output_slew_enabled
        ? std::max(config.output_slew_counts_per_second, 620.0f)
        : config.output_slew_counts_per_second;
    const float output_slew_step = output_slew_enabled
        ? effective_slew_cps * stage.controller_dt : 0.0f;
    const auto ramp_output_axis = [&](float requested, float previous) {
        if (!output_slew_enabled || requested == previous) return requested;
        if (requested == 0.0f) return 0.0f;
        if (previous != 0.0f && (requested > 0.0f) != (previous > 0.0f)) {
            return 0.0f;
        }
        if (std::fabs(requested) <= std::fabs(previous)) return requested;
        const float step = std::clamp(requested - previous, -output_slew_step, output_slew_step);
        return previous + step;
    };
    const float ramped_x = ramp_output_axis(shaped_x, previous_command_x);
    const float ramped_y = ramp_output_axis(shaped_y, previous_command_y);
    if (!stage.residual_role && ramped_x != shaped_x) {
        feedforward_x = std::clamp(feedforward_x + (ramped_x - shaped_x) * stage.anti_windup_alpha,
            -effective_max_counts, effective_max_counts);
    }
    if (ramped_y != shaped_y) {
        feedforward_y = std::clamp(feedforward_y + (ramped_y - shaped_y) * stage.anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    }
    shaped_x = ramped_x;
    shaped_y = ramped_y;
    if (frame.lock_active &&
        (config.human_trajectory_enabled ||
         (config.pistol_three_stage_reaim_enabled && frame.is_single_tap_pistol))) {
        const float pre_human_x = shaped_x;
        const float pre_human_y = shaped_y;
        float kinematic_cap = effective_max_counts;
        if (config.human_trajectory_enabled &&
            active_human_guidance.flick_active &&
            active_human_guidance.envelope_cap_counts > 0.0f) {
            kinematic_cap = std::min(kinematic_cap, active_human_guidance.envelope_cap_counts);
        }
        if (config.pistol_three_stage_reaim_enabled && frame.is_single_tap_pistol &&
            active_pistol_cap > 0.0f) {
            kinematic_cap = std::min(kinematic_cap, active_pistol_cap);
        }
        if (kinematic_cap < effective_max_counts) {
            clamp_tracking_vector(shaped_x, shaped_y, kinematic_cap);
        }

        // Smith Predictor 在途未见位移补偿与终点零过冲着陆制动（贯穿 human_trajectory 全程，不因 flick_active 结束而断电）：
        // 彻底根除 15~22ms 视觉环路延迟下积分器在靶心门口把准星推穿靶心再反向折返造成的末端 S 钩。
        if (config.human_trajectory_enabled && !active_pistol_freeze_integral && !frame.recoil_y_owned) {
            const float plant_y = config.plant_source_pixels_per_count_y > 0.0f
                ? config.plant_source_pixels_per_count_y : 0.5215f;
            const float plant_x = stage.tracking_plant_pixels_per_count_x > 0.0f
                ? stage.tracking_plant_pixels_per_count_x : plant_y;

            float unseen_arc_x = 0.0f;
            float unseen_arc_y = 0.0f;
            if (config.enable_delay_compensation && config.control_delay_ms > 0.0f) {
                // 视觉环路至少覆盖 control_delay_ms 与 4 帧采样窗口中的较大者，确保在途 FIFO 不漏计第 4 帧
                const float safe_delay_s = std::max(config.control_delay_ms / 1000.0f, stage.controller_dt * 4.1f);
                const auto cutoff = frame.captured_at - std::chrono::duration_cast<
                    std::chrono::steady_clock::duration>(std::chrono::duration<float>(safe_delay_s));
                for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
                    const auto& entry = issued_commands[
                        (issued_command_next + issued_commands.size() - 1U - offset) % issued_commands.size()];
                    if (entry.issued_at <= cutoff) continue;
                    if (entry.issued_at <= current_controller_at) {
                        unseen_arc_x += entry.dx_counts;
                        unseen_arc_y += entry.dy_counts;
                    }
                }
                if (const auto external = external_motion_issued_sum(
                        frame.external_motion, cutoff, current_controller_at)) {
                    unseen_arc_x += static_cast<float>(external->first);
                    unseen_arc_y += static_cast<float>(external->second);
                }
            }
            const float pred_err_x = stage.error_x - unseen_arc_x * plant_x;
            const float pred_err_y = stage.error_y - unseen_arc_y * plant_y;
            const float pred_err_mag = std::hypot(pred_err_x, pred_err_y);

            float braked_x = shaped_x;
            float braked_y = shaped_y;
            if (!stage.background_role && !lead_active &&
                config.enable_delay_compensation && config.control_delay_ms > 0.0f) {
                if (braked_x * stage.error_x > 0.0f) {
                    if (pred_err_x * stage.error_x <= 0.0f) {
                        braked_x = 0.0f;
                        model_residual_x.counts = 0.0f;
                        feedforward_x = 0.0f;
                    } else {
                        const float rem_x_cnt = std::fabs(pred_err_x) / plant_x;
                        if (std::fabs(braked_x) > rem_x_cnt) {
                            braked_x = std::copysign(rem_x_cnt, braked_x);
                            model_residual_x.counts *= 0.25f;
                        }
                    }
                }
                if (braked_y * stage.error_y > 0.0f &&
                    !(active_human_guidance.flick_active &&
                      active_human_guidance.arc_sign != 0.0f &&
                      active_human_guidance.rising_arc_phase)) {
                    if (pred_err_y * stage.error_y <= 0.0f) {
                        braked_y = 0.0f;
                        feedforward_y = 0.0f;
                    } else {
                        const float rem_y_cnt = std::fabs(pred_err_y) / plant_y;
                        if (std::fabs(braked_y) > rem_y_cnt) {
                            braked_y = std::copysign(rem_y_cnt, braked_y);
                        }
                    }
                }
            }

            if (active_human_guidance.flick_active) {
                float aligned_x = braked_x;
                float aligned_y = braked_y;

                // 1. 无锁死双轴射线协调（基于扣除在途指令后的预测剩余误差）：
                //    消除 X/Y 增益、导数阻尼与延迟不对称引发的对角曲棍球折线/S弯，同时规避 OPT2 小轴死区锁死大轴。
                if (pred_err_mag > std::max(config.deadzone_pixels * 1.5f, 2.2f) &&
                    pred_err_x * stage.error_x >= 0.0f && pred_err_y * stage.error_y >= 0.0f &&
                    !stage.background_role && !lead_active) {
                    const float ray_x = pred_err_x / pred_err_mag;
                    const float ray_y = pred_err_y / pred_err_mag;
                    const float v_ray = braked_x * ray_x + braked_y * ray_y;
                    if (v_ray > 0.0f && braked_x * stage.error_x >= 0.0f && braked_y * stage.error_y >= 0.0f) {
                        const float max_step_x = std::fabs(pred_err_x) / plant_x;
                        const float max_step_y = std::fabs(pred_err_y) / plant_y;
                        const float target_ray_x = std::clamp(v_ray * ray_x, -max_step_x, max_step_x);
                        const float target_ray_y = std::clamp(v_ray * ray_y, -max_step_y, max_step_y);
                        aligned_x = braked_x + 0.85f * (target_ray_x - braked_x);
                        aligned_y = braked_y + 0.85f * (target_ray_y - braked_y);
                    }
                }

                // 2. 空间进度参数化的单侧无拐点浅 C 弧导引（彻底切断双重注入与延迟反抽 S 形振荡）：
                float cand_x = aligned_x;
                float cand_y = aligned_y;
                if (active_human_guidance.arc_sign != 0.0f &&
                    active_human_guidance.max_arc_counts > 0.5f &&
                    active_human_guidance.start_phys_counts > 8.0f) {
                    const float ux = active_human_guidance.chord_dir_x;
                    const float uy = active_human_guidance.chord_dir_y;
                    const float nx = -uy;
                    const float ny = ux;
                    const float sigma = active_human_guidance.arc_sign;
                    const float v_along = aligned_x * ux + aligned_y * uy;
                    const float v_base_perp = aligned_x * nx + aligned_y * ny;
                    const float obs_perp_cnt = -(stage.error_x * nx + stage.error_y * ny) / plant_y;
                    const float unseen_perp_cnt = unseen_arc_x * nx + unseen_arc_y * ny;
                    const float pred_perp_cnt = obs_perp_cnt + unseen_perp_cnt;
                    const float signed_arch_pred = sigma * pred_perp_cnt;

                    const float start_px = active_human_guidance.start_phys_counts * plant_y;
                    const float pred_rem_along_px = pred_err_x * ux + pred_err_y * uy;
                    const float s_pred_cur = start_px > 1.0f
                        ? std::max(active_human_guidance.spatial_progress_s,
                                   std::clamp(1.0f - pred_rem_along_px / start_px, 0.0f, 1.0f))
                        : active_human_guidance.spatial_progress_s;

                    if (v_along > 0.15f) {
                        const float ds = v_along / active_human_guidance.start_phys_counts;
                        const float s_next = std::clamp(s_pred_cur + ds, 0.0f, 1.0f);
                        float v_final_perp = v_base_perp;
                        if (s_next <= active_human_guidance.arc_peak_s) {
                            const float bump_next = smooth_unilateral_c_arc_shape(
                                s_next, active_human_guidance.arc_peak_s, active_human_guidance.arc_end_s);
                            const float target_arch = active_human_guidance.max_arc_counts * bump_next;
                            const float cur_pos_arch = std::max(0.0f, signed_arch_pred);
                            if (target_arch > cur_pos_arch) {
                                const float needed = std::min({
                                    target_arch - cur_pos_arch,
                                    0.26f * v_along,
                                    2.4f});
                                const float same_side_base = (sigma * v_base_perp > 0.0f) ? (sigma * v_base_perp) : 0.0f;
                                v_final_perp = sigma * std::min(std::max(needed, same_side_base + 0.5f * needed), 2.8f);
                                if (std::fabs(ny) > 0.5f && feedforward_y * v_final_perp < 0.0f) {
                                    feedforward_y *= 0.35f;
                                }
                            }
                        } else {
                            if (signed_arch_pred > 0.25f) {
                                if (sigma * v_final_perp > 0.0f) {
                                    v_final_perp = 0.0f;
                                } else {
                                    const float max_return = 0.80f * signed_arch_pred;
                                    if (-sigma * v_final_perp > max_return) {
                                        v_final_perp = -sigma * max_return;
                                    }
                                }
                            } else if (signed_arch_pred <= 0.25f && (-sigma * v_final_perp) > 0.0f &&
                                       std::fabs(pred_err_x * nx + pred_err_y * ny) <= config.deadzone_pixels * 1.6f) {
                                v_final_perp = 0.0f;
                                if (std::fabs(ny) > 0.5f && (-sigma * feedforward_y * ny) > 0.0f) {
                                    feedforward_y = 0.0f;
                                }
                            }
                        }
                        cand_x = v_along * ux + v_final_perp * nx;
                        cand_y = v_along * uy + v_final_perp * ny;
                    }
                }

                // 3. 双轴对称单调象限硬护栏（Y 轴存在 >=5px 真实误差时保底 0.72，防浅 C 弧吃掉 Y 引发 L 钩）：
                const auto guard_monotonic_axis = [](float cand, float base_aligned, float axis_err, bool is_y) noexcept {
                    const float floor_err_thr = is_y ? 5.0f : 10.0f;
                    const float floor_ratio = is_y ? 0.72f : 0.45f;
                    if (std::fabs(axis_err) >= floor_err_thr && base_aligned * axis_err > 0.0f) {
                        const float floor_mag = floor_ratio * std::fabs(base_aligned);
                        if (cand * axis_err < 0.0f || std::fabs(cand) < floor_mag) {
                            return std::copysign(floor_mag, base_aligned);
                        }
                    }
                    if (std::fabs(axis_err) > 3.5f && cand * axis_err < 0.0f) {
                        return (base_aligned * axis_err > 0.0f) ? (0.35f * base_aligned) : 0.0f;
                    }
                    return cand;
                };
                shaped_x = guard_monotonic_axis(cand_x, aligned_x, stage.error_x, false);
                shaped_y = guard_monotonic_axis(cand_y, aligned_y, stage.error_y, true);
            } else {
                shaped_x = braked_x;
                shaped_y = braked_y;
            }
            const float post_arc_cap = (config.pistol_three_stage_reaim_enabled && frame.is_single_tap_pistol)
                ? kinematic_cap
                : std::min(effective_max_counts, std::max(kinematic_cap * 1.05f, kinematic_cap + 0.35f));
            clamp_tracking_vector(shaped_x, shaped_y, post_arc_cap);
        }

        // Anti-Windup 回写：当 Fitts 包络或着陆制动压低了输出时，同步抑制后台积分与低通残差，
        // 严禁在拉枪减速期偷蓄满额积分在靶心门口决堤炸穿靶心。
        if (!stage.background_role && !lead_active) {
            if (std::fabs(pre_human_x) > 1e-4f && std::fabs(shaped_x) < std::fabs(pre_human_x) &&
                shaped_x * pre_human_x >= 0.0f) {
                const float ratio_x = std::clamp(std::fabs(shaped_x) / std::fabs(pre_human_x), 0.0f, 1.0f);
                model_residual_x.counts *= (0.35f + 0.65f * ratio_x);
                feedforward_x *= (0.35f + 0.65f * ratio_x);
            }
            if (std::fabs(pre_human_y) > 1e-4f && std::fabs(shaped_y) < std::fabs(pre_human_y) &&
                shaped_y * pre_human_y >= 0.0f) {
                const float ratio_y = std::clamp(std::fabs(shaped_y) / std::fabs(pre_human_y), 0.0f, 1.0f);
                feedforward_y *= (0.35f + 0.65f * ratio_y);
            }
        }
        ramped_command_x = shaped_x;
        ramped_command_y = shaped_y;
        if (config.human_trajectory_enabled && !active_pistol_freeze_integral &&
            (active_human_guidance.ou_jitter_x_counts != 0.0f ||
             active_human_guidance.ou_jitter_y_counts != 0.0f)) {
            const auto add_safe_jitter = [](float base, float jitter) noexcept {
                if (base == 0.0f) return 0.0f;
                const float sum = base + jitter;
                return (sum * base > 0.0f) ? sum : base * 0.25f;
            };
            shaped_x = add_safe_jitter(shaped_x, active_human_guidance.ou_jitter_x_counts);
            if (!frame.recoil_y_owned) {
                shaped_y = add_safe_jitter(shaped_y, active_human_guidance.ou_jitter_y_counts);
            }
            clamp_tracking_vector(shaped_x, shaped_y, effective_max_counts);
        }
    } else {
        ramped_command_x = shaped_x;
        ramped_command_y = shaped_y;
    }
    diagnostics.desired_x_counts = shaped_x;
    diagnostics.filtered_x_counts = reported_filtered_x;
    diagnostics.shaped_x_counts = shaped_x;
}

// 阶段 3：亚像素计数残差积累、符号保护与向量整数限幅
void Aim::Impl::quantize_and_clamp_tracking(
    const AimFrame& frame,
    TrackingControlStage& stage,
    AimControlDiagnostics& diagnostics,
    AimCommand& command) noexcept {
    using FilterUpdate = TrackingControlStage::FilterUpdate;

    command.sequence = frame.sequence;
    command.captured_at = frame.captured_at;
    stage.independently_rounded_x = static_cast<int>(std::lround(shaped_x));
    float quantized_x = shaped_x;
    if (stage.x_filter_update == FilterUpdate::Reset) {
        residual_x = 0.0f;
        quantization_request_direction_x = 0;
    }
    const bool quantization_residual_continuity_x = frame.lock_active &&
        (stage.x_error_magnitude > config.deadzone_pixels || stage.applied_maintenance_request_x != 0.0f) &&
        stage.x_filter_update != FilterUpdate::Reset;
    const bool quantization_residual_eligible_x =
        frame.lock_active &&
        (stage.x_error_magnitude > config.deadzone_pixels || stage.applied_maintenance_request_x != 0.0f) &&
        std::fabs(shaped_x) > 0.001f;
    if (quantization_residual_eligible_x) {
        const int request_direction = shaped_x > 0.0f ? 1 : -1;
        if (quantization_request_direction_x != 0 && quantization_request_direction_x != request_direction) {
            residual_x = 0.0f;
        }
        quantization_request_direction_x = request_direction;
        diagnostics.residual_before_quantization_x_counts = residual_x;
        quantized_x += residual_x;
        command.dx_counts = static_cast<int>(std::lround(quantized_x));
        if (command.dx_counts != 0 && command.dx_counts * shaped_x < 0.0f) {
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
            diagnostics.residual_before_quantization_x_counts = 0.0f;
            quantized_x = shaped_x;
            command.dx_counts = stage.independently_rounded_x;
        }
    } else {
        if (!quantization_residual_continuity_x) {
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
        }
        diagnostics.residual_before_quantization_x_counts = 0.0f;
        command.dx_counts = stage.independently_rounded_x;
    }
    float quantized_y = shaped_y;
    const bool quantization_residual_eligible_y =
        frame.lock_active && std::fabs(stage.error_y) > config.deadzone_pixels && std::fabs(shaped_y) > 0.001f;
    if (quantization_residual_eligible_y) {
        quantized_y += residual_y;
        command.dy_counts = static_cast<int>(std::lround(quantized_y));
        if (command.dy_counts != 0 && command.dy_counts * shaped_y < 0.0f) {
            residual_y = 0.0f;
            quantized_y = shaped_y;
            command.dy_counts = static_cast<int>(std::lround(shaped_y));
        }
    } else {
        residual_y = 0.0f;
        command.dy_counts = static_cast<int>(std::lround(shaped_y));
    }
    stage.quantized_command_y = command.dy_counts;
    stage.quantized_command_x = command.dx_counts;
    if (frame.recoil_y_owned) {
        command.dy_counts = 0;
        residual_y = 0.0f;
    }
    const float effective_max_counts = frame.is_sniper
        ? std::max(config.max_counts_per_frame, 11.5f)
        : config.max_counts_per_frame;
    const float transfer_cap = config.recoil_x_transfer_max_counts_per_frame *
        std::clamp(config.recoil_human_slew_match_ratio, 0.75f, 1.35f);
    const bool enable_transfer_boost = config.recoil_x_transfer_max_counts_per_frame > 3.001f;
    const float effective_command_limit = frame.recoil_y_owned
        ? std::min(effective_max_counts,
                   (stage.recoil_x_transfer_active && enable_transfer_boost) ? transfer_cap : 3.0f)
        : effective_max_counts;
    limit_tracking_command_stage(stage.radial_vector_clamp, command.dx_counts, command.dy_counts, effective_command_limit);
    residual_x = quantization_residual_eligible_x
        ? (command.dx_counts == stage.quantized_command_x
            ? quantized_x - static_cast<float>(stage.quantized_command_x) : 0.0f)
        : (quantization_residual_continuity_x ? residual_x : 0.0f);
    if (command.dx_counts != stage.quantized_command_x) quantization_request_direction_x = 0;
    residual_y = quantization_residual_eligible_y && command.dy_counts == stage.quantized_command_y
        ? quantized_y - static_cast<float>(stage.quantized_command_y) : 0.0f;
}

// 阶段 4：更新死区/量化诊断、刷新历史滤波器/上帧指令并记入已发队列
bool Aim::Impl::commit_tracking_diagnostics(
    const AimFrame& frame,
    std::chrono::steady_clock::time_point current_controller_at,
    const TrackingControlStage& stage,
    AimControlDiagnostics& diagnostics,
    AimCommand& command) noexcept {
    using FilterUpdate = TrackingControlStage::FilterUpdate;

    diagnostics.quantization_zero_x = command.dx_counts == 0 && std::fabs(shaped_x) > 0.001f;
    diagnostics.deadzone_quiet =
        stage.x_error_magnitude <= config.deadzone_pixels &&
        stage.vertical_error_magnitude <= config.deadzone_pixels &&
        command.dx_counts == 0 && command.dy_counts == 0;
    if (stage.x_filter_update == FilterUpdate::Reset) {
        filtered_x = stage.desired_x * config.smoothing;
        tracking_filtered_integral_x = stage.tracking_integral_input_x * config.smoothing;
        tracking_filtered_proportional_x = stage.tracking_proportional_input_x * config.smoothing;
    }
    previous_command_x = command.dx_counts == stage.quantized_command_x
        ? ramped_command_x : static_cast<float>(command.dx_counts);
    previous_command_y = command.dy_counts == stage.quantized_command_y
        ? ramped_command_y : static_cast<float>(command.dy_counts);
    record_issued_command(frame, current_controller_at,
        static_cast<float>(command.dx_counts), static_cast<float>(command.dy_counts));
    return command.dx_counts != 0 || command.dy_counts != 0;
}

bool Aim::Impl::control_tracking(const AimFrame& frame, const Track& track,
                                 float feedback_target_x, float feedback_target_y,
                                 std::chrono::steady_clock::time_point current_controller_at,
                                 AimControlDiagnostics& diagnostics,
                                 AimCommand& command) noexcept {
    diagnostics.evaluated = true;
    TrackingControlStage stage;
    stage.coordinated_path = config.soft_zone_radius_percent > 0.0f &&
        config.soft_zone_min_strength < 1.0f;
    stage.radial_vector_clamp = stage.coordinated_path ||
        config.human_trajectory_enabled || frame.is_sniper;
    stage.controller_dt = controller_at == std::chrono::steady_clock::time_point{}
        ? track.prediction_dt
        : clamp_delta_seconds(std::chrono::duration<double>(
              current_controller_at - controller_at).count());
    diagnostics.controller_dt_ms = stage.controller_dt * 1000.0f;
    controller_at = current_controller_at;
    if (!frame.lock_active) controller_lock_active = false;

    if (track.predicted) {
        target_transition_gap = true;
        vertical_takeover.gap = true;
        model_residual_x = {};
        const float leak = std::exp(-kTrackingIntegralLeakPerSecond * stage.controller_dt);
        feedforward_x *= leak;
        feedforward_y *= leak;
        filtered_x *= leak;
        tracking_filtered_integral_x *= leak;
        tracking_filtered_proportional_x *= leak;
        filtered_y *= leak;
        shaped_x = filtered_x;
        shaped_y = filtered_y;
        residual_x = 0.0f;
        quantization_request_direction_x = 0;
        residual_y = 0.0f;
        previous_command_x = 0.0f;
        previous_command_y = 0.0f;
        ramped_command_x = 0.0f;
        ramped_command_y = 0.0f;
        tracking_previous_error_x = 0.0f;
        tracking_previous_control_center_x = 0.0f;
        tracking_error_derivative_x = 0.0f;
        tracking_error_derivative_initialized = false;
        tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
        tracking_world_motion_observed_x = false;
        consecutive_inconsistent_bg_frames_x = 0;
        diagnostics.feedforward_x_counts = feedforward_x;
        diagnostics.filtered_x_counts = filtered_x;
        diagnostics.shaped_x_counts = shaped_x;
        record_issued_command(frame, current_controller_at, 0.0f, 0.0f);
        return false;
    }

    compute_tracking_demand(frame, track, feedback_target_x, feedback_target_y,
                            current_controller_at, stage, diagnostics);
    filter_and_shape_tracking(frame, track, feedback_target_x, feedback_target_y,
                              current_controller_at, stage, diagnostics);
    quantize_and_clamp_tracking(frame, stage, diagnostics, command);
    return commit_tracking_diagnostics(frame, current_controller_at, stage, diagnostics, command);
}

bool Aim::Impl::control(const AimFrame& frame, const Track& track,
                        float base_x, float base_y,
                        float tracking_x, float tracking_y,
                        float aim_x, float aim_y,
                        float modelled_response_x_counts,
                        std::chrono::steady_clock::time_point current_controller_at,
                        AimControlDiagnostics& diagnostics,
                        AimCommand& command) noexcept {
    const bool switched_track = held_control_track_id != 0 && held_control_track_id != track.id;
    const bool taking_control_or_switch = frame.lock_active && !track.predicted &&
        (!controller_has_history || !controller_lock_active || switched_track);
    if (frame.lock_active && !track.predicted) {
        if (switched_track) {
            target_transition_seconds = 0.0f;
            begin_vertical_takeover(current_controller_at);
            target_transition_at = current_controller_at;
            target_transition_gap = true;
            recoil_release_ramp_active = false;
            if (frame.recoil_y_owned) {
                recoil_spray_transfer_transition = true;
                tracking_filtered_integral_x = 0.0f;
            } else {
                recoil_spray_transfer_transition = false;
            }
        }
        held_control_track_id = track.id;
    }
    if (controller_track_id != track.id) {
        const bool previous_control_available = controller_has_history;
        reset_controller();
        controller_has_history = previous_control_available;
        controller_track_id = track.id;
    }
    const float effective_max_counts = frame.is_sniper
        ? std::max(config.max_counts_per_frame, 11.5f)
        : config.max_counts_per_frame;
    active_pistol_gain_scale = 1.0f;
    active_pistol_cap = effective_max_counts;
    active_pistol_freeze_integral = false;
    active_human_guidance = {};
    bool force_reaim = false;
    float max_reaim_ms = 0.0f;
    if (config.pistol_three_stage_reaim_enabled && frame.is_single_tap_pistol &&
        frame.lock_active && !frame.recoil_y_owned && !track.predicted) {
        if (frame.shot_fired_edge) {
            last_pistol_shot_at = current_controller_at;
            pistol_shot_seen = true;
            pistol_reaim_brake_triggered = false;
        }
        if (pistol_shot_seen) {
            const float since_shot_ms = std::max(0.0f, static_cast<float>(
                std::chrono::duration<double, std::milli>(
                    current_controller_at - last_pistol_shot_at).count()));
            if (since_shot_ms < 85.0f) {
                const float t = std::clamp(since_shot_ms / 85.0f, 0.0f, 1.0f);
                active_pistol_gain_scale = 0.16f + 0.24f * t;
                active_pistol_freeze_integral = since_shot_ms < 55.0f;
                active_pistol_cap = std::min(effective_max_counts, 1.5f + 1.0f * t);
            } else if (frame.cycle_moving &&
                       (frame.time_to_next_shot_ms < 0.0f || frame.time_to_next_shot_ms > 115.0f)) {
                active_pistol_gain_scale = 0.55f;
                active_pistol_cap = std::min(effective_max_counts, 2.8f);
            } else if (since_shot_ms < 260.0f &&
                       (frame.time_to_next_shot_ms < 0.0f || frame.time_to_next_shot_ms > 115.0f)) {
                const float t = std::clamp((since_shot_ms - 85.0f) / 175.0f, 0.0f, 1.0f);
                const float s = t * t * (3.0f - 2.0f * t);
                active_pistol_gain_scale = 0.45f + 0.55f * s;
                active_pistol_cap = std::min(
                    effective_max_counts,
                    2.8f + (effective_max_counts - 2.8f) * s);
            } else {
                active_pistol_gain_scale = 1.0f;
                if (!pistol_reaim_brake_triggered) {
                    pistol_reaim_brake_triggered = true;
                    force_reaim = frame.cycle_moving || previous_pistol_cycle_moving;
                    max_reaim_ms = 115.0f;
                }
            }
        }
        previous_pistol_cycle_moving = frame.cycle_moving;
    }
    float guided_aim_x = aim_x;
    float guided_aim_y = aim_y;
    if (config.human_trajectory_enabled && frame.lock_active && !track.predicted) {
        const float effective_tempo = frame.is_sniper
            ? std::min(config.human_tempo_scale, 0.86f) : config.human_tempo_scale;
        const float effective_arc = frame.is_sniper
            ? (config.human_arc_strength * 0.85f) : config.human_arc_strength;
        const float effective_jitter = frame.is_sniper
            ? (config.human_micro_jitter_scale * 0.60f) : config.human_micro_jitter_scale;
        const float plant_px_per_count = config.plant_source_pixels_per_count_y > 0.0f
            ? config.plant_source_pixels_per_count_y : 0.5215f;
        active_human_guidance = human_trajectory.advance(
            track.id, aim_x, aim_y,
            frame.control_center_x, frame.control_center_y,
            frame.source_pixels_per_roi_pixel_x, frame.source_pixels_per_roi_pixel_y,
            config.counts_per_pixel_x, config.counts_per_pixel_y,
            config.deadzone_pixels, effective_max_counts,
            effective_tempo, effective_arc, effective_jitter,
            taking_control_or_switch, frame.recoil_y_owned, force_reaim, max_reaim_ms,
            current_controller_at, plant_px_per_count);
    }
    diagnostics = {};
    diagnostics.evaluated = true;
    diagnostics.reverse_translation_raw_left_x_roi_pixels = track.horizontal_raw_left_motion_x;
    diagnostics.reverse_translation_raw_right_x_roi_pixels = track.horizontal_raw_right_motion_x;
    diagnostics.reverse_translation_raw_common_x_roi_pixels = common_edge_motion(
        track.horizontal_raw_left_motion_x, track.horizontal_raw_right_motion_x);
    diagnostics.reverse_translation_control_evidence_x = track.horizontal_control_translation_evidence_x;
    diagnostics.modelled_response_x_counts = modelled_response_x_counts;
    return control_tracking(frame, track, guided_aim_x, guided_aim_y, current_controller_at, diagnostics, command);
}
