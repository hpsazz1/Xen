#include "aim/aim_impl_internal.h"

using namespace aim::detail;

Aim::Impl::LeadProjection Aim::Impl::projected_aim_point(
    const AimFrame& frame,
    const Track& track,
    std::chrono::steady_clock::time_point control_at) noexcept {
    const float half_range = config.body_aim_range_percent / 200.0f;
    float range_min_x = track.x1 + (track.x2 - track.x1) * (0.5f - half_range);
    float range_max_x = track.x1 + (track.x2 - track.x1) * (0.5f + half_range);
    if (track.current_body_anchor) {
        const auto& anchor = *track.current_body_anchor;
        range_min_x = std::max(range_min_x, anchor.visible_min_x);
        range_max_x = std::min(range_max_x, anchor.visible_max_x);
        if (range_min_x > range_max_x) {
            range_min_x = anchor.visible_min_x;
            range_max_x = anchor.visible_max_x;
        }
    }
    const float base_x = std::clamp(current_horizontal_aim_x(track), range_min_x, range_max_x);
    const float base_y = std::clamp(track.aim_y, track.y1, track.y2);
    LeadProjection projection;
    projection.base_x = base_x;
    projection.base_y = base_y;
    projection.delay_compensated_x = base_x;
    projection.delay_compensated_y = base_y;
    projection.final_x = base_x;
    projection.final_y = base_y;
    projection.observation_age_seconds = static_cast<float>(std::clamp(
        std::chrono::duration<double>(control_at - frame.captured_at).count(),
        0.0, static_cast<double>(kMaxObservationAgeSeconds)));
    const float box_diagonal = std::hypot(track.x2 - track.x1, track.y2 - track.y1);
    const auto slew_prediction_offset = [&](float target_offset_x, float target_offset_y) {
        aim::detail::slew_prediction_offset(
            target_offset_x, target_offset_y,
            projection.delay_x, projection.delay_y,
            box_diagonal, config.max_prediction_lead_percent,
            kPredictionOffsetMaximumSlewDiagonalsPerSecond,
            track.prediction_dt,
            prediction_offset_x, prediction_offset_y);
        projection.final_x = base_x + prediction_offset_x;
        projection.final_y = base_y + prediction_offset_y;
    };
    if (frame_prediction_enabled && track.state == TrackState::CONFIRMED && !track.predicted) {
        const float requested_delay_seconds =
            projection.observation_age_seconds + config.control_delay_ms / 1000.0f;
        const float max_horizon_seconds = config.max_prediction_horizon_ms / 1000.0f;
        const float capped_seconds = std::clamp(
            requested_delay_seconds, 0.0f,
            std::min(config.max_delay_compensation_ms / 1000.0f, max_horizon_seconds));
        projection.delay_seconds_x = capped_seconds;
        projection.delay_seconds_y = capped_seconds;
    }
    if (lead_track_id != track.id) {
        lead_track_id = track.id;
        prediction_forecast_applied = false;
        lead_active = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        lead_ever_activated = false;
        lead_rearm_ready = true;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        lead_timing.reset();
        lead_direction_x = 0.0f;
        lead_direction_y = 0.0f;
        delay_lead_scale = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
        prediction_world_interval_position = 0.0f;
        prediction_world_interval_velocity = 0.0f;
        prediction_filtered_left_vel_roi = 0.0f;
        prediction_filtered_right_vel_roi = 0.0f;
        prediction_recent_raw_common_hits = 0;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
    }
    if (!frame_prediction_enabled) {
        if (prediction_source_gap_preserved) return projection;
        prediction_forecast_applied = false;
        lead_active = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        lead_rearm_ready = true;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        lead_timing.reset();
        delay_lead_scale = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
        prediction_world_interval_position = 0.0f;
        prediction_world_interval_velocity = 0.0f;
        prediction_filtered_left_vel_roi = 0.0f;
        prediction_filtered_right_vel_roi = 0.0f;
        prediction_recent_raw_common_hits = 0;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        return projection;
    }
    if (config.enable_delay_compensation && !frame.lock_active) {
        prediction_forecast_applied = false;
        lead_active = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        lead_ever_activated = false;
        lead_rearm_ready = true;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        lead_timing.reset();
        lead_direction_x = 0.0f;
        lead_direction_y = 0.0f;
        delay_lead_scale = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
        prediction_world_interval_position = 0.0f;
        prediction_world_interval_velocity = 0.0f;
        prediction_filtered_left_vel_roi = 0.0f;
        prediction_filtered_right_vel_roi = 0.0f;
        prediction_recent_raw_common_hits = 0;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        return projection;
    }

    if (config.control_delay_ms > 0.0f && !track.predicted) {
        const auto [world_velocity_x, world_velocity_y] =
            stable_prediction_world_velocity(frame, track);
        const float world_velocity_magnitude = std::hypot(world_velocity_x, world_velocity_y);
        const float horizon_seconds =
            std::min(projection.delay_seconds_y, config.max_prediction_horizon_ms / 1000.0f) *
            kPredictionAdditionalHorizonScale;
        const float activation_distance_x = std::max({
            0.25f,
            config.deadzone_pixels * 0.50f / frame.source_pixels_per_roi_pixel_x,
            0.50f / (config.counts_per_pixel_x * frame.source_pixels_per_roi_pixel_x)});
        const float activation_distance_y = std::max({
            0.25f,
            config.deadzone_pixels * 0.50f / frame.source_pixels_per_roi_pixel_y,
            0.50f / (config.counts_per_pixel_y * frame.source_pixels_per_roi_pixel_y)});
        const float desired_lead_x = world_velocity_x * horizon_seconds;
        const float desired_lead_y = world_velocity_y * horizon_seconds;
        const float forecast_limit_percent = std::min(
            config.max_prediction_lead_percent,
            config.max_delay_compensation_percent * kPredictionAdditionalHorizonScale);
        const float reverse_takeover_distance_x = std::max(
            config.deadzone_pixels * 2.0f / frame.source_pixels_per_roi_pixel_x,
            box_diagonal * forecast_limit_percent / 100.0f);
        const float reverse_takeover_distance_y = std::max(
            config.deadzone_pixels * 2.0f / frame.source_pixels_per_roi_pixel_y,
            box_diagonal * forecast_limit_percent / 100.0f);
        const auto update_pullback_hold = [&](
                float world_velocity, float base_error,
                float reverse_takeover_distance,
                float hold_direction, bool& hold,
                float& hold_time, bool allow_timeout) {
            if (!hold) { hold_time = 0.0f; return; }
            hold_time += track.prediction_dt;
            if (hold_direction * world_velocity < 0.0f &&
                -base_error * hold_direction >= reverse_takeover_distance) {
                hold = false;
                hold_time = 0.0f;
                return;
            }
            if (allow_timeout && hold_time >= kPredictionPullbackHoldTimeoutSeconds) {
                hold = false;
                hold_time = 0.0f;
            }
        };
        update_pullback_hold(
            world_velocity_x, base_x - frame.control_center_x,
            reverse_takeover_distance_x,
            prediction_pullback_direction_x,
            prediction_pullback_hold_x, prediction_pullback_hold_time_x, false);
        update_pullback_hold(
            world_velocity_y, base_y - frame.control_center_y,
            reverse_takeover_distance_y,
            prediction_pullback_direction_y,
            prediction_pullback_hold_y, prediction_pullback_hold_time_y, true);
        if (lead_active && lead_axis_active_x &&
            std::fabs(desired_lead_x) <= activation_distance_x &&
            std::fabs(lead_direction_x) > 0.001f) {
            prediction_pullback_hold_x = true;
            prediction_pullback_direction_x = std::copysign(1.0f, lead_direction_x);
            prediction_pullback_hold_time_x = 0.0f;
        }
        if (lead_active && lead_axis_active_y &&
            std::fabs(desired_lead_y) <= activation_distance_y &&
            std::fabs(lead_direction_y) > 0.001f) {
            prediction_pullback_hold_y = true;
            prediction_pullback_direction_y = std::copysign(1.0f, lead_direction_y);
            prediction_pullback_hold_time_y = 0.0f;
        }
        if ((std::fabs(desired_lead_x) <= activation_distance_x &&
             std::fabs(desired_lead_y) <= activation_distance_y) ||
            world_velocity_magnitude <= 0.0f) {
            if (lead_active && std::fabs(lead_direction_x) > 0.001f) {
                prediction_pullback_hold_x = true;
                prediction_pullback_direction_x = std::copysign(1.0f, lead_direction_x);
                prediction_pullback_hold_time_x = 0.0f;
            }
            if (lead_active && lead_axis_active_y && std::fabs(lead_direction_y) > 0.001f) {
                prediction_pullback_hold_y = true;
                prediction_pullback_direction_y = std::copysign(1.0f, lead_direction_y);
                prediction_pullback_hold_time_y = 0.0f;
            }
            if (lead_active && prediction_forecast_applied) {
                slew_prediction_offset(projection.delay_x, projection.delay_y);
                const float remaining_lead_x = prediction_offset_x - projection.delay_x;
                const float remaining_lead_y = prediction_offset_y - projection.delay_y;
                if (std::hypot(remaining_lead_x, remaining_lead_y) > 0.001f) {
                    lead_axis_active_x = std::fabs(remaining_lead_x) > activation_distance_x;
                    lead_axis_active_y = std::fabs(remaining_lead_y) > activation_distance_y;
                    projection.active = true;
                    lead_timing.delay_candidate.reset();
                    delay_lead_scale = 0.0f;
                    return projection;
                }
            }
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            lead_timing.delay_candidate.reset();
            delay_lead_scale = 0.0f;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            return projection;
        }
        const bool opposite_world_direction = lead_active &&
            lead_direction_x * world_velocity_x + lead_direction_y * world_velocity_y <= 0.0f;
        if (opposite_world_direction) {
            const bool reverse_takeover_x =
                std::fabs(lead_direction_x) > 0.001f &&
                lead_direction_x * world_velocity_x < 0.0f &&
                lead_direction_x * track.vx < 0.0f &&
                -(base_x - frame.control_center_x) * lead_direction_x >= reverse_takeover_distance_x;
            const bool reverse_takeover_y =
                lead_axis_active_y && std::fabs(lead_direction_y) > 0.001f &&
                lead_direction_y * world_velocity_y < 0.0f &&
                lead_direction_y * track.vy < 0.0f &&
                -(base_y - frame.control_center_y) * lead_direction_y >= reverse_takeover_distance_y;
            if (!reverse_takeover_x && !reverse_takeover_y) {
                if (std::fabs(lead_direction_x) > 0.001f) {
                    prediction_pullback_hold_x = true;
                    prediction_pullback_direction_x = std::copysign(1.0f, lead_direction_x);
                    prediction_pullback_hold_time_x = 0.0f;
                }
                if (lead_axis_active_y && std::fabs(lead_direction_y) > 0.001f) {
                    prediction_pullback_hold_y = true;
                    prediction_pullback_direction_y = std::copysign(1.0f, lead_direction_y);
                    prediction_pullback_hold_time_y = 0.0f;
                }
                if (prediction_forecast_applied) {
                    slew_prediction_offset(projection.delay_x, projection.delay_y);
                    const float remaining_lead_x = prediction_offset_x - projection.delay_x;
                    const float remaining_lead_y = prediction_offset_y - projection.delay_y;
                    if (std::hypot(remaining_lead_x, remaining_lead_y) > 0.001f) {
                        lead_axis_active_x = std::fabs(remaining_lead_x) > activation_distance_x;
                        lead_axis_active_y = std::fabs(remaining_lead_y) > activation_distance_y;
                        projection.active = true;
                        return projection;
                    }
                }
                prediction_forecast_applied = false;
                lead_active = false;
                lead_axis_active_x = false;
                lead_axis_active_y = false;
                lead_timing.delay_candidate.reset();
                delay_lead_scale = 0.0f;
                prediction_offset_x = 0.0f;
                prediction_offset_y = 0.0f;
                return projection;
            }
            if (std::fabs(lead_direction_x) > 0.001f && !reverse_takeover_x) {
                prediction_pullback_hold_x = true;
                prediction_pullback_direction_x = std::copysign(1.0f, lead_direction_x);
                prediction_pullback_hold_time_x = 0.0f;
            }
            if (lead_axis_active_y && std::fabs(lead_direction_y) > 0.001f && !reverse_takeover_y) {
                prediction_pullback_hold_y = true;
                prediction_pullback_direction_y = std::copysign(1.0f, lead_direction_y);
                prediction_pullback_hold_time_y = 0.0f;
            }
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            lead_timing.delay_candidate.reset();
            delay_lead_scale = 0.0f;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            return projection;
        }
        if (!lead_active) {
            if (lead_ever_activated) {
                const bool candidate_ready =
                    lead_timing.delay_candidate.observe_qualifying_sample(
                        frame.captured_at,
                        kPredictionLeadReentryDuration,
                        std::fabs(desired_lead_x) > activation_distance_x ? prediction_axis_measurement_x : 0.0f,
                        std::fabs(desired_lead_y) > activation_distance_y ? prediction_y_measurement : 0.0f);
                if (!candidate_ready) return projection;
            }
            lead_active = true;
            lead_ever_activated = true;
            lead_timing.delay_candidate.reset();
        }
        lead_direction_x = world_velocity_x / world_velocity_magnitude;
        lead_direction_y = world_velocity_y / world_velocity_magnitude;
        delay_lead_scale = std::min(1.0f, delay_lead_scale + kPredictionLeadRampPerSecond * track.prediction_dt);
        const float supported_interval_vel = common_edge_motion(
            prediction_filtered_left_vel_roi, prediction_filtered_right_vel_roi);
        const float best_supported_vel = std::fabs(supported_interval_vel) >
                std::fabs(prediction_world_interval_velocity) &&
            supported_interval_vel * world_velocity_x > 0.0f
            ? supported_interval_vel : prediction_world_interval_velocity;
        const float current_supported_velocity_x = std::copysign(
            std::min(std::fabs(world_velocity_x),
                std::max(0.0f, std::copysign(1.0f, world_velocity_x) * best_supported_vel)),
            world_velocity_x);
        float forecast_x = current_supported_velocity_x * horizon_seconds * delay_lead_scale;
        float forecast_y = world_velocity_y * horizon_seconds * delay_lead_scale;
        clamp_vector(forecast_x, forecast_y, box_diagonal * forecast_limit_percent / 100.0f);
        if (std::fabs(forecast_x) < activation_distance_x) forecast_x = 0.0f;
        if (std::fabs(forecast_y) < activation_distance_y) forecast_y = 0.0f;
        if (forecast_x == 0.0f && forecast_y == 0.0f) {
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            if (prediction_forecast_applied) {
                slew_prediction_offset(projection.delay_x, projection.delay_y);
                projection.active = std::hypot(prediction_offset_x - projection.delay_x,
                    prediction_offset_y - projection.delay_y) > 0.001f;
                if (!projection.active) prediction_forecast_applied = false;
            }
            return projection;
        }
        lead_axis_active_x = std::fabs(forecast_x) > activation_distance_x;
        lead_axis_active_y = std::fabs(forecast_y) > activation_distance_y;
        const float opposing_delay_x = projection.delay_x * forecast_x < 0.0f ? -projection.delay_x : 0.0f;
        const float opposing_delay_y = projection.delay_y * forecast_y < 0.0f ? -projection.delay_y : 0.0f;
        float lead_x = forecast_x + opposing_delay_x;
        float lead_y = forecast_y + opposing_delay_y;
        clamp_vector(lead_x, lead_y, box_diagonal * config.max_prediction_lead_percent / 100.0f);
        const float target_offset_x = projection.delay_x + lead_x;
        const float target_offset_y = projection.delay_y + lead_y;
        slew_prediction_offset(target_offset_x, target_offset_y);
        prediction_forecast_applied = true;
        projection.active = true;
        return projection;
    }

    lead_timing.delay_candidate.reset();
    delay_lead_scale = 0.0f;
    prediction_pullback_hold_x = false;
    prediction_pullback_hold_y = false;
    lead_axis_active_x = false;
    lead_axis_active_y = false;
    prediction_pullback_direction_x = 0.0f;
    prediction_pullback_direction_y = 0.0f;
    prediction_pullback_hold_time_x = 0.0f;
    prediction_pullback_hold_time_y = 0.0f;
    prediction_forecast_applied = false;
    prediction_offset_x = 0.0f;
    prediction_offset_y = 0.0f;
    const float error_x = projection.delay_compensated_x - frame.control_center_x;
    const float error_y = projection.delay_compensated_y - frame.control_center_y;
    const float source_error_x = error_x * frame.source_pixels_per_roi_pixel_x;
    const float source_error_y = error_y * frame.source_pixels_per_roi_pixel_y;
    float prediction_velocity_x = track.vx;
    float prediction_velocity_y = frame.recoil_y_owned ? 0.0f : track.vy;
    if (!config.enable_delay_compensation || config.control_delay_ms <= 0.0f) {
        const auto background_pair = prediction_background_pair_x(frame, track);
        if (background_pair.valid) prediction_velocity_x = background_pair.world_velocity_roi;
    }
    const float source_velocity_x = prediction_velocity_x * frame.source_pixels_per_roi_pixel_x;
    const float vertical_min_ratio = config.deadzone_pixels /
        std::max(1.0f, frame.source_pixels_per_roi_pixel_y * static_cast<float>(frame.roi_height));
    const bool vertical_sustained = config.enable_vertical_prediction && !frame.recoil_y_owned &&
        axis_motion_is_consistent_for(track, true, kPredictionVerticalMotionEstablishmentSeconds, vertical_min_ratio);
    const float source_velocity_y = vertical_sustained
        ? prediction_velocity_y * frame.source_pixels_per_roi_pixel_y
        : 0.0f;
    const float source_error_magnitude = std::hypot(source_error_x, source_error_y);
    const float source_velocity_magnitude = std::hypot(source_velocity_x, source_velocity_y);
    const float source_alignment = source_error_x * source_velocity_x + source_error_y * source_velocity_y;
    const float source_box_diagonal = std::hypot(
        (track.x2 - track.x1) * frame.source_pixels_per_roi_pixel_x,
        (track.y2 - track.y1) * frame.source_pixels_per_roi_pixel_y);
    const float velocity_epsilon = std::numeric_limits<float>::epsilon();
    const float longitudinal_error =
        source_velocity_magnitude > velocity_epsilon ? std::fabs(source_alignment) / source_velocity_magnitude : 0.0f;
    const float enter_distance = std::max(config.deadzone_pixels * 2.0f, source_box_diagonal * 0.12f);
    const float exit_distance = std::max(config.deadzone_pixels, source_box_diagonal * 0.05f);
    const bool horizontal_motion_dominates = std::fabs(source_velocity_x) >= std::fabs(source_velocity_y);
    const float minimum_displacement_ratio = config.deadzone_pixels /
        std::max(1.0f,
            horizontal_motion_dominates
                ? frame.source_pixels_per_roi_pixel_x * static_cast<float>(frame.roi_width)
                : frame.source_pixels_per_roi_pixel_y * static_cast<float>(frame.roi_height));
    const bool motion_established = axis_motion_is_consistent_for(
        track, !horizontal_motion_dominates, 0.0f, minimum_displacement_ratio);
    const bool moving_away =
        source_velocity_magnitude > velocity_epsilon && source_alignment > 0.0f && motion_established;
    const bool velocity_reversed = lead_active &&
        lead_direction_x * source_velocity_x + lead_direction_y * source_velocity_y <= 0.0f;
    const float lead_axis_error =
        std::fabs(source_error_x * lead_direction_x + source_error_y * lead_direction_y);

    if (lead_active) {
        if (!moving_away || velocity_reversed || source_error_magnitude <= exit_distance) {
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            lead_rearm_ready = false;
            lead_timing.reset_no_delay();
        }
    } else {
        if (!lead_rearm_ready) {
            if (!track.predicted && lead_axis_error <= exit_distance) {
                if (lead_timing.no_delay_centered.observe_qualifying_sample(
                        frame.captured_at, kPredictionLeadRearmCenteredDuration)) {
                    lead_rearm_ready = true;
                    lead_timing.no_delay_centered.reset();
                }
            } else {
                lead_timing.no_delay_centered.reset();
            }
        }
        if (lead_rearm_ready && !track.predicted && moving_away && longitudinal_error >= enter_distance) {
            bool activation_ready = !lead_ever_activated;
            if (lead_ever_activated) {
                activation_ready = lead_timing.no_delay_candidate.observe_qualifying_sample(
                    frame.captured_at, kPredictionLeadReentryDuration,
                    horizontal_motion_dominates ? source_velocity_x : 0.0f,
                    horizontal_motion_dominates ? 0.0f : source_velocity_y);
            }
            if (activation_ready) {
                lead_active = true;
                lead_ever_activated = true;
                lead_timing.reset_no_delay();
            }
        } else {
            lead_timing.no_delay_candidate.reset();
        }
    }
    if (!lead_active) return projection;

    lead_direction_x = source_velocity_x / source_velocity_magnitude;
    lead_direction_y = source_velocity_y / source_velocity_magnitude;
    const float lead_gain = track.predicted ? config.predicted_gain : 1.0f;
    float source_lead_x = source_velocity_x * projection.observation_age_seconds * lead_gain;
    float source_lead_y = source_velocity_y * projection.observation_age_seconds * lead_gain;
    clamp_vector(source_lead_x, source_lead_y, source_box_diagonal * config.max_prediction_lead_percent / 100.0f);
    projection.final_x = projection.delay_compensated_x + source_lead_x / frame.source_pixels_per_roi_pixel_x;
    projection.final_y = projection.delay_compensated_y + source_lead_y / frame.source_pixels_per_roi_pixel_y;
    projection.active = true;
    const float applied_offset_x = projection.final_x - projection.base_x;
    const float applied_offset_y = projection.final_y - projection.base_y;
    prediction_forecast_applied = std::isfinite(applied_offset_x) &&
        std::isfinite(applied_offset_y) &&
        std::hypot(applied_offset_x, applied_offset_y) > 0.001f;
    return projection;
}
