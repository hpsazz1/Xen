#include "aim/aim_impl_internal.h"

using namespace aim::detail;

bool Aim::Impl::control_tracking(const AimFrame& frame, const Track& track,
                                 float feedback_target_x, float feedback_target_y,
                                 std::chrono::steady_clock::time_point current_controller_at,
                                 AimControlDiagnostics& diagnostics,
                                 AimCommand& command) noexcept {
    diagnostics.evaluated = true;
    const bool coordinated_path = config.soft_zone_radius_percent > 0.0f &&
        config.soft_zone_min_strength < 1.0f;
    const auto limit_tracking_vector = [&](float& x, float& y, float maximum) {
        if (coordinated_path) clamp_tracking_vector(x, y, maximum);
        else clamp_tracking_vector_preserving_y(x, y, maximum);
    };
    const auto limit_tracking_command = [&](int& x, int& y, float maximum) {
        if (coordinated_path) clamp_tracking_command(x, y, maximum);
        else clamp_tracking_command_preserving_y(x, y, maximum);
    };
    const float controller_dt = controller_at == std::chrono::steady_clock::time_point{}
        ? track.prediction_dt
        : clamp_delta_seconds(std::chrono::duration<double>(
              current_controller_at - controller_at).count());
    diagnostics.controller_dt_ms = controller_dt * 1000.0f;
    controller_at = current_controller_at;
    if (!frame.lock_active) controller_lock_active = false;

    if (track.predicted) {
        target_transition_gap = true;
        vertical_takeover.gap = true;
        model_residual_x = {};
        const float leak = std::exp(-kTrackingIntegralLeakPerSecond * controller_dt);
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
        tracking_previous_error_x = 0.0f;
        tracking_previous_control_center_x = 0.0f;
        tracking_error_derivative_x = 0.0f;
        tracking_error_derivative_initialized = false;
        tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
        tracking_world_motion_observed_x = false;
        diagnostics.feedforward_x_counts = feedforward_x;
        diagnostics.filtered_x_counts = filtered_x;
        diagnostics.shaped_x_counts = shaped_x;
        record_issued_command(frame, current_controller_at, 0.0f, 0.0f);
        return false;
    }

    const float error_x = (feedback_target_x - frame.control_center_x) *
        frame.source_pixels_per_roi_pixel_x;
    const float error_y = frame.recoil_y_owned ? 0.0f :
        (feedback_target_y - frame.control_center_y) *
        frame.source_pixels_per_roi_pixel_y;
    const float tracking_center_x = current_horizontal_aim_x(track);
    const float track_center_error_x = (tracking_center_x - frame.control_center_x) *
        frame.source_pixels_per_roi_pixel_x;
    const bool tracking_motion_initialized = tracking_error_derivative_initialized;
    const double track_center_motion_x = tracking_motion_initialized
        ? static_cast<double>(track_center_error_x) - tracking_previous_error_x
        : 0.0f;
    const float current_common_motion_x = common_edge_motion(
            track.horizontal_raw_left_motion_x,
            track.horizontal_raw_right_motion_x) *
        frame.source_pixels_per_roi_pixel_x;
    const float current_common_consistency = std::clamp(
        std::fabs(track.horizontal_control_translation_evidence_x), 0.0f, 1.0f);
    const auto [delayed_command_x, delayed_command_y] =
        delayed_issued_command(current_controller_at);
    const float tracking_plant_pixels_per_count_x = kTrackingPlantSourcePixelsPerCountX;
    const TrackingWorldObservationContext world_observation_context{
        controller_dt, current_common_motion_x, current_common_consistency,
        delayed_command_x, tracking_plant_pixels_per_count_x};
    update_tracking_world_observation_x(frame, track, world_observation_context, diagnostics);
    const bool use_current_common_motion_x =
        current_common_motion_x != 0.0f && current_common_consistency > 0.0f;
    const bool derivative_epoch_changed = track.raw_previous_epoch != frame.observation_epoch;
    const bool measured_zero_motion_x = track.raw_observation_pair_valid &&
        !derivative_epoch_changed && track.raw_previous_at < frame.captured_at &&
        track.horizontal_raw_left_motion_x == 0.0f &&
        track.horizontal_raw_right_motion_x == 0.0f;
    if (tracking_motion_initialized && !derivative_epoch_changed) {
        const double derivative_motion_x = measured_zero_motion_x
            ? (static_cast<double>(tracking_previous_control_center_x) - frame.control_center_x) *
                  frame.source_pixels_per_roi_pixel_x
            : use_current_common_motion_x
            ? static_cast<double>(current_common_motion_x) * current_common_consistency *
                  current_common_consistency
            : track_center_motion_x;
        const float derivative_dt = measured_zero_motion_x
            ? std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count()
            : diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
            ? std::chrono::duration<float>(frame.background_motion_x.captured_at -
                  frame.background_motion_x.previous_captured_at).count()
            : controller_dt;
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
    const float vertical_error_magnitude =
        std::hypot(vertical_reference_error_x, error_y);
    const float vertical_feedback_magnitude = std::fabs(error_y);
    const float active_error_scale = vertical_feedback_magnitude > 0.0f
        ? std::max(0.0f, 1.0f - config.deadzone_pixels / vertical_feedback_magnitude) : 0.0f;
    const float regularized_error_scale =
        active_error_scale * active_error_scale * active_error_scale;
    const float x_error_magnitude = std::fabs(error_x);
    const float active_x_error_scale = x_error_magnitude > 0.0f
        ? std::max(0.0f, 1.0f - config.deadzone_pixels / x_error_magnitude) : 0.0f;
    const float x_error_direction = error_x > 0.0f ? 1.0f : (error_x < 0.0f ? -1.0f : 0.0f);
    const float pending_alignment_weight = pending.absolute_x > 0.0f
        ? std::clamp(0.5f * (1.0f + x_error_direction * pending.net_x / pending.absolute_x), 0.0f, 1.0f)
        : 1.0f;
    const float opening_x_weight = error_x * current_common_motion_x > 0.0f
        ? current_common_consistency * current_common_consistency * pending_alignment_weight : 0.0f;
    const float regularized_x_error_scale =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
        ? active_x_error_scale
        : active_x_error_scale * active_x_error_scale *
            (active_x_error_scale + opening_x_weight * (1.0f - active_x_error_scale));
    const float proportional_x = error_x * regularized_x_error_scale * config.counts_per_pixel_x;
    const float proportional_y = error_y * regularized_error_scale * config.counts_per_pixel_y;
    const float target_motion_position_headroom_x = std::max(
        0.0f, x_error_magnitude / tracking_plant_pixels_per_count_x);
    const float target_motion_maintenance_magnitude_x = std::max(
        0.0f, x_error_direction * tracking_target_velocity_counts_per_second_x * controller_dt);

    const float dormant_legacy_integral = feedforward_x;
    const bool requested_residual_role = true;
    const bool background_role = diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED;
    const bool source_role_changed = model_residual_x.active &&
        model_residual_x.background_active != background_role;
    const float transition_snapshot = shaped_x;
    const auto representable_float = [](double value) {
        return std::isfinite(value) &&
            std::fabs(value) <= static_cast<double>(std::numeric_limits<float>::max());
    };
    double proposed_m = requested_residual_role
        ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * controller_dt : 0.0;
    if (!background_role && std::isfinite(proposed_m)) {
        proposed_m = static_cast<double>(x_error_direction) * std::max(
            0.0, static_cast<double>(x_error_direction) * proposed_m);
    }
    double proposed_position_request = proportional_x;
    double diagnostic_world_preview = 0.0;
    double diagnostic_unseen = 0.0;
    if (requested_residual_role) {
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
            if (effective_at <= current_controller_at) unseen_counts += entry.dx_counts;
        }
        if (const auto external = external_motion_issued_sum(frame.external_motion, cutoff, current_controller_at))
            unseen_counts += external->first;
        diagnostic_world_preview = config.enable_delay_compensation && background_role
            ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds : 0.0;
        diagnostic_unseen = unseen_counts;
        const double execution_error = static_cast<double>(error_x) +
            ((config.enable_delay_compensation && background_role ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds : 0.0) - unseen_counts) *
                tracking_plant_pixels_per_count_x;
        const double magnitude = std::fabs(execution_error);
        const double scale = magnitude > 0.0
            ? std::max(0.0, 1.0 - static_cast<double>(config.deadzone_pixels) / magnitude) : 0.0;
        proposed_position_request = execution_error * scale * config.counts_per_pixel_x;
    }
    const double mapped_total = static_cast<double>(transition_snapshot) +
        static_cast<double>(proportional_x) - model_residual_x.previous_source_p;
    double proposed_residual_counts = model_residual_x.active && !source_role_changed
        ? static_cast<double>(model_residual_x.counts) +
            static_cast<double>(proportional_x) * kTrackingIntegralGainPerSecond * controller_dt
        : (model_residual_x.active
            ? mapped_total - proposed_position_request - proposed_m
            : static_cast<double>(transition_snapshot) -
                model_residual_x.float_position_counts - proposed_m);
    if (requested_residual_role && !background_role &&
        static_cast<double>(error_x) * proposed_residual_counts <= 0.0 &&
        x_error_magnitude > config.deadzone_pixels) {
        proposed_residual_counts = 0.0;
    }
    if (std::isfinite(proposed_residual_counts)) {
        proposed_residual_counts = std::clamp(proposed_residual_counts,
            -static_cast<double>(config.max_counts_per_frame),
            static_cast<double>(config.max_counts_per_frame));
    }
    const double proposed_pi = proposed_position_request + proposed_residual_counts;
    const double proposed_aw_bound = std::fabs(proposed_residual_counts) +
        (static_cast<double>(config.max_counts_per_frame) + std::fabs(proposed_m) +
            std::fabs(proposed_pi));
    const bool residual_tuple_valid = representable_float(proposed_position_request) &&
        representable_float(proposed_m) &&
        representable_float(proposed_residual_counts) && representable_float(proposed_pi) &&
        representable_float(proposed_pi + proposed_m) &&
        representable_float(static_cast<double>(proportional_x) / controller_dt) &&
        representable_float(proposed_aw_bound);
    const bool residual_role = requested_residual_role && residual_tuple_valid;
    const float nominal_request = residual_role ? static_cast<float>(proposed_m) : 0.0f;
    const float residual_position_request = residual_role
        ? static_cast<float>(proposed_position_request) : proportional_x;
    diagnostics.execution_proportional_x_counts = residual_position_request;
    diagnostics.residual_role_x = residual_role;
    diagnostics.residual_background_role_x = residual_role && background_role;
    diagnostics.execution_world_preview_x_counts = residual_role ? diagnostic_world_preview : 0.0;
    diagnostics.execution_unseen_command_x_counts = residual_role ? diagnostic_unseen : 0.0;
    const bool role_changed = residual_role != model_residual_x.active;
    if (role_changed || (residual_role && source_role_changed)) {
        if (residual_role) {
            filtered_x = static_cast<float>(proposed_pi);
            tracking_filtered_proportional_x = residual_position_request;
            tracking_filtered_integral_x = static_cast<float>(proposed_pi) - residual_position_request;
        } else {
            feedforward_x = std::clamp(transition_snapshot - proportional_x,
                -config.max_counts_per_frame, config.max_counts_per_frame);
            filtered_x = transition_snapshot;
        }
        model_residual_x.active = residual_role;
    }
    if (residual_role) {
        model_residual_x.counts = static_cast<float>(proposed_residual_counts);
        model_residual_x.background_active = background_role;
    }
    if (!residual_role && error_x * feedforward_x <= 0.0f &&
        x_error_magnitude > config.deadzone_pixels) {
        feedforward_x = 0.0f;
    }
    if (feedforward_y != 0.0f && error_y * feedforward_y <= 0.0f) {
        feedforward_y = 0.0f;
    }
    const float integral_leak = std::exp(-kTrackingIntegralLeakPerSecond * controller_dt);
    const float x_integral_leak = integral_leak;
    const float x_integral_dt = controller_dt;
    const float integral_driver_x = proportional_x;
    if (!residual_role) {
        feedforward_x = feedforward_x * x_integral_leak +
            integral_driver_x * kTrackingIntegralGainPerSecond * x_integral_dt;
    }
    feedforward_y = feedforward_y * integral_leak +
        proportional_y * kTrackingIntegralGainPerSecond * controller_dt;
    feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
    feedforward_y = std::clamp(feedforward_y, -kTrackingVerticalIntegralMaximumCounts,
                               kTrackingVerticalIntegralMaximumCounts);

    const float observation_age_seconds = static_cast<float>(std::clamp(
        std::chrono::duration<double>(current_controller_at - frame.captured_at).count(),
        0.0, static_cast<double>(kMaxObservationAgeSeconds)));
    const float source_phase_horizon_seconds = config.enable_delay_compensation ? observation_age_seconds : 0.0f;
    const float opening_error_slope_x = std::max(0.0f, x_error_direction * tracking_error_derivative_x);
    const float source_phase_displacement_x = std::min(
        x_error_magnitude, opening_error_slope_x * source_phase_horizon_seconds);
    const float source_phase_request_magnitude_x = std::min(
        std::fabs(proportional_x),
        source_phase_displacement_x * active_x_error_scale * active_x_error_scale *
            opening_x_weight * config.counts_per_pixel_x);
    const float source_phase_request_x = x_error_direction * source_phase_request_magnitude_x;
    diagnostics.observer_phase_command_x_counts = residual_role ? 0.0f : source_phase_request_x;

    float tracking_integral_input_x = feedforward_x;
    float tracking_proportional_input_x = residual_role ? residual_position_request : proportional_x;
    const float residual_pi_request = residual_position_request + model_residual_x.counts;
    const float unconstrained_x = residual_role ? residual_pi_request :
        proportional_x + feedforward_x + source_phase_request_x;
    const float unconstrained_y = proportional_y + feedforward_y;
    float desired_x = unconstrained_x;
    float desired_y = unconstrained_y;
    limit_tracking_vector(desired_x, desired_y, config.max_counts_per_frame);
    if (unconstrained_x != 0.0f) {
        tracking_integral_input_x *= desired_x / unconstrained_x;
        tracking_proportional_input_x *= desired_x / unconstrained_x;
    }
    const float tracking_before_history_x = desired_x;
    const float anti_windup_alpha = 1.0f - std::exp(-kTrackingAntiWindupGainPerSecond * controller_dt);
    if (!residual_role) feedforward_x += (desired_x - unconstrained_x) * anti_windup_alpha;
    feedforward_y += (desired_y - unconstrained_y) * anti_windup_alpha;
    feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
    feedforward_y = std::clamp(feedforward_y, -kTrackingVerticalIntegralMaximumCounts,
                               kTrackingVerticalIntegralMaximumCounts);

    if (desired_x != 0.0f) {
        const float request_direction = desired_x > 0.0f ? 1.0f : -1.0f;
        const float opposed_completed_x = std::max(
            0.0f, -request_direction * pending.backend_completed_weighted_x);
        if (opposed_completed_x > 0.0f) {
            const float requested_magnitude = std::fabs(desired_x);
            float history_adjusted_x = desired_x * requested_magnitude /
                (requested_magnitude + opposed_completed_x);
            if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED) {
                const float proportional_after_cap_x = unconstrained_x != 0.0f
                    ? proportional_x * tracking_before_history_x / unconstrained_x : 0.0f;
                const float extra_request_x = desired_x - proportional_after_cap_x;
                const float available_extra = std::max(0.0f, request_direction * extra_request_x);
                const float history_reduction = requested_magnitude - std::fabs(history_adjusted_x);
                const float applied_history_reduction = std::min(history_reduction, available_extra);
                history_adjusted_x = desired_x - request_direction * applied_history_reduction;
                if (available_extra > 0.0f) {
                    tracking_integral_input_x *=
                        1.0f - applied_history_reduction / available_extra;
                }
            }
            feedforward_x += (history_adjusted_x - desired_x) * anti_windup_alpha;
            feedforward_x = std::clamp(feedforward_x, -config.max_counts_per_frame, config.max_counts_per_frame);
            desired_x = history_adjusted_x;
        }
    }
    if (tracking_before_history_x != 0.0f &&
        diagnostics.background_motion_use_x != AimBackgroundMotionUse::CONSUMED) {
        tracking_integral_input_x *= desired_x / tracking_before_history_x;
        tracking_proportional_input_x *= desired_x / tracking_before_history_x;
    }
    diagnostics.proportional_x_counts = proportional_x;
    diagnostics.feedforward_x_counts = residual_role ? model_residual_x.counts : feedforward_x;
    diagnostics.desired_before_reverse_x_counts = unconstrained_x;
    diagnostics.delayed_command_x_counts = delayed_command_x;
    diagnostics.pending_net_x_counts = pending.net_x;
    diagnostics.pending_absolute_x_counts = pending.absolute_x;
    diagnostics.pending_positive_x = pending.has_positive_x;
    diagnostics.pending_negative_x = pending.has_negative_x;
    diagnostics.history_adjusted_x_counts = desired_x;
    diagnostics.error_derivative_x_source_pixels_per_second = tracking_error_derivative_x;
    diagnostics.opening_weight_x = opening_x_weight;

    if (residual_role) {
        desired_x = residual_pi_request;
        tracking_proportional_input_x = residual_position_request;
        tracking_integral_input_x = model_residual_x.counts;
    }
    const float vertical_allowance = vertical_takeover_limit(frame,
        feedback_target_y - frame.control_center_y, current_controller_at);
    const bool target_transition_active = frame.lock_active &&
        target_transition_seconds < kTargetTransitionSeconds;
    float target_transition_weight = 1.0f;
    if (target_transition_active) {
        const auto interval = current_controller_at - target_transition_at;
        const float active_dt = target_transition_gap || interval > AimFrame::kObservationHorizon
            ? 0.0f : std::max(0.0f, std::chrono::duration<float>(interval).count());
        target_transition_gap = false;
        target_transition_at = current_controller_at;
        target_transition_seconds = std::min(kTargetTransitionSeconds,
            target_transition_seconds + active_dt);
        target_transition_weight = target_transition_seconds / kTargetTransitionSeconds;
        const float original_x = desired_x;
        const float original_y = desired_y;
        limit_tracking_vector(desired_x, desired_y, config.max_counts_per_frame);
        desired_x *= target_transition_weight;
        desired_y *= target_transition_weight;
        if (original_x != 0.0f) {
            tracking_integral_input_x *= desired_x / original_x;
            tracking_proportional_input_x *= desired_x / original_x;
        }
        if (!residual_role) feedforward_x += (desired_x - original_x) * anti_windup_alpha;
        feedforward_y = std::clamp(
            feedforward_y + (desired_y - original_y) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts,
            kTrackingVerticalIntegralMaximumCounts);
    }
    const bool taking_control = frame.lock_active && !controller_lock_active && controller_has_history;
    if (taking_control && config.output_slew_counts_per_second > 0.0f) {
        previous_command_x = 0.0f;
        previous_command_y = 0.0f;
    }
    const bool initialize_filter = !controller_initialized || taking_control;
    const float initial_filter_weight = taking_control && !target_transition_active
        ? config.smoothing : 1.0f;
    if (taking_control) {
        const float requested_x = desired_x;
        limit_tracking_vector(desired_x, desired_y, config.max_counts_per_frame);
        if (requested_x != 0.0f) {
            tracking_integral_input_x *= desired_x / requested_x;
            tracking_proportional_input_x *= desired_x / requested_x;
        }
        filtered_x = filtered_y = 0.0f;
        tracking_filtered_integral_x = tracking_filtered_proportional_x = 0.0f;
        residual_x = residual_y = 0.0f;
        quantization_request_direction_x = 0;
    }
    enum class FilterUpdate { Reset, Initialize, Smooth };
    const auto filter_axis = [&](float desired, float error, float& filtered) {
        if (filtered != 0.0f && filtered * error <= 0.0f) {
            filtered = 0.0f;
            return FilterUpdate::Reset;
        }
        if (initialize_filter) {
            filtered = desired * initial_filter_weight;
            return FilterUpdate::Initialize;
        }
        const float candidate = filtered + (desired - filtered) * config.smoothing;
        if (candidate * desired < 0.0f) {
            filtered = 0.0f;
            return FilterUpdate::Reset;
        }
        filtered = candidate;
        return FilterUpdate::Smooth;
    };
    FilterUpdate x_filter_update;
    if (residual_role || x_error_magnitude <= config.deadzone_pixels) {
        filtered_x = !initialize_filter
            ? filtered_x + (desired_x - filtered_x) * config.smoothing
            : desired_x * initial_filter_weight;
        x_filter_update = !initialize_filter ? FilterUpdate::Smooth : FilterUpdate::Initialize;
    } else {
        x_filter_update = filter_axis(desired_x, error_x, filtered_x);
    }
    switch (x_filter_update) {
    case FilterUpdate::Reset:
        tracking_filtered_integral_x = 0.0f;
        tracking_filtered_proportional_x = 0.0f;
        break;
    case FilterUpdate::Initialize:
        tracking_filtered_integral_x = tracking_integral_input_x * initial_filter_weight;
        tracking_filtered_proportional_x = tracking_proportional_input_x * initial_filter_weight;
        break;
    case FilterUpdate::Smooth:
        tracking_filtered_integral_x +=
            (tracking_integral_input_x - tracking_filtered_integral_x) * config.smoothing;
        tracking_filtered_proportional_x +=
            (tracking_proportional_input_x - tracking_filtered_proportional_x) * config.smoothing;
        break;
    }
    const auto y_filter_update = filter_axis(desired_y, error_y, filtered_y);
    controller_initialized = true;
    controller_lock_active = frame.lock_active;
    controller_has_history = true;
    const float tracking_before_filter_cap_x = filtered_x;
    const float filter_y_limit = config.max_counts_per_frame * target_transition_weight;
    const float filter_y_before = std::clamp(filtered_y, -filter_y_limit, filter_y_limit);
    limit_tracking_vector(filtered_x, filtered_y, filter_y_limit);
    feedforward_y = std::clamp(feedforward_y + (filtered_y - filter_y_before) * anti_windup_alpha,
        -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    if (tracking_before_filter_cap_x != 0.0f) {
        tracking_filtered_integral_x *= filtered_x / tracking_before_filter_cap_x;
        tracking_filtered_proportional_x *= filtered_x / tracking_before_filter_cap_x;
    }
    diagnostics.filter_reset_x = x_filter_update == FilterUpdate::Reset;
    diagnostics.pre_eligibility_filtered_x_counts = filtered_x;
    diagnostics.filtered_integral_x_counts = tracking_filtered_integral_x;
    const float eligible_target_motion_magnitude_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            x_filter_update != FilterUpdate::Reset
        ? target_motion_maintenance_magnitude_x
        : target_motion_maintenance_magnitude_x * pending_alignment_weight;
    diagnostics.target_motion_maintenance_x_counts =
        x_error_direction * eligible_target_motion_magnitude_x;
    const float same_direction_integral_x = std::max(0.0f, x_error_direction * tracking_filtered_integral_x);
    const float preserved_integral_magnitude_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
        ? std::min(same_direction_integral_x, std::max(0.0f,
              x_error_direction * tracking_target_velocity_counts_per_second_x * controller_dt))
        : same_direction_integral_x;
    const float current_position_filtered_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            x_filter_update != FilterUpdate::Reset
        ? filtered_x - tracking_filtered_proportional_x + tracking_proportional_input_x
        : filtered_x;
    const float eligible_filtered_x = x_error_direction * std::min(
        std::max(0.0f, x_error_direction * current_position_filtered_x),
        std::max(target_motion_position_headroom_x, preserved_integral_magnitude_x));
    const float opening_motion_headroom_x =
        diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            x_filter_update != FilterUpdate::Reset
        ? opening_x_weight * std::max(0.0f,
              eligible_target_motion_magnitude_x - target_motion_position_headroom_x)
        : 0.0f;
    const float remaining_motion_headroom_x = std::max(
        0.0f, target_motion_position_headroom_x + opening_motion_headroom_x -
            std::max(0.0f, x_error_direction * eligible_filtered_x));
    const float integral_x_toward_target = std::max(0.0f, x_error_direction * feedforward_x);
    const float target_motion_request_magnitude_x = std::min(
        remaining_motion_headroom_x,
        std::max(0.0f, eligible_target_motion_magnitude_x -
            integral_x_toward_target * (1.0f - opening_x_weight)));
    const float target_motion_request_x = x_error_direction * target_motion_request_magnitude_x;
    float applied_maintenance_request_x = target_motion_request_x;
    float motion_compensated_x = eligible_filtered_x + applied_maintenance_request_x;
    float current_supported_maintenance_x = 0.0f;
    if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
            x_filter_update != FilterUpdate::Reset) {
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
                frame.source_pixels_per_roi_pixel_x / tracking_plant_pixels_per_count_x *
                controller_dt / observation_dt;
            const float supported_maintenance = std::copysign(current_supported_motion, world_common);
            if (std::isfinite(current_supported_motion)) {
                current_supported_maintenance_x = supported_maintenance;
                if (world_common * error_x != 0.0f) {
                    const float maintenance_direction = std::copysign(1.0f, supported_maintenance);
                    const float integral_credit = std::min(
                        std::max(0.0f, maintenance_direction * tracking_filtered_integral_x),
                        std::max(0.0f, maintenance_direction * eligible_filtered_x));
                    applied_maintenance_request_x = maintenance_direction * std::max(
                        0.0f, std::fabs(supported_maintenance) - integral_credit);
                    motion_compensated_x = eligible_filtered_x + applied_maintenance_request_x;
                    diagnostics.target_motion_maintenance_x_counts = supported_maintenance;
                }
            }
        }
    }
    const float residual_position_direction = background_role
        ? (residual_position_request > 0.0f ? 1.0f : (residual_position_request < 0.0f ? -1.0f : 0.0f))
        : x_error_direction;
    const float projected_pi = residual_position_direction *
        std::max(0.0f, residual_position_direction * filtered_x);
    float residual_eligible_pi = background_role && !config.enable_delay_compensation
        ? filtered_x : projected_pi;
    float residual_eligible_p = tracking_filtered_proportional_x *
        (filtered_x != 0.0f ? residual_eligible_pi / filtered_x : 1.0f);
    if (residual_role && background_role && config.enable_delay_compensation) {
        const float projected_p = residual_position_direction *
            std::max(0.0f, residual_position_direction * tracking_filtered_proportional_x);
        const float separated_pi = projected_p + tracking_filtered_integral_x;
        const float extra_pi = separated_pi - projected_pi;
        const bool supported_direction =
            extra_pi * nominal_request > 0.0f || extra_pi * error_x > 0.0f;
        const float support = supported_direction
            ? std::min(1.0f, std::fabs(nominal_request) / std::fabs(extra_pi)) : 0.0f;
        residual_eligible_pi += support * extra_pi;
        residual_eligible_p += support * (projected_p - residual_eligible_p);
    }
    if (residual_role) {
        applied_maintenance_request_x = nominal_request;
        motion_compensated_x = residual_eligible_pi + nominal_request;
    }
    const float allocation_total_before_cap = motion_compensated_x;
    const float allocation_m_before_cap = residual_role ? nominal_request : 0.0f;
    const float floating_position_before_cap = residual_role
        ? residual_eligible_p
        : (current_position_filtered_x != 0.0f
            ? (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                    x_filter_update != FilterUpdate::Reset
                ? tracking_proportional_input_x : tracking_filtered_proportional_x) *
                (eligible_filtered_x / current_position_filtered_x)
            : 0.0f);
    float motion_compensated_y = filtered_y;
    if (motion_compensated_y * error_y > 0.0f) {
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
        const float direction_y = error_y > 0.0f ? 1.0f : -1.0f;
        const float remaining_y_counts = std::max(0.0f,
            std::fabs(error_y) * config.counts_per_pixel_y / kControllerPendingCommandResponse -
            std::max(0.0f, direction_y * unseen_y));
        const float constrained_y = direction_y * std::min(std::fabs(motion_compensated_y), remaining_y_counts);
        feedforward_y = std::clamp(feedforward_y + (constrained_y - motion_compensated_y) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
        motion_compensated_y = constrained_y;
    }
    const float allocation_y_before = std::clamp(motion_compensated_y,
        -config.max_counts_per_frame, config.max_counts_per_frame);
    limit_tracking_vector(motion_compensated_x, motion_compensated_y, config.max_counts_per_frame);
    feedforward_y = std::clamp(feedforward_y + (motion_compensated_y - allocation_y_before) * anti_windup_alpha,
        -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    const float accepted_maintenance_after_cap_x = residual_role
        ? allocation_m_before_cap * (allocation_total_before_cap != 0.0f
              ? motion_compensated_x / allocation_total_before_cap : 1.0f)
        : motion_compensated_x - eligible_filtered_x;
    const float reported_filtered_x = residual_role
        ? motion_compensated_x - accepted_maintenance_after_cap_x : eligible_filtered_x;
    diagnostics.modelled_response_x_counts = accepted_maintenance_after_cap_x;
    const float error_direction_x = error_x > 0.0f ? 1.0f : (error_x < 0.0f ? -1.0f : 0.0f);
    const float same_direction_request_x = std::max(0.0f, error_direction_x * motion_compensated_x);
    const bool derivative_closing_evidence_x =
        !use_current_common_motion_x || error_x * current_common_motion_x < 0.0f;
    const float closing_slope_x = derivative_closing_evidence_x
        ? std::max(0.0f, -error_direction_x * tracking_error_derivative_x) : 0.0f;
    const float derivative_damping_x = std::min(
        same_direction_request_x,
        kTrackingErrorDerivativeGainSeconds * closing_slope_x * config.counts_per_pixel_x);
    diagnostics.closing_response_tapered_x = false;
    shaped_x = motion_compensated_x - error_direction_x * derivative_damping_x;
    shaped_y = motion_compensated_y;
    const float before_transition_x = shaped_x;
    const float before_transition_y = shaped_y;
    if (target_transition_active) {
        limit_tracking_vector(shaped_x, shaped_y, config.max_counts_per_frame * target_transition_weight);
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
    if (soft_x < 1.0f && residual_role && background_role &&
            nominal_request != 0.0f && current_supported_maintenance_x != 0.0f) {
        const float supported_fraction = static_cast<float>(std::clamp(
            static_cast<double>(current_supported_maintenance_x) / nominal_request, 0.0, 1.0));
        const float restored_maintenance = accepted_maintenance_after_cap_x *
            transition_accept_x * supported_fraction * (1.0f - soft_x);
        shaped_x += restored_maintenance;
        accepted_soft_maintenance += restored_maintenance;
        const float requested_soft_x = shaped_x;
        const float allocation_limit = config.max_counts_per_frame * target_transition_weight;
        limit_tracking_vector(shaped_x, shaped_y, allocation_limit);
        soft_allocation_accept_x = requested_soft_x != 0.0f
            ? shaped_x / requested_soft_x : (allocation_limit > 0.0f ? 1.0f : 0.0f);
        accepted_soft_maintenance *= soft_allocation_accept_x;
    }
    float position_accept_x = 1.0f;
    const float supported_maintenance_fraction = residual_role && background_role && nominal_request != 0.0f
        ? static_cast<float>(std::clamp(static_cast<double>(current_supported_maintenance_x) /
            nominal_request, 0.0, 1.0)) : 0.0f;
    const float protected_maintenance = accepted_maintenance_after_cap_x *
        transition_accept_x * supported_maintenance_fraction * soft_allocation_accept_x;
    const float position_x = shaped_x - protected_maintenance;
    const float reference_x = error_x;
    const float reference_y = error_y;
    if (coordinated_path && position_x * reference_x > 0.0f && shaped_y * reference_y > 0.0f) {
        const float progress = std::min(position_x / reference_x, shaped_y / reference_y);
        const auto axis_weight = [&](float error) {
            if (config.deadzone_pixels <= 0.0f) return 1.0f;
            const float t = std::clamp(
                (std::fabs(error) - 2.0f * config.deadzone_pixels) / (6.0f * config.deadzone_pixels),
                0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        const float weight = std::min(axis_weight(error_x), axis_weight(error_y));
        const float synchronized_x = position_x + weight * (reference_x * progress - position_x);
        shaped_y += weight * (reference_y * progress - shaped_y);
        position_accept_x = synchronized_x / position_x;
        shaped_x = synchronized_x + protected_maintenance;
        accepted_soft_maintenance = protected_maintenance +
            (accepted_soft_maintenance - protected_maintenance) * position_accept_x;
        const float requested_x = shaped_x;
        limit_tracking_vector(shaped_x, shaped_y, config.max_counts_per_frame * target_transition_weight);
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
    if (!residual_role && shaped_x != before_transition_x) {
        feedforward_x = std::clamp(feedforward_x + (shaped_x - before_transition_x) * anti_windup_alpha,
            -config.max_counts_per_frame, config.max_counts_per_frame);
    }
    if (shaped_y != before_transition_y) {
        feedforward_y = std::clamp(feedforward_y + (shaped_y - before_transition_y) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    }
    diagnostics.modelled_response_x_counts = accepted_soft_maintenance;
    const double floating_position_after = static_cast<double>(floating_position_before_cap) *
        (allocation_total_before_cap != 0.0f ? motion_compensated_x / allocation_total_before_cap : 1.0f) -
        error_direction_x * derivative_damping_x;
    const float accepted_position_x = representable_float(floating_position_after)
        ? static_cast<float>(floating_position_after) * transition_accept_x * soft_x *
            soft_allocation_accept_x * position_accept_x : 0.0f;
    if (residual_role) {
        const float accepted_m = accepted_soft_maintenance;
        const float accepted_pi = shaped_x - accepted_m;
        model_residual_x.counts = static_cast<float>(std::clamp(
            static_cast<double>(model_residual_x.counts) +
                (background_role
                    ? static_cast<double>(accepted_pi) - accepted_position_x - proposed_residual_counts
                    : static_cast<double>(accepted_pi) - residual_pi_request) * anti_windup_alpha,
            -static_cast<double>(config.max_counts_per_frame),
            static_cast<double>(config.max_counts_per_frame)));
        model_residual_x.float_total_rate = shaped_x / controller_dt;
        model_residual_x.float_nominal_rate = accepted_m / controller_dt;
        feedforward_x = dormant_legacy_integral;
    }

    model_residual_x.float_position_counts = accepted_position_x;
    model_residual_x.previous_source_p = proportional_x;
    shaper_initialized = true;
    if (y_filter_update == FilterUpdate::Reset) residual_y = 0.0f;
    const bool output_slew_enabled = config.output_slew_counts_per_second > 0.0f;
    const float output_slew_step = output_slew_enabled
        ? config.output_slew_counts_per_second * controller_dt : 0.0f;
    const auto ramp_output_axis = [&](float requested, float previous) {
        if (!output_slew_enabled || requested == previous) return requested;
        if (requested == 0.0f) return 0.0f;
        if (previous != 0.0f && (requested > 0.0f) != (previous > 0.0f)) return 0.0f;
        if (std::fabs(requested) <= std::fabs(previous)) return requested;
        const float step = std::clamp(requested - previous, -output_slew_step, output_slew_step);
        return previous + step;
    };
    const float ramped_x = ramp_output_axis(shaped_x, previous_command_x);
    const float ramped_y = ramp_output_axis(shaped_y, previous_command_y);
    if (!residual_role && ramped_x != shaped_x) {
        feedforward_x = std::clamp(feedforward_x + (ramped_x - shaped_x) * anti_windup_alpha,
            -config.max_counts_per_frame, config.max_counts_per_frame);
    }
    if (ramped_y != shaped_y) {
        feedforward_y = std::clamp(feedforward_y + (ramped_y - shaped_y) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
    }
    shaped_x = ramped_x;
    shaped_y = ramped_y;
    diagnostics.desired_x_counts = shaped_x;
    diagnostics.filtered_x_counts = reported_filtered_x;
    diagnostics.shaped_x_counts = shaped_x;

    command.sequence = frame.sequence;
    command.captured_at = frame.captured_at;
    const int independently_rounded_x = static_cast<int>(std::lround(shaped_x));
    float quantized_x = shaped_x;
    if (x_filter_update == FilterUpdate::Reset) {
        residual_x = 0.0f;
        quantization_request_direction_x = 0;
    }
    const bool quantization_residual_continuity_x = frame.lock_active &&
        (x_error_magnitude > config.deadzone_pixels || applied_maintenance_request_x != 0.0f) &&
        x_filter_update != FilterUpdate::Reset;
    const bool quantization_residual_eligible_x =
        frame.lock_active &&
        (x_error_magnitude > config.deadzone_pixels || applied_maintenance_request_x != 0.0f) &&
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
            command.dx_counts = independently_rounded_x;
        }
    } else {
        if (!quantization_residual_continuity_x) {
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
        }
        diagnostics.residual_before_quantization_x_counts = 0.0f;
        command.dx_counts = independently_rounded_x;
    }
    float quantized_y = shaped_y;
    const bool quantization_residual_eligible_y =
        frame.lock_active && std::fabs(error_y) > config.deadzone_pixels && std::fabs(shaped_y) > 0.001f;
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
    const int quantized_command_y = command.dy_counts;
    const int quantized_command_x = command.dx_counts;
    limit_tracking_command(command.dx_counts, command.dy_counts, config.max_counts_per_frame);
    residual_x = quantization_residual_eligible_x
        ? (command.dx_counts == quantized_command_x
            ? quantized_x - static_cast<float>(quantized_command_x) : 0.0f)
        : (quantization_residual_continuity_x ? residual_x : 0.0f);
    if (command.dx_counts != quantized_command_x) quantization_request_direction_x = 0;
    residual_y = quantization_residual_eligible_y && command.dy_counts == quantized_command_y
        ? quantized_y - static_cast<float>(quantized_command_y) : 0.0f;
    diagnostics.quantization_zero_x = command.dx_counts == 0 && std::fabs(shaped_x) > 0.001f;
    diagnostics.deadzone_quiet =
        x_error_magnitude <= config.deadzone_pixels &&
        vertical_error_magnitude <= config.deadzone_pixels &&
        command.dx_counts == 0 && command.dy_counts == 0;
    if (x_filter_update == FilterUpdate::Reset) {
        filtered_x = desired_x * config.smoothing;
        tracking_filtered_integral_x = tracking_integral_input_x * config.smoothing;
        tracking_filtered_proportional_x = tracking_proportional_input_x * config.smoothing;
    }
    previous_command_x = command.dx_counts == quantized_command_x
        ? shaped_x : static_cast<float>(command.dx_counts);
    previous_command_y = command.dy_counts == quantized_command_y
        ? shaped_y : static_cast<float>(command.dy_counts);
    record_issued_command(frame, current_controller_at,
        static_cast<float>(command.dx_counts), static_cast<float>(command.dy_counts));
    return command.dx_counts != 0 || command.dy_counts != 0;
}

bool Aim::Impl::control(const AimFrame& frame, const Track& track,
                        float base_x, float base_y,
                        float tracking_x, float tracking_y,
                        float aim_x, float aim_y,
                        float modelled_response_x_counts,
                        std::chrono::steady_clock::time_point current_controller_at,
                        AimControlDiagnostics& diagnostics,
                        AimCommand& command) noexcept {
    if (frame.lock_active && !track.predicted) {
        if (held_control_track_id != 0 && held_control_track_id != track.id) {
            target_transition_seconds = 0.0f;
            begin_vertical_takeover(current_controller_at);
            target_transition_at = current_controller_at;
            target_transition_gap = true;
        }
        held_control_track_id = track.id;
    }
    if (controller_track_id != track.id) {
        const bool previous_control_available = controller_has_history;
        reset_controller();
        controller_has_history = previous_control_available;
        controller_track_id = track.id;
    }
    diagnostics = {};
    diagnostics.evaluated = true;
    diagnostics.reverse_translation_raw_left_x_roi_pixels = track.horizontal_raw_left_motion_x;
    diagnostics.reverse_translation_raw_right_x_roi_pixels = track.horizontal_raw_right_motion_x;
    diagnostics.reverse_translation_raw_common_x_roi_pixels = common_edge_motion(
        track.horizontal_raw_left_motion_x, track.horizontal_raw_right_motion_x);
    diagnostics.reverse_translation_control_evidence_x = track.horizontal_control_translation_evidence_x;
    diagnostics.modelled_response_x_counts = modelled_response_x_counts;
    return control_tracking(frame, track, aim_x, aim_y, current_controller_at, diagnostics, command);
}
