#include "aim/aim_impl_internal.h"

using namespace aim::detail;

void Aim::Impl::update_matched_track(
        Track& track,
        const Observation& observation,
        float diagonal,
        float roi_width, const AimFrame& frame) noexcept {
    const bool high = observation.confidence >= config.high_confidence;
    const float alpha = high ? kTrackPositionAlphaHigh : kTrackPositionAlphaLow;
    const float beta = high ? kTrackVelocityBetaHigh : kTrackVelocityBetaLow;
    const bool box_semantics_changed =
        track.horizontal_observation_initialized
        ? track.last_observation_head_only != observation.head_only
        : track.head_only != observation.head_only;
    const float track_center_x = (track.x1 + track.x2) * 0.5f;
    const float track_center_y = (track.y1 + track.y2) * 0.5f;
    const float observation_center_x = (observation.x1 + observation.x2) * 0.5f;
    const float observation_center_x_ratio = observation_center_x / roi_width;
    const float roi_height = std::sqrt(std::max(1.0f, diagonal * diagonal - roi_width * roi_width));
    float horizontal_trend_observation_center_x_ratio = observation_center_x_ratio;
    float current_body_reference_x1 = 0.0f;
    float current_body_reference_width = 0.0f;
    const float observation_center_y = (observation.y1 + observation.y2) * 0.5f;
    const float observation_center_y_ratio = observation_center_y / roi_height;
    const float previous_horizontal_reference_x =
        track.horizontal_reference_x - track.predicted_motion_x;
    const float center_motion_residual_x = observation_center_x - track_center_x;
    const float center_motion_residual_y = observation_center_y - track_center_y;
    float stable_motion_residual_x = center_motion_residual_x;
    float stable_motion_residual_y = center_motion_residual_y;
    float vertical_translation_consistency = 1.0f;
    float robust_horizontal_velocity_x = track.vx;
    float robust_horizontal_translation_consistency = 0.0f;
    float robust_horizontal_trend_center_x_ratio = observation_center_x_ratio;
    bool robust_horizontal_velocity_valid = false;
    bool robust_horizontal_trend_center_valid = false;
    float horizontal_prediction_correction_x = 0.0f;
    float horizontal_prediction_unsupported_blend = 0.0f;
    float horizontal_trend_unsupported_blend = 0.0f;
    bool horizontal_reversal_prediction_corrected = false;
    float horizontal_box_motion_residual_x = center_motion_residual_x;
    float velocity_beta_x = beta;
    float velocity_beta_y = beta;
    bool preserve_horizontal_box = false;
    bool isolate_horizontal_center_observation = false;
    bool isolate_fast_velocity_x = track.horizontal_velocity_isolation_frames > 0;
    bool isolate_horizontal_trend_observation =
        track.horizontal_trend_observation_isolation_frames > 0;
    bool horizontal_maneuver_active = track.horizontal_maneuver_frames > 0;
    bool suppress_center_velocity_x = track.horizontal_trend_rebuilding_from_partial;
    if (track.horizontal_velocity_isolation_frames > 0) --track.horizontal_velocity_isolation_frames;
    if (track.horizontal_trend_observation_isolation_frames > 0) {
        --track.horizontal_trend_observation_isolation_frames;
    }
    if (track.horizontal_maneuver_frames > 0) --track.horizontal_maneuver_frames;
    else track.horizontal_maneuver_direction = 0.0f;
    bool horizontal_trend_active = false;
    HorizontalTrendEstimate horizontal_trend;
    track.horizontal_translation_evidence_x = 0.0f;
    track.horizontal_control_translation_evidence_x = 0.0f;
    track.horizontal_raw_left_motion_x = 0.0f;
    track.horizontal_raw_right_motion_x = 0.0f;

    track.raw_observation_pair_valid = false;
    track.raw_previous_sequence = track.last_observation_sequence;
    track.raw_previous_epoch = track.last_observation_epoch;
    track.raw_previous_at = track.last_observation_at;

    if (observation.head_only || box_semantics_changed) {
        track.partial_visibility_x_recovery_pending = false;
        track.accepted_partial_visibility_x_width = 0.0f;
        track.accepted_partial_visibility_x_side = 0.0f;
        track.partial_visibility_x_reference_width = 0.0f;
        track.horizontal_velocity_isolation_frames = 0;
        track.horizontal_trend_observation_isolation_frames = 0;
        track.horizontal_maneuver_frames = 0;
        track.horizontal_maneuver_direction = 0.0f;
        track.horizontal_translation_evidence_x = 0.0f;
        track.horizontal_control_translation_evidence_x = 0.0f;
        reset_horizontal_trend(track);
        reset_horizontal_direction_history(track);
    }
    if (!observation.head_only && box_semantics_changed) {
        append_horizontal_trend(track, track.state_at, observation_center_x_ratio);
    }

    if (track.horizontal_observation_initialized &&
        track.last_observation_head_only != observation.head_only) {
        reset_horizontal_raw_motion(track);
    }
    if (track.horizontal_observation_initialized &&
        track.last_observation_head_only == observation.head_only) {
        track.raw_observation_pair_valid = true;
        const float raw_x1_motion = observation.x1 - track.last_observation_x1;
        const float raw_x2_motion = observation.x2 - track.last_observation_x2;
        track.horizontal_raw_left_motion_x = raw_x1_motion;
        track.horizontal_raw_right_motion_x = raw_x2_motion;
        const float raw_common_motion = common_edge_motion(raw_x1_motion, raw_x2_motion);
        const float raw_shape_motion = std::fabs(raw_x2_motion - raw_x1_motion);
        const float raw_evidence = std::fabs(raw_common_motion) + raw_shape_motion;
        const float raw_translation_consistency = raw_evidence > 0.0f
            ? std::fabs(raw_common_motion) / raw_evidence : 0.0f;
        track.horizontal_translation_evidence_x =
            raw_common_motion == 0.0f ? 0.0f : std::copysign(raw_translation_consistency, raw_common_motion);
        track.horizontal_control_translation_evidence_x =
            track.horizontal_translation_evidence_x;
        const double raw_delta_seconds =
            std::chrono::duration<double>(track.state_at - track.last_observation_at).count();
        if (raw_delta_seconds > 0.0) {
            append_horizontal_raw_motion(
                track, raw_common_motion / clamp_delta_seconds(raw_delta_seconds));
            if (track.horizontal_raw_motion.count >= kTrackHorizontalRawMotionSampleCount) {
                robust_horizontal_velocity_x = median_horizontal_raw_velocity_x(track);
                robust_horizontal_velocity_valid = true;
                const float raw_delta = clamp_delta_seconds(raw_delta_seconds);
                const float robust_common_motion = robust_horizontal_velocity_x * raw_delta;
                const float robust_translation_evidence =
                    std::fabs(robust_common_motion) + raw_shape_motion;
                robust_horizontal_translation_consistency = robust_translation_evidence > 0.0f
                    ? std::fabs(robust_common_motion) / robust_translation_evidence : 0.0f;
                if (raw_common_motion * robust_horizontal_velocity_x > 0.0f) {
                    track.horizontal_control_translation_evidence_x = std::copysign(
                        std::max(raw_translation_consistency, robust_horizontal_translation_consistency),
                        raw_common_motion);
                }
                const float previous_raw_center_x =
                    (track.last_observation_x1 + track.last_observation_x2) * 0.5f;
                const float raw_center_motion = observation_center_x - previous_raw_center_x;
                const float non_common_center_motion = raw_center_motion - raw_common_motion;
                float previous_trend_center_x_ratio = 0.0f;
                if (!latest_horizontal_trend_center_x_ratio(track, previous_trend_center_x_ratio)) {
                    previous_trend_center_x_ratio = previous_raw_center_x / roi_width;
                }
                robust_horizontal_trend_center_x_ratio = previous_trend_center_x_ratio +
                    (robust_common_motion + non_common_center_motion) / roi_width;
                robust_horizontal_trend_center_valid = true;
                const float raw_motion_innovation_ratio =
                    std::fabs(raw_common_motion - robust_common_motion) / roi_width;
                if (raw_motion_innovation_ratio > kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                    isolate_horizontal_trend_observation = true;
                    track.horizontal_trend_observation_isolation_frames =
                        kTrackHorizontalTrendObservationIsolationFrames - 1;
                }
            }
        }
    }

    if (!box_semantics_changed) {
        const float x1_residual = observation.x1 - track.x1;
        const float x2_residual = observation.x2 - track.x2;
        const float y1_residual = observation.y1 - track.y1;
        const float y2_residual = observation.y2 - track.y2;
        const bool x_edges_coherent = x1_residual * x2_residual > 0.0f;
        const bool y_edges_coherent = y1_residual * y2_residual > 0.0f;
        stable_motion_residual_x = common_edge_motion(x1_residual, x2_residual);
        horizontal_box_motion_residual_x = stable_motion_residual_x;
        stable_motion_residual_y = common_edge_motion(y1_residual, y2_residual);
        const float target_diagonal = std::max(
            1.0f,
            std::hypot(
                (track.x2 - track.x1 + observation.x2 - observation.x1) * 0.5f,
                (track.y2 - track.y1 + observation.y2 - observation.y1) * 0.5f));
        const float coherent_deformation_maximum =
            target_diagonal * kTrackCoherentDeformationMaximumTargetDiagonal;
        const float shape_change_minimum = std::max(
            kTrackCoherentDeformationMinimumShapeChangePixels,
            target_diagonal * kTrackCoherentDeformationMinimumShapeChangeTargetDiagonal);
        const bool top_clipped_recoil =
            frame.recoil_y_owned && !observation.head_only && observation.y1 <= 4.0f;
        const bool width_changed = std::fabs(x2_residual - x1_residual) > shape_change_minimum;
        const bool height_changed = !top_clipped_recoil && std::fabs(y2_residual - y1_residual) > shape_change_minimum;
        const bool pose_changed = width_changed && height_changed;
        const float horizontal_deformation_residual_x =
            isolate_horizontal_trend_observation && robust_horizontal_trend_center_valid
                ? robust_horizontal_trend_center_x_ratio * roi_width - track_center_x
                : center_motion_residual_x;
        const auto update_deformation = [=](bool shape_evidence, float residual,
                                            bool edges_coherent, int& hold_frames) {
            const bool deformation = shape_evidence && edges_coherent &&
                std::fabs(residual) <= coherent_deformation_maximum;
            if (deformation) hold_frames = kTrackCoherentDeformationHoldFrames;
            else if (hold_frames > 0) --hold_frames;
        };
        update_deformation(width_changed, horizontal_deformation_residual_x,
                           x_edges_coherent, track.shape_deformation_x_frames);
        update_deformation(height_changed, center_motion_residual_y,
                           y_edges_coherent, track.shape_deformation_y_frames);
        const float maximum_x_edge_residual = std::max(std::fabs(x1_residual), std::fabs(x2_residual));
        const float minimum_x_edge_residual = std::min(std::fabs(x1_residual), std::fabs(x2_residual));
        const float track_width = track.x2 - track.x1;
        const float observation_width = observation.x2 - observation.x1;
        const bool partial_visibility_x = !observation.head_only && width_changed &&
            maximum_x_edge_residual > 0.0f &&
            observation_width <= track_width * kTrackPartialVisibilityMaximumWidthRatio &&
            minimum_x_edge_residual / maximum_x_edge_residual <=
                kTrackPartialVisibilityStableEdgeMaximumResidualRatio;
        const bool pose_center_trend_x = pose_changed && x_edges_coherent &&
            std::fabs(horizontal_deformation_residual_x) <= coherent_deformation_maximum;
        if (pose_center_trend_x || partial_visibility_x) {
            track.horizontal_center_trend_frames = kTrackCoherentDeformationHoldFrames;
        } else if (track.horizontal_center_trend_frames > 0) {
            --track.horizontal_center_trend_frames;
        }
        if (partial_visibility_x) {
            track.horizontal_trend_observation_isolation_frames = 0;
            track.horizontal_maneuver_frames = 0;
            track.horizontal_maneuver_direction = 0.0f;
            horizontal_maneuver_active = false;
            const float partial_side =
                std::fabs(x1_residual) > std::fabs(x2_residual) ? -1.0f : 1.0f;
            const bool same_partial_side = partial_side == track.partial_visibility_x_side;
            const int previous_partial_frames =
                same_partial_side ? track.partial_visibility_x_frames : 0;
            if (same_partial_side) {
                track.partial_visibility_x_frames = std::min(
                    track.partial_visibility_x_frames + 1, kTrackPartialVisibilityConfirmFrames);
            } else {
                track.partial_visibility_x_side = partial_side;
                track.partial_visibility_x_frames = 1;
                track.partial_visibility_x_reference_width = track_width;
            }
            const float reference_width = std::max(
                track.partial_visibility_x_reference_width, observation_width);
            const float canonical_center_x = partial_side < 0.0f
                ? observation.x2 - reference_width * 0.5f
                : observation.x1 + reference_width * 0.5f;
            current_body_reference_x1 = partial_side < 0.0f
                ? observation.x2 - reference_width : observation.x1;
            current_body_reference_width = reference_width;
            horizontal_trend_observation_center_x_ratio = canonical_center_x / roi_width;
            preserve_horizontal_box = track.partial_visibility_x_frames <
                                      kTrackPartialVisibilityConfirmFrames;
            const bool confirmed_now =
                previous_partial_frames == kTrackPartialVisibilityConfirmFrames - 1 &&
                track.partial_visibility_x_frames == kTrackPartialVisibilityConfirmFrames;
            if (preserve_horizontal_box || confirmed_now) {
                if (previous_partial_frames == 0) clear_horizontal_trend_change_point(track);
                append_horizontal_trend_change_candidate(
                    track, partial_side, track.state_at,
                    horizontal_trend_observation_center_x_ratio);
                isolate_horizontal_center_observation = true;
                suppress_center_velocity_x = true;
                isolate_fast_velocity_x = true;
                track.horizontal_velocity_isolation_frames = kTrackHorizontalVelocityIsolationFrames;
                if (confirmed_now) {
                    commit_horizontal_trend_change_point(track);
                    reset_horizontal_geometry_history(track);
                    track.horizontal_trend_rebuilding_from_partial = true;
                    track.partial_visibility_x_recovery_pending = true;
                    track.accepted_partial_visibility_x_width = observation_width;
                    track.accepted_partial_visibility_x_side = partial_side;
                    suppress_center_velocity_x = true;
                }
            }
        } else {
            const bool abandoned_partial_candidate =
                track.partial_visibility_x_frames > 0 &&
                track.partial_visibility_x_frames < kTrackPartialVisibilityConfirmFrames;
            track.partial_visibility_x_frames = 0;
            track.partial_visibility_x_side = 0.0f;
            if (abandoned_partial_candidate) {
                clear_horizontal_trend_change_point(track);
                track.partial_visibility_x_reference_width = 0.0f;
            }
        }
        const bool accepted_partial_visibility_x =
            track.partial_visibility_x_recovery_pending &&
            track.accepted_partial_visibility_x_width > 0.0f &&
            track.partial_visibility_x_reference_width > 0.0f &&
            observation_width <= track.accepted_partial_visibility_x_width * 1.10f;
        if (accepted_partial_visibility_x) {
            current_body_reference_width = track.partial_visibility_x_reference_width;
            current_body_reference_x1 = track.accepted_partial_visibility_x_side < 0.0f
                ? observation.x2 - current_body_reference_width : observation.x1;
            const float canonical_center_x = track.accepted_partial_visibility_x_side < 0.0f
                ? observation.x2 - track.partial_visibility_x_reference_width * 0.5f
                : observation.x1 + track.partial_visibility_x_reference_width * 0.5f;
            horizontal_trend_observation_center_x_ratio = canonical_center_x / roi_width;
        }
        const bool full_visibility_recovery_x =
            !observation.head_only && track.partial_visibility_x_recovery_pending && width_changed &&
            track.accepted_partial_visibility_x_width > 0.0f &&
            maximum_x_edge_residual > 0.0f &&
            observation_width >= track.accepted_partial_visibility_x_width / kTrackPartialVisibilityMaximumWidthRatio &&
            minimum_x_edge_residual / maximum_x_edge_residual <=
                kTrackPartialVisibilityStableEdgeMaximumResidualRatio;
        if (full_visibility_recovery_x) {
            current_body_reference_width = 0.0f;
            reset_horizontal_trend(track);
            reset_horizontal_geometry_history(track);
            track.partial_visibility_x_recovery_pending = false;
            track.accepted_partial_visibility_x_width = 0.0f;
            track.accepted_partial_visibility_x_side = 0.0f;
            track.partial_visibility_x_reference_width = 0.0f;
            append_horizontal_trend(track, track.state_at, observation_center_x_ratio);
            track.horizontal_trend_rebuilding_from_partial = true;
            track.horizontal_center_trend_frames = kTrackCoherentDeformationHoldFrames;
            isolate_horizontal_center_observation = true;
            suppress_center_velocity_x = true;
            isolate_fast_velocity_x = true;
            track.horizontal_velocity_isolation_frames = kTrackHorizontalVelocityIsolationFrames;
            track.horizontal_trend_observation_isolation_frames = 0;
            track.horizontal_maneuver_frames = 0;
            track.horizontal_maneuver_direction = 0.0f;
            horizontal_maneuver_active = false;
        }
        if (!observation.head_only) {
            float direction_center_y_ratio = observation_center_y_ratio;
            if (track.horizontal_direction.count != 0) {
                const std::size_t newest =
                    (track.horizontal_direction.next + kTrackHorizontalTrendSampleCount - 1) %
                    kTrackHorizontalTrendSampleCount;
                const float previous_direction_center_y_ratio =
                    track.horizontal_direction.center_y_ratio[newest];
                const float vertical_common_motion = std::fabs(common_edge_motion(y1_residual, y2_residual));
                const float vertical_shape_motion = std::fabs(y2_residual - y1_residual);
                const float vertical_motion_total = vertical_common_motion + vertical_shape_motion;
                const float vertical_path_translation_consistency = vertical_motion_total > 0.0f
                    ? vertical_common_motion / vertical_motion_total : 0.0f;
                direction_center_y_ratio = previous_direction_center_y_ratio +
                    (direction_center_y_ratio - previous_direction_center_y_ratio) *
                        vertical_path_translation_consistency * vertical_path_translation_consistency;
            }
            append_horizontal_direction_history(
                track, track.state_at,
                horizontal_trend_observation_center_x_ratio,
                direction_center_y_ratio, observation_center_y_ratio);
        }
        update_deformation(pose_changed, center_motion_residual_y,
                           y_edges_coherent, track.pose_deformation_y_frames);
        const float raw_translation_consistency =
            std::fabs(track.horizontal_translation_evidence_x);
        const float raw_motion_side =
            raw_translation_consistency < kHorizontalTranslationEvidenceConsistencyMinimum
                ? 0.0f : std::copysign(1.0f, track.horizontal_translation_evidence_x);
        const auto stage_horizontal_change_point = [&](float outside_side) {
            suppress_center_velocity_x = true;
            const bool isolate_candidate_velocity =
                !horizontal_maneuver_active || !robust_horizontal_velocity_valid;
            isolate_fast_velocity_x = isolate_candidate_velocity;
            track.horizontal_velocity_isolation_frames =
                isolate_candidate_velocity ? kTrackHorizontalVelocityIsolationFrames : 0;
            if (robust_horizontal_trend_center_valid) {
                append_horizontal_trend(track, track.state_at, robust_horizontal_trend_center_x_ratio);
                horizontal_trend = estimate_horizontal_trend(track, track.state_at);
            }
            append_horizontal_trend_change_candidate(
                track, outside_side, track.state_at, horizontal_trend_observation_center_x_ratio);
            if (track.horizontal_trend_change.count < kTrackHorizontalTrendChangePointConfirmSampleCount) {
                return;
            }
            if (horizontal_maneuver_active) {
                const HorizontalTrendChangePoint& active_change = track.horizontal_trend_change;
                const float directed_center_displacement_ratio =
                    (active_change.center_x_ratio[active_change.count - 1] -
                     active_change.center_x_ratio[0]) * outside_side;
                if (outside_side == track.horizontal_maneuver_direction ||
                    directed_center_displacement_ratio <
                        kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                    clear_horizontal_trend_change_point(track);
                    horizontal_trend = estimate_horizontal_trend(track, track.state_at);
                    return;
                }
            }
            const HorizontalTrendChangePoint confirmed_change = track.horizontal_trend_change;
            float confirmed_velocity_x =
                robust_horizontal_velocity_valid ? robust_horizontal_velocity_x : track.vx;
            const double confirmed_duration = std::chrono::duration<double>(
                confirmed_change.captured_at[confirmed_change.count - 1] -
                confirmed_change.captured_at[0]).count();
            if (!robust_horizontal_velocity_valid && confirmed_duration > 0.0) {
                confirmed_velocity_x =
                    (confirmed_change.center_x_ratio[confirmed_change.count - 1] -
                     confirmed_change.center_x_ratio[0]) * roi_width /
                    static_cast<float>(confirmed_duration);
            }
            commit_horizontal_trend_change_point(track);
            horizontal_trend = {};
            track.horizontal_maneuver_frames = kTrackHorizontalManeuverFrames - 1;
            track.horizontal_maneuver_direction = outside_side;
            horizontal_maneuver_active = true;
            track.horizontal_velocity_isolation_frames = 0;
            const float raw_consistency_squared =
                raw_translation_consistency * raw_translation_consistency;
            const float velocity_seed_gain =
                kTrackHorizontalManeuverVelocitySeedGain *
                raw_consistency_squared * raw_consistency_squared;
            track.vx += (confirmed_velocity_x - track.vx) * velocity_seed_gain;
            isolate_fast_velocity_x = true;
            suppress_center_velocity_x = false;
        };
        if (!observation.head_only) {
            if (isolate_horizontal_center_observation) {
                horizontal_trend = estimate_horizontal_trend(track, track.state_at);
            } else if (horizontal_maneuver_active &&
                       track.horizontal_trend.count < kTrackHorizontalTrendMinimumSampleCount) {
                float candidate_side = 0.0f;
                if (raw_motion_side != 0.0f) {
                    const float center_residual_ratio = center_motion_residual_x / roi_width;
                    if (raw_motion_side != track.horizontal_maneuver_direction &&
                        std::fabs(center_residual_ratio) >
                            kTrackHorizontalTrendChangePointMaximumRoiWidthRatio &&
                        std::copysign(1.0f, center_residual_ratio) == raw_motion_side) {
                        candidate_side = raw_motion_side;
                    }
                } else if (std::fabs(center_motion_residual_x) / roi_width >
                           kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                    const float center_residual_side = std::copysign(1.0f, center_motion_residual_x);
                    if (center_residual_side != track.horizontal_maneuver_direction) {
                        candidate_side = center_residual_side;
                    }
                }
                if (candidate_side != 0.0f) {
                    stage_horizontal_change_point(candidate_side);
                } else {
                    clear_horizontal_trend_change_point(track);
                    append_horizontal_trend(
                        track, track.state_at,
                        isolate_horizontal_trend_observation && robust_horizontal_trend_center_valid
                            ? robust_horizontal_trend_center_x_ratio
                            : horizontal_trend_observation_center_x_ratio);
                    horizontal_trend = estimate_horizontal_trend(track, track.state_at);
                }
            } else if ((horizontal_maneuver_active || track.horizontal_center_trend_frames > 0) &&
                       track.horizontal_trend.count >= kTrackHorizontalTrendMinimumSampleCount) {
                horizontal_trend = estimate_horizontal_trend(track, track.state_at);
                if (horizontal_trend.valid) {
                    const float innovation =
                        horizontal_trend_observation_center_x_ratio - horizontal_trend.position_ratio;
                    float outside_side = 0.0f;
                    if (innovation < -kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) outside_side = -1.0f;
                    else if (innovation > kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) outside_side = 1.0f;
                    if (horizontal_maneuver_active && track.horizontal_maneuver_direction != 0.0f) {
                        if (raw_motion_side != 0.0f) {
                            outside_side = raw_motion_side != track.horizontal_maneuver_direction &&
                                outside_side == raw_motion_side
                                ? raw_motion_side : 0.0f;
                        } else if (outside_side == track.horizontal_maneuver_direction) {
                            outside_side = 0.0f;
                        }
                    }
                    if (outside_side != 0.0f) {
                        stage_horizontal_change_point(outside_side);
                    } else {
                        clear_horizontal_trend_change_point(track);
                        append_horizontal_trend(
                            track, track.state_at,
                            isolate_horizontal_trend_observation && robust_horizontal_trend_center_valid
                                ? robust_horizontal_trend_center_x_ratio
                                : horizontal_trend_observation_center_x_ratio);
                        horizontal_trend = estimate_horizontal_trend(track, track.state_at);
                    }
                } else {
                    clear_horizontal_trend_change_point(track);
                    append_horizontal_trend(
                        track, track.state_at,
                        isolate_horizontal_trend_observation && robust_horizontal_trend_center_valid
                            ? robust_horizontal_trend_center_x_ratio
                            : horizontal_trend_observation_center_x_ratio);
                }
            } else {
                clear_horizontal_trend_change_point(track);
                append_horizontal_trend(
                    track, track.state_at,
                    isolate_horizontal_trend_observation && robust_horizontal_trend_center_valid
                        ? robust_horizontal_trend_center_x_ratio
                        : horizontal_trend_observation_center_x_ratio);
                if (track.horizontal_center_trend_frames > 0) {
                    horizontal_trend = estimate_horizontal_trend(track, track.state_at);
                }
            }
        }
        const float horizontal_track_width = track.x2 - track.x1;
        const float horizontal_track_anchor_x = track.x1 + horizontal_track_width * track.aim_ratio_x;
        const float horizontal_observation_anchor_x = observation.x1 + observation_width * track.aim_ratio_x;
        const float horizontal_half_range = config.body_aim_range_percent / 200.0f;
        const bool horizontal_old_prediction_inventory_visible =
            horizontal_track_width > 0.0f &&
            (track.horizontal_reference_x - horizontal_track_anchor_x) * track.vx > 0.0f &&
            std::fabs(track.horizontal_reference_x - horizontal_track_anchor_x) / horizontal_track_width >=
                horizontal_half_range * kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio;
        const bool horizontal_trend_prediction_inventory_same_side =
            track.horizontal_center_trend_frames > 0 && observation_width > 0.0f &&
            (track.horizontal_reference_x - horizontal_observation_anchor_x) * track.vx > 0.0f;
        const bool horizontal_trend_prediction_inventory_visible =
            horizontal_trend_prediction_inventory_same_side &&
            std::fabs(track.horizontal_reference_x - horizontal_observation_anchor_x) / observation_width >=
                horizontal_half_range * kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio;
        const bool horizontal_trend_prediction_inventory_unwinding =
            track.horizontal_center_trend_frames > 0 && observation_width > 0.0f &&
            track.horizontal_prediction_unsupported_seconds > 0.0f;
        const bool horizontal_recent_raw_direction_confirmed =
            latest_two_horizontal_raw_motion_same_direction(track, robust_horizontal_velocity_x);
        const bool horizontal_reversal_candidate_or_maneuver =
            horizontal_maneuver_active ||
            (!isolate_horizontal_center_observation && horizontal_recent_raw_direction_confirmed &&
             (track.horizontal_trend_change.count > 0 || horizontal_old_prediction_inventory_visible));
        if (horizontal_reversal_candidate_or_maneuver &&
            robust_horizontal_velocity_valid &&
            robust_horizontal_velocity_x * track.vx < 0.0f &&
            std::fabs(track.horizontal_control_translation_evidence_x) >=
                kHorizontalTranslationEvidenceConsistencyMinimum) {
            const float consistency_squared =
                robust_horizontal_translation_consistency * robust_horizontal_translation_consistency;
            horizontal_prediction_correction_x =
                (robust_horizontal_velocity_x * track.prediction_dt - track.predicted_motion_x) *
                consistency_squared;
            horizontal_reversal_prediction_corrected = true;
        }
        if (!horizontal_reversal_prediction_corrected &&
            (horizontal_old_prediction_inventory_visible ||
             horizontal_trend_prediction_inventory_visible ||
             horizontal_trend_prediction_inventory_unwinding) &&
            !observation.head_only && !box_semantics_changed &&
            !isolate_horizontal_center_observation &&
            !track.horizontal_trend_rebuilding_from_partial) {
            const float unsupported_weight = horizontal_prediction_unsupported_weight(
                track,
                horizontal_trend_prediction_inventory_unwinding && horizontal_trend.valid
                    ? horizontal_trend.velocity_ratio * roi_width : track.vx);
            if (unsupported_weight > 0.0f) {
                const float ramp_seconds = std::max(
                    track.prediction_dt,
                    config.enable_delay_compensation ? config.control_delay_ms / 1000.0f : 0.0f);
                track.horizontal_prediction_unsupported_seconds = std::min(
                    ramp_seconds,
                    track.horizontal_prediction_unsupported_seconds + track.prediction_dt);
                const float ramp =
                    track.horizontal_prediction_unsupported_seconds / ramp_seconds;
                horizontal_prediction_unsupported_blend = unsupported_weight * ramp;
                horizontal_trend_unsupported_blend =
                    (horizontal_trend_prediction_inventory_visible ||
                     horizontal_trend_prediction_inventory_unwinding)
                        ? horizontal_prediction_unsupported_blend : 0.0f;
                horizontal_prediction_correction_x -=
                    track.predicted_motion_x * horizontal_prediction_unsupported_blend;
            } else {
                track.horizontal_prediction_unsupported_seconds = 0.0f;
            }
        } else {
            track.horizontal_prediction_unsupported_seconds = 0.0f;
        }
        if (horizontal_maneuver_active && robust_horizontal_velocity_valid) {
            stable_motion_residual_x = (robust_horizontal_velocity_x - track.vx) * track.prediction_dt;
            const float consistency_squared =
                robust_horizontal_translation_consistency * robust_horizontal_translation_consistency;
            stable_motion_residual_x *= consistency_squared * consistency_squared;
        }
        if (track.horizontal_center_trend_frames > 0) {
            if (horizontal_trend.valid) {
                const float trend_position_residual_x =
                    horizontal_trend.position_ratio * roi_width - track.horizontal_reference_x;
                if (horizontal_maneuver_active) {
                    const float trend_blend = std::clamp(
                        static_cast<float>(track.horizontal_trend.count - kTrackHorizontalTrendMinimumSampleCount + 1) /
                            4.0f,
                        0.0f, 1.0f);
                    stable_motion_residual_x +=
                        (trend_position_residual_x - stable_motion_residual_x) * trend_blend;
                } else {
                    stable_motion_residual_x = trend_position_residual_x;
                }
                if (!horizontal_maneuver_active && horizontal_trend_unsupported_blend > 0.0f) {
                    const float observed_motion_residual_x =
                        horizontal_box_motion_residual_x + track.predicted_motion_x;
                    stable_motion_residual_x +=
                        (observed_motion_residual_x - stable_motion_residual_x) *
                        horizontal_trend_unsupported_blend;
                }
                horizontal_trend_active = true;
            } else {
                velocity_beta_x *= kTrackDeformationVelocityBetaScaleMaximum;
            }
        } else if (track.shape_deformation_x_frames > 0) {
            stable_motion_residual_x = 0.0f;
            velocity_beta_x *= kTrackDeformationVelocityBetaScaleMaximum;
        }
        if (track.horizontal_trend_rebuilding_from_partial &&
            track.horizontal_trend.count >= kTrackHorizontalTrendMinimumSampleCount) {
            track.horizontal_trend_rebuilding_from_partial = false;
        }
        const float vertical_common_motion = std::fabs(common_edge_motion(y1_residual, y2_residual));
        const float vertical_shape_motion = std::fabs(y2_residual - y1_residual);
        const float vertical_motion_total = vertical_common_motion + vertical_shape_motion;
        vertical_translation_consistency =
            vertical_motion_total > 0.0f ? vertical_common_motion / vertical_motion_total : 0.0f;
        if (track.shape_deformation_y_frames > 0) {
            const float translation_weight = y_edges_coherent
                ? vertical_translation_consistency * vertical_translation_consistency : 0.0f;
            stable_motion_residual_y *= translation_weight;
            velocity_beta_y *=
                kTrackDeformationVelocityBetaScaleMinimum +
                (kTrackDeformationVelocityBetaScaleMaximum - kTrackDeformationVelocityBetaScaleMinimum) *
                    translation_weight;
        }
        if (!x_edges_coherent) velocity_beta_x *= kTrackDeformationVelocityBetaScaleMaximum;
        if (!y_edges_coherent) velocity_beta_y *= kTrackDeformationVelocityBetaScaleMaximum;
    }

    if (observation.head_only && !track.head_only) {
        stable_motion_residual_x = observation.aim_x - current_horizontal_aim_x(track);
        stable_motion_residual_y = observation.aim_y - track.aim_y;
        track.x1 += stable_motion_residual_x * alpha;
        track.x2 += stable_motion_residual_x * alpha;
        track.y1 += stable_motion_residual_y * alpha;
        track.y2 += stable_motion_residual_y * alpha;
    } else {
        if (preserve_horizontal_box) {
            const float dx = horizontal_box_motion_residual_x * alpha;
            track.x1 += dx;
            track.x2 += dx;
        } else {
            track.x1 += (observation.x1 - track.x1) * alpha;
            track.x2 += (observation.x2 - track.x2) * alpha;
        }
        track.y1 += (observation.y1 - track.y1) * alpha;
        track.y2 += (observation.y2 - track.y2) * alpha;
        track.head_only = observation.head_only;
    }

    if (!observation.head_only) {
        if (observation.head_aim) {
            const float ratio_alpha = track.head_aim ? alpha : std::min(alpha, 0.25f);
            track.aim_ratio_x += (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
            track.aim_ratio_y += (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
            track.head_aim = true;
            track.aim_from_head = true;
            track.head_aim_loss_hold_frames = 0;
        } else if (track.head_aim) {
            // 部位门仍处于 HEAD（手枪常驻瞄头或短时丢头保护窗）而单帧漏检头框时，短保持（<=6 帧）既有头锚比例，
            // 消除 1~3 帧头框闪烁引发的头↔胸垂直抽动；部位门切回 BODY 或连续丢头超窗则立即平滑退回身体。
            if (frame.preferred_part == AimFrame::PreferredPart::HEAD &&
                !observation.aim_from_head &&
                track.head_aim_loss_hold_frames < 6) {
                ++track.head_aim_loss_hold_frames;
            } else {
                track.head_aim_loss_hold_frames = 0;
                const float ratio_alpha = std::min(alpha, 0.25f);
                track.aim_ratio_x += (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
                track.aim_ratio_y += (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
                if (std::abs(track.aim_ratio_x - observation.aim_ratio_x) < 0.01f &&
                    std::abs(track.aim_ratio_y - observation.aim_ratio_y) < 0.01f) {
                    track.head_aim = false;
                }
                track.aim_from_head = false;
            }
        } else if (observation.aim_from_head) {
            const float ratio_alpha = track.aim_from_head ? alpha : std::min(alpha, 0.25f);
            track.aim_ratio_x += (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
            track.aim_ratio_y += (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
            track.aim_from_head = true;
        } else if (!track.aim_from_head) {
            track.aim_ratio_x = observation.aim_ratio_x;
            track.aim_ratio_y = observation.aim_ratio_y;
        }
    } else if (track.head_only) {
        track.aim_ratio_x = 0.5f;
        track.aim_ratio_y = observation.aim_ratio_y;
        track.aim_from_head = true;
        track.head_aim = frame.preferred_part == AimFrame::PreferredPart::HEAD;
    } else {
        const float observed_ratio_x = normalized_position(observation.aim_x, track.x1, track.x2);
        const float observed_ratio_y = normalized_position(observation.aim_y, track.y1, track.y2);
        const float ratio_alpha = std::min(alpha, 0.25f);
        track.aim_ratio_x += (observed_ratio_x - track.aim_ratio_x) * ratio_alpha;
        track.aim_ratio_y += (observed_ratio_y - track.aim_ratio_y) * ratio_alpha;
        track.aim_from_head = true;
    }
    const auto [observed_aim_x, observed_aim_y] = point_from_ratio(
        track.x1, track.y1, track.x2, track.y2, track.aim_ratio_x, track.aim_ratio_y);
    if (box_semantics_changed) {
        track.horizontal_reference_x = observed_aim_x;
        track.aim_y = observed_aim_y;
    } else {
        track.horizontal_reference_x += stable_motion_residual_x * alpha;
        track.horizontal_reference_x += horizontal_prediction_correction_x;
        track.aim_y += stable_motion_residual_y * alpha;
        const float shape_alpha = high ? kTrackAimShapeAlphaHigh : kTrackAimShapeAlphaLow;
        const float horizontal_shape_alpha = track.horizontal_center_trend_frames > 0 ? 0.0f : shape_alpha;
        track.horizontal_reference_x +=
            (observed_aim_x - track.horizontal_reference_x) * horizontal_shape_alpha;
        const float vertical_shape_alpha = kTrackAimVerticalShapeAlpha;
        track.aim_y += (observed_aim_y - track.aim_y) * vertical_shape_alpha;
    }
    const float horizontal_width = track.x2 - track.x1;
    const float horizontal_half_range = config.body_aim_range_percent / 200.0f;
    const float horizontal_range_min_x = track.x1 + horizontal_width * (0.5f - horizontal_half_range);
    const float horizontal_range_max_x = track.x1 + horizontal_width * (0.5f + horizontal_half_range);
    track.horizontal_reference_x = std::clamp(
        track.horizontal_reference_x, horizontal_range_min_x, horizontal_range_max_x);
    track.horizontal_reference_x = std::clamp(track.horizontal_reference_x, track.x1, track.x2);
    if (horizontal_trend_active && track.horizontal_observation_initialized && !box_semantics_changed) {
        const float reference_motion_x = track.horizontal_reference_x - previous_horizontal_reference_x;
        const float observation_motion_x = observation.aim_x - track.last_observation_aim_x;
        const float reference_magnitude = std::fabs(reference_motion_x);
        const float observation_consistency = std::fabs(track.horizontal_control_translation_evidence_x);
        const float observation_magnitude =
            std::fabs(observation_motion_x) * observation_consistency * observation_consistency;
        if (reference_magnitude > 0.0f) {
            const float direction_efficiency = horizontal_direction_efficiency(track);
            const float persistence_weight = direction_efficiency * direction_efficiency;
            const float horizontal_path_share = horizontal_direction_path_share(track);
            const float observation_path_weight =
                persistence_weight + (1.0f - persistence_weight) * horizontal_path_share * horizontal_path_share;
            const float observation_supported_magnitude =
                std::min(reference_magnitude, observation_magnitude) * observation_path_weight;
            const float excess_magnitude = std::max(0.0f, reference_magnitude - observation_magnitude);
            const float supported_magnitude =
                observation_supported_magnitude + excess_magnitude * persistence_weight;
            track.horizontal_reference_x =
                previous_horizontal_reference_x + std::copysign(supported_magnitude, reference_motion_x);
            track.horizontal_reference_x = std::clamp(
                track.horizontal_reference_x, horizontal_range_min_x, horizontal_range_max_x);
            track.horizontal_reference_x = std::clamp(track.horizontal_reference_x, track.x1, track.x2);
        }
    }
    track.aim_y = std::clamp(track.aim_y, track.y1, track.y2);
    if (box_semantics_changed) {
        track.vx *= 0.5f;
        track.vy *= 0.5f;
        track.shape_deformation_x_frames = 0;
        track.shape_deformation_y_frames = 0;
        track.horizontal_center_trend_frames = 0;
        track.partial_visibility_x_frames = 0;
        track.partial_visibility_x_side = 0.0f;
        track.pose_deformation_y_frames = 0;
    } else {
        if (horizontal_trend_active && !suppress_center_velocity_x && !horizontal_maneuver_active) {
            float anchor_velocity_x = horizontal_trend.velocity_ratio * roi_width;
            if (horizontal_trend_unsupported_blend > 0.0f && robust_horizontal_velocity_valid) {
                anchor_velocity_x +=
                    (robust_horizontal_velocity_x - anchor_velocity_x) *
                    horizontal_trend_unsupported_blend;
            }
            const float anchor_correction_x = anchor_velocity_x - track.vx;
            const float anchor_gain = 1.0f - std::exp(
                -track.prediction_dt * kTrackHorizontalVelocityAnchorGainPerSecond);
            track.vx += anchor_correction_x * anchor_gain;
        }
        if (horizontal_maneuver_active && !isolate_fast_velocity_x && robust_horizontal_velocity_valid) {
            const float consistency_squared =
                robust_horizontal_translation_consistency * robust_horizontal_translation_consistency;
            const float consistency_fourth = consistency_squared * consistency_squared;
            const float velocity_scale =
                kTrackHorizontalVelocityBetaScaleMinimum +
                (kTrackHorizontalVelocityBetaScaleMaximum - kTrackHorizontalVelocityBetaScaleMinimum) *
                    consistency_fourth;
            track.vx += beta * velocity_scale * (robust_horizontal_velocity_x - track.vx);
        } else if (!horizontal_trend_active && !suppress_center_velocity_x && !isolate_fast_velocity_x) {
            track.vx += velocity_beta_x * center_motion_residual_x / track.prediction_dt;
        }
        track.vy += velocity_beta_y * center_motion_residual_y / track.prediction_dt;
    }
    // 解耦位置速度 (cx, cy, vx, vy) 与框宽高 (w, h)：双模型 IMM 卡尔曼融合观测中心，
    // 宽高形变独立做低通滤波，不将框缩放噪声注入水平/垂直速度。
    const float obs_w = observation.x2 - observation.x1;
    const float obs_h = observation.y2 - observation.y1;
    if (track.filtered_width <= 0.0f) track.filtered_width = obs_w;
    else if (!preserve_horizontal_box) track.filtered_width += (obs_w - track.filtered_width) * alpha;
    if (track.filtered_height <= 0.0f) track.filtered_height = obs_h;
    else track.filtered_height += (obs_h - track.filtered_height) * alpha;

    const float base_r = std::max(1.0f, (1.1f - observation.confidence) * 12.0f);
    const float r_var_x = base_r * (track.shape_deformation_x_frames > 0 ? 3.0f : 1.0f);
    const float r_var_y = base_r * (track.shape_deformation_y_frames > 0 ? 3.0f : 1.0f);
    const float meas_cx = preserve_horizontal_box
        ? (track.x1 + track.x2) * 0.5f
        : observation_center_x;
    if (!box_semantics_changed) {
        (void)imm_kalman_update(track.imm_x, meas_cx, r_var_x);
        (void)imm_kalman_update(track.imm_y, observation_center_y, r_var_y);
    } else {
        imm_kalman_init(track.imm_x, observation_center_x, track.vx);
        imm_kalman_init(track.imm_y, observation_center_y, track.vy);
    }
    clamp_vector(track.vx, track.vy, diagonal * kMaxTrackSpeedDiagonalsPerSecond);
    track.confidence += (observation.confidence - track.confidence) * alpha;
    track.last_observation_x1 = observation.x1;
    track.last_observation_x2 = observation.x2;
    track.last_observation_aim_x = observation.aim_x;
    track.last_observation_at = track.state_at;
    track.horizontal_observation_initialized = true;
    track.last_observation_head_only = observation.head_only;
    if (current_body_reference_width > 0.0f && !track.head_only &&
        !track.aim_from_head && !observation.head_only && !observation.aim_from_head) {
        const float observation_width = observation.x2 - observation.x1;
        const float half_range = config.body_aim_range_percent / 200.0f;
        const float visible_min_x = observation.x1 + observation_width * (0.5f - half_range);
        const float visible_max_x = observation.x1 + observation_width * (0.5f + half_range);
        const float reference_x = current_body_reference_x1 +
            current_body_reference_width * std::clamp(track.aim_ratio_x, 0.0f, 1.0f);
        track.current_body_anchor = CurrentBodyAnchor{
            std::clamp(reference_x, visible_min_x, visible_max_x),
            visible_min_x, visible_max_x};
    }
    track.matched_observation_valid = true;
    track.matched_observation_x1 = observation.x1;
    track.matched_observation_y1 = observation.y1;
    track.matched_observation_x2 = observation.x2;
    track.matched_observation_y2 = observation.y2;
    track.matched_observation_head_only = observation.head_only;
    track.matched_observation_aim_from_head = observation.aim_from_head;
    track.predicted = false;
    track.lost_frames = 0;
    ++track.hits;
    if (track.hits >= config.min_confirmed_hits) track.state = TrackState::CONFIRMED;

    // 倒地尸体持续塌缩抑制：区别于走远（等比缓缩）、蹲姿（~75% 稳定停住）与掩体瞬间半身裁切（单步跳变后高度稳定），
    // 覆盖三类真实倒地形态：
    //   1) 连续单调高度缩水（>=3 个下降台阶，或中远距离 >=18px 靶位 >=2 个大台阶且骤缩至 <=55%）；
    //   2) 快速瞬躺（1-2 帧内直接由站立窄框坍缩为横躺宽扁尸体框 aspect >= 0.85 且 height_ratio <= 0.68）；
    //   3) 身体框消失后退化为坠落至原身体下半截（膝盖/地面高度）的孤立死人头框 head_only。
    const auto push_collapsed_zone = [&](float zx1, float zy1, float zx2, float zy2) {
        const float zw = std::max(12.0f, zx2 - zx1);
        const float zh = std::max(12.0f, zy2 - zy1);
        const float pad_x = zw * 0.40f;
        const float pad_y = zh * 0.40f;
        collapsed_zones.push_back({
            zx1 - pad_x,
            zy1 - pad_y,
            zx2 + pad_x,
            zy2 + pad_y,
            frame.captured_at + std::chrono::milliseconds(1000),
            track.reference_body_height,
            track.reference_y1});
        if (collapsed_zones.size() > 8) {
            collapsed_zones.erase(collapsed_zones.begin());
        }
    };
    if (observation.head_only) {
        if (!track.collapsed && track.hits >= 3 && track.reference_body_height >= 18.0f &&
            track.reference_body_y2 > 0.0f) {
            // 原全身目标倒地后身体框消失，仅剩坠落至原站立下半截（距原脚底 <= 42% 身高的地面区）的孤立死人头：立即断锁。
            const float low_corpse_head_y =
                track.reference_body_y2 - 0.42f * track.reference_body_height;
            if (observation_center_y >= low_corpse_head_y) {
                track.collapsed = true;
                push_collapsed_zone(
                    observation.x1 - obs_w, observation.y1 - obs_h,
                    observation.x2 + obs_w, std::max(observation.y2, track.reference_body_y2));
            }
        }
    } else {
        constexpr float kCollapseMinReferenceHeight = 18.0f;
        constexpr float kCollapseStartRatio = 0.90f;
        constexpr float kCollapseHardHeightRatio = 0.62f;
        constexpr float kCollapseSevereHeightRatio = 0.52f;
        constexpr float kCollapseWideHeightRatio = 0.72f;
        constexpr float kCollapseWideAspectRatio = 0.56f;
        constexpr float kCollapseFlatCorpseAspectRatio = 0.85f;
        constexpr float kCollapseFlatCorpseHeightRatio = 0.68f;
        constexpr float kReferenceHeightDecayTauSeconds = 0.50f;
        const float obs_aspect_ratio = obs_w / std::max(1.0f, obs_h);
        if (track.reference_body_height <= 0.0f) {
            track.reference_body_height = obs_h;
            track.reference_y1 = observation.y1;
            track.reference_body_y2 = observation.y2;
            track.reference_body_aspect = obs_aspect_ratio;
        } else if (obs_h >= track.reference_body_height) {
            track.reference_body_height = obs_h;
            track.reference_y1 = observation.y1;
            track.reference_body_y2 = observation.y2;
            track.reference_body_aspect = obs_aspect_ratio;
        } else if (obs_aspect_ratio < kCollapseWideAspectRatio &&
                   obs_h >= track.reference_body_height * kCollapseWideHeightRatio &&
                   track.collapse_steps < 2) {
            const float decay_dt = clamp_delta_seconds(track.prediction_dt);
            const float decay_alpha = std::min(1.0f, decay_dt / kReferenceHeightDecayTauSeconds);
            track.reference_body_height += (obs_h - track.reference_body_height) * decay_alpha;
            track.reference_y1 += (observation.y1 - track.reference_y1) * decay_alpha;
            track.reference_body_y2 = observation.y2;
        }
        const float height_ratio = track.reference_body_height > 0.0f
            ? obs_h / track.reference_body_height : 1.0f;
        if (!track.collapsed) {
            const bool had_upright_reference =
                track.reference_body_aspect <= 0.0f || track.reference_body_aspect < 0.72f;
            if (had_upright_reference &&
                height_ratio <= kCollapseFlatCorpseHeightRatio &&
                obs_aspect_ratio >= kCollapseFlatCorpseAspectRatio) {
                ++track.flat_collapse_frames;
            } else {
                track.flat_collapse_frames = 0;
            }

            if (track.hits >= 3 && track.reference_body_height >= kCollapseMinReferenceHeight &&
                height_ratio <= kCollapseStartRatio) {
                const float min_drop = std::max(1.2f, track.reference_body_height * 0.03f);
                const float min_rise = std::max(2.0f, track.reference_body_height * 0.04f);
                if (track.collapse_last_height <= 0.0f) {
                    track.collapse_last_height = obs_h;
                    track.collapse_steps = 1;
                } else if (obs_h <= track.collapse_last_height - min_drop) {
                    track.collapse_last_height = obs_h;
                    ++track.collapse_steps;
                } else if (obs_h >= track.collapse_last_height + min_rise) {
                    track.collapse_last_height = 0.0f;
                    track.collapse_steps = 0;
                }
                const bool step_collapsed =
                    (track.collapse_steps >= 3 &&
                     (height_ratio <= kCollapseHardHeightRatio ||
                      (height_ratio <= kCollapseWideHeightRatio &&
                       obs_aspect_ratio >= kCollapseWideAspectRatio))) ||
                    (track.collapse_steps >= 4 &&
                     height_ratio <= 0.75f &&
                     obs_aspect_ratio >= 0.68f);
                const bool fast_severe_collapsed =
                    had_upright_reference &&
                    ((track.flat_collapse_frames >= 2 && track.collapse_steps >= 2) ||
                     (obs_aspect_ratio >= 1.15f && height_ratio <= 0.60f) ||
                     (track.collapse_steps >= 2 && height_ratio <= kCollapseSevereHeightRatio &&
                      obs_aspect_ratio >= kCollapseWideAspectRatio));
                if (step_collapsed || fast_severe_collapsed) {
                    track.collapsed = true;
                }
            } else {
                track.collapse_last_height = 0.0f;
                track.collapse_steps = 0;
            }
            // 全距离世界系头顶下坠累计（扣除本机最近帧垂直控制输出 dy_counts，识别正面跪倒/蜷缩倒地及贴脸底部裁切）：
            // 不误伤单步停稳的蹲姿（frame_world_drop == 0）与单步掩体半身裁切（collapse_steps < 2）。
            const bool track_confirmed_for_drop =
                !track.collapsed &&
                track.hits >= 3 &&
                track.reference_body_height >= 24.0f &&
                track.last_observation_y1 > 0.0f;
            const bool bottom_clipped_close =
                track_confirmed_for_drop &&
                observation.y2 >= roi_height * 0.94f &&
                track.reference_body_height >= roi_height * 0.38f;
            if (track_confirmed_for_drop) {
                float last_cmd_dy_px = 0.0f;
                const bool use_cmd_dy_comp =
                    bottom_clipped_close || config.human_trajectory_enabled || frame.is_sniper;
                if (use_cmd_dy_comp && issued_command_count > 0) {
                    const auto& latest_cmd = issued_commands[
                        (issued_command_next + issued_commands.size() - 1U) % issued_commands.size()];
                    const auto cmd_age = frame.captured_at - latest_cmd.issued_at;
                    if (cmd_age >= std::chrono::milliseconds(0) &&
                        cmd_age <= std::chrono::milliseconds(16)) {
                        const float cpp_y = std::max(0.05f, config.counts_per_pixel_y);
                        last_cmd_dy_px = latest_cmd.dy_counts /
                            (cpp_y * std::max(0.01f, frame.source_pixels_per_roi_pixel_y));
                    }
                }
                const float frame_world_drop =
                    (observation.y1 - track.last_observation_y1) + last_cmd_dy_px;
                if (frame_world_drop > 0.0f &&
                    (bottom_clipped_close || (observation.y1 - track.last_observation_y1) > 0.25f)) {
                    track.cumulative_world_y1_drop += frame_world_drop;
                } else if (frame_world_drop < -track.reference_body_height * 0.02f) {
                    track.cumulative_world_y1_drop = std::max(
                        0.0f, track.cumulative_world_y1_drop + frame_world_drop * 2.0f);
                }
                const bool world_drop_collapsed =
                    (track.collapse_steps >= 3 &&
                     height_ratio <= 0.76f &&
                     track.cumulative_world_y1_drop >= 0.22f * track.reference_body_height &&
                     frame_world_drop > 0.6f) ||
                    (track.collapse_steps >= 3 &&
                     height_ratio <= 0.66f &&
                     (obs_aspect_ratio >= 0.56f ||
                      track.cumulative_world_y1_drop >= 0.18f * track.reference_body_height));
                const bool close_clipped_collapsed =
                    bottom_clipped_close && last_cmd_dy_px > 0.0f &&
                    track.cumulative_world_y1_drop >= track.reference_body_height * 0.42f;
                if (world_drop_collapsed || close_clipped_collapsed) {
                    track.collapsed = true;
                }
            } else {
                track.cumulative_world_y1_drop = 0.0f;
            }
            if (track.collapsed) {
                push_collapsed_zone(observation.x1, observation.y1, observation.x2, observation.y2);
            }
        }
        track.last_observation_y1 = observation.y1;
    }
}
