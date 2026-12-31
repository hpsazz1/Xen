#include "aim/aim_impl_internal.h"

using namespace aim::detail;

void Aim::Impl::record_issued_command(const AimFrame& frame,
                                      std::chrono::steady_clock::time_point issued_at,
                                      float dx_counts,
                                      float dy_counts) noexcept {
    if (!zero_anchor_history.initialized) {
        zero_anchor_history.first_issued_at = issued_at;
        zero_anchor_history.first_sequence = frame.sequence;
        zero_anchor_history.initialized = true;
    }
    if (issued_command_count == issued_commands.size()) {
        const auto& old = issued_commands[issued_command_next];
        const auto stamp = old.issued_at;
        if (!zero_anchor_history.evicted || stamp > zero_anchor_history.evicted_latest_at ||
            (stamp == zero_anchor_history.evicted_latest_at && old.sequence > zero_anchor_history.evicted_latest_sequence)) {
            zero_anchor_history.evicted_latest_at = stamp;
            zero_anchor_history.evicted_latest_sequence = old.sequence;
        }
        zero_anchor_history.evicted = true;
    }
    IssuedCommand& entry = issued_commands[issued_command_next];
    entry.sequence = frame.sequence;
    entry.issued_at = issued_at;
    entry.backend_completed_at = {};
    entry.dx_counts = frame.lock_active ? dx_counts : 0.0f;
    entry.dy_counts = frame.lock_active ? dy_counts : 0.0f;
    entry.backend_completed = false;
    issued_command_next = (issued_command_next + 1U) % issued_commands.size();
    issued_command_count = std::min(issued_command_count + 1U, issued_commands.size());
}

bool Aim::Impl::record_backend_completed_command(
        std::uint64_t sequence,
        std::chrono::steady_clock::time_point backend_completed_at,
        int dx_counts,
        int dy_counts) noexcept {
    if (sequence == 0 || backend_completed_at == std::chrono::steady_clock::time_point{}) return false;
    for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
        const std::size_t index =
            (issued_command_next + issued_commands.size() - 1U - offset) % issued_commands.size();
        IssuedCommand& candidate = issued_commands[index];
        if (candidate.sequence != sequence) continue;
        if (candidate.backend_completed || backend_completed_at < candidate.issued_at) return false;
        const bool confirms_requested_command =
            candidate.dx_counts == static_cast<float>(dx_counts) &&
            candidate.dy_counts == static_cast<float>(dy_counts);
        const bool confirms_no_command_applied = dx_counts == 0 && dy_counts == 0;
        if (!confirms_requested_command && !confirms_no_command_applied) return false;
        candidate.dx_counts = static_cast<float>(dx_counts);
        candidate.dy_counts = static_cast<float>(dy_counts);
        candidate.backend_completed_at = backend_completed_at;
        candidate.backend_completed = true;
        return true;
    }
    return false;
}

std::pair<float, float> Aim::Impl::issued_command_at_delay(
        std::chrono::steady_clock::time_point query_at,
        float delay_seconds) const noexcept {
    const auto effective_at = query_at -
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(delay_seconds));
    const IssuedCommand* best = nullptr;
    for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
        const std::size_t index =
            (issued_command_next + issued_commands.size() - 1U - offset) % issued_commands.size();
        const IssuedCommand& candidate = issued_commands[index];
        const auto command_effective_at = candidate.issued_at;
        if (command_effective_at <= effective_at &&
            (!best || command_effective_at > best->issued_at)) {
            best = &candidate;
        }
    }
    if (!best) return {0.0f, 0.0f};
    const float age_seconds = static_cast<float>(
        std::chrono::duration<double>(effective_at - best->issued_at).count());
    if (age_seconds > kControllerCommandHistoryMaximumAgeSeconds) return {0.0f, 0.0f};
    return {best->dx_counts, best->dy_counts};
}

std::pair<float, float> Aim::Impl::delayed_issued_command(
        std::chrono::steady_clock::time_point query_at) const noexcept {
    return issued_command_at_delay(query_at, config.control_delay_ms / 1000.0f);
}

PendingIssuedCommandInventory Aim::Impl::pending_issued_command_inventory(
        std::chrono::steady_clock::time_point query_at) const noexcept {
    if (config.control_delay_ms <= 0.0f) return {};
    const auto effective_at = query_at -
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
    const float delay_seconds = config.control_delay_ms / 1000.0f;
    PendingIssuedCommandInventory inventory;
    for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
        const std::size_t index =
            (issued_command_next + issued_commands.size() - 1U - offset) % issued_commands.size();
        const IssuedCommand& candidate = issued_commands[index];
        const auto command_effective_at = candidate.issued_at;
        if (command_effective_at <= effective_at) continue;
        if (command_effective_at <= query_at) {
            if (candidate.backend_completed) {
                const float age_seconds = static_cast<float>(
                    std::chrono::duration<double>(query_at - candidate.issued_at).count());
                const float remaining_age_weight = std::clamp(
                    1.0f - age_seconds / delay_seconds, 0.0f, 1.0f);
                inventory.backend_completed_weighted_x +=
                    candidate.dx_counts * remaining_age_weight;
            }
            inventory.net_x += candidate.dx_counts;
            inventory.net_y += candidate.dy_counts;
            inventory.absolute_x += std::fabs(candidate.dx_counts);
            inventory.absolute_y += std::fabs(candidate.dy_counts);
            inventory.has_positive_x = inventory.has_positive_x || candidate.dx_counts > 0.0f;
            inventory.has_negative_x = inventory.has_negative_x || candidate.dx_counts < 0.0f;
        }
    }
    return inventory;
}

PendingIssuedCommandInventory Aim::Impl::execution_command_inventory(
        const AimFrame& frame, std::chrono::steady_clock::time_point at) const noexcept {
    auto inventory = pending_issued_command_inventory(at);
    if (!frame.external_motion.enabled || config.control_delay_ms <= 0.0f) return inventory;
    const float delay_seconds = config.control_delay_ms / 1000.0f;
    const auto cutoff = at - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(delay_seconds));
    for (const auto& event : frame.external_motion.events) {
        if (event.issued_at <= cutoff || event.issued_at > at) continue;
        const float x = static_cast<float>(event.dx_counts);
        const float y = static_cast<float>(event.dy_counts);
        const float age = std::chrono::duration<float>(at - event.issued_at).count();
        inventory.net_x += x; inventory.net_y += y;
        inventory.absolute_x += std::fabs(x); inventory.absolute_y += std::fabs(y);
        inventory.backend_completed_weighted_x += x * std::clamp(1.0f - age / delay_seconds, 0.0f, 1.0f);
        inventory.has_positive_x = inventory.has_positive_x || x > 0.0f;
        inventory.has_negative_x = inventory.has_negative_x || x < 0.0f;
    }
    return inventory;
}

Aim::Impl::PredictionBackgroundPairX Aim::Impl::prediction_background_pair_x(
        const AimFrame& frame, const Track& track) const noexcept {
    const auto& background = frame.background_motion_x;
    if (background.status != AimBackgroundMotionStatus::VALID ||
        !std::isfinite(background.dx_roi_pixels) ||
        !std::isfinite(background.min_response) ||
        !std::isfinite(background.disagreement_roi_pixels) ||
        !std::isfinite(background.dx_roi_pixels * frame.source_pixels_per_roi_pixel_x) ||
        background.min_response < 0.0f ||
        background.disagreement_roi_pixels < 0.0f ||
        background.usable_patch_count < 2 ||
        background.observation_epoch == 0 ||
        !track.raw_observation_pair_valid ||
        background.sequence != frame.sequence ||
        background.previous_sequence != track.raw_previous_sequence ||
        background.captured_at != frame.captured_at ||
        background.previous_captured_at != track.raw_previous_at ||
        background.previous_captured_at >= background.captured_at ||
        background.previous_sequence >= background.sequence ||
        background.observation_epoch != frame.observation_epoch ||
        background.observation_epoch != track.raw_previous_epoch) {
        return {};
    }
    PredictionBackgroundPairX result;
    result.world_left_dx_roi = track.horizontal_raw_left_motion_x - background.dx_roi_pixels;
    result.world_right_dx_roi = track.horizontal_raw_right_motion_x - background.dx_roi_pixels;
    result.source_dt = std::chrono::duration<float>(
        background.captured_at - background.previous_captured_at).count();
    result.valid = std::isfinite(result.world_left_dx_roi) &&
        std::isfinite(result.world_right_dx_roi) &&
        std::isfinite(result.source_dt) && result.source_dt > 0.0f;
    const float world_common = common_edge_motion(result.world_left_dx_roi, result.world_right_dx_roi);
    result.world_velocity_roi = world_common / result.source_dt;
    const float source_world_velocity = result.world_velocity_roi * frame.source_pixels_per_roi_pixel_x;
    const float counts_per_roi = frame.source_pixels_per_roi_pixel_x * config.counts_per_pixel_x;
    result.measurement_counts = world_common * counts_per_roi;
    result.valid = result.valid && std::isfinite(world_common) &&
        std::isfinite(result.world_velocity_roi) && std::isfinite(source_world_velocity) &&
        std::isfinite(counts_per_roi) && counts_per_roi > 0.0f &&
        std::isfinite(result.measurement_counts) &&
        std::isfinite(result.measurement_counts / result.source_dt);
    return result;
}

std::pair<float, float> Aim::Impl::stable_prediction_world_velocity(
        const AimFrame& frame, const Track& track) noexcept {
    if (!frame.lock_active || controller_track_id != track.id) {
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
        prediction_forecast_applied = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        return {0.0f, 0.0f};
    }
    const auto stop_measurement = [&](float world_measurement,
                                      float relative_velocity,
                                      float source_scale,
                                      float counts_per_pixel,
                                      float prediction_velocity) {
        const float relative_counts = relative_velocity * source_scale *
            track.prediction_dt * counts_per_pixel *
            kControllerFeedforwardVelocityScale;
        const bool relative_motion_confirms_world_motion =
            relative_counts * prediction_velocity > 0.0f;
        return relative_motion_confirms_world_motion &&
                std::fabs(relative_counts) > std::fabs(world_measurement)
            ? relative_counts : world_measurement;
    };
    const auto update_prediction_axis = [&](
            float feedforward, float world_measurement,
            float relative_velocity, float source_scale,
            float counts_per_pixel, float establishment_seconds,
            float& prediction_velocity,
            int& low_motion_frames, float& candidate_seconds,
            int& candidate_low_motion_frames,
            bool& external_motion_evidence, float measurement_dt,
            bool precise_background) {
        if (precise_background) {
            const auto& evidence = prediction_world_interval_evidence;
            const bool source_motion_expired = evidence.zero_gap_elapsed_seconds >=
                kPredictionStaticReleaseConfirmSeconds;
            if (source_motion_expired) {
                prediction_velocity = 0.0f;
                low_motion_frames = 0;
                candidate_seconds = 0.0f;
                candidate_low_motion_frames = 0;
                external_motion_evidence = false;
                prediction_world_interval_velocity = 0.0f;
                prediction_world_interval_position = 0.0f;
                prediction_world_interval_evidence = {};
                prediction_filtered_left_vel_roi = 0.0f;
                prediction_filtered_right_vel_roi = 0.0f;
                prediction_recent_raw_common_hits = 0;
                return;
            }
            if (candidate_seconds * evidence.direction < 0.0f) candidate_seconds = 0.0f;
            if (std::fabs(candidate_seconds) < establishment_seconds) {
                if (evidence.direction == 0.0f ||
                    evidence.consistent_elapsed_seconds < establishment_seconds) {
                    prediction_velocity = 0.0f;
                    low_motion_frames = 0;
                    return;
                }
                const double qualified_seed = static_cast<double>(prediction_world_interval_velocity) *
                    source_scale * counts_per_pixel;
                if (!std::isfinite(qualified_seed) ||
                    std::fabs(qualified_seed) > std::numeric_limits<float>::max()) {
                    prediction_velocity = 0.0f;
                    return;
                }
                candidate_seconds = evidence.direction * establishment_seconds;
                prediction_velocity = static_cast<float>(qualified_seed);
                candidate_low_motion_frames = 0;
                low_motion_frames = 0;
            }
            candidate_low_motion_frames = 0;
            low_motion_frames = 0;
            const float safe_dt = std::max(measurement_dt, 0.001f);
            const float target_velocity = feedforward / safe_dt;
            const float alpha = 1.0f - std::exp(-kPredictionWorldMotionGainPerSecond * safe_dt);
            prediction_velocity += (target_velocity - prediction_velocity) * alpha;
            return;
        }
        if (!precise_background && !external_motion_evidence &&
            std::fabs(candidate_seconds) < establishment_seconds) {
            if (!aim::detail::update_prediction_motion_candidate(
                    world_measurement,
                    kPredictionWorldMotionMinimumCounts,
                    measurement_dt, establishment_seconds,
                    kPredictionEstablishmentLowMotionGraceFrames,
                    candidate_seconds, candidate_low_motion_frames)) {
                prediction_velocity = 0.0f;
                low_motion_frames = 0;
                return;
            }
        }
        candidate_low_motion_frames = 0;
        aim::detail::update_prediction_velocity_axis(
            feedforward,
            precise_background ? world_measurement : stop_measurement(
                world_measurement, relative_velocity, source_scale,
                counts_per_pixel, prediction_velocity),
            measurement_dt, kPredictionWorldMotionMinimumCounts,
            kPredictionStaticReleaseConfirmFrames,
            kPredictionWorldMotionGainPerSecond,
            kPredictionWorldMotionReleasePerSecond,
            prediction_velocity, low_motion_frames);
        if (low_motion_frames >= kPredictionStaticReleaseConfirmFrames) {
            prediction_velocity = 0.0f;
            low_motion_frames = 0;
            candidate_seconds = 0.0f;
            candidate_low_motion_frames = 0;
            external_motion_evidence = false;
            if (precise_background) {
                prediction_world_interval_evidence = {};
                prediction_world_interval_position = 0.0f;
                prediction_world_interval_velocity = 0.0f;
            }
        }
    };
    const auto background_pair = prediction_background_pair_x(frame, track);
    bool precise_background_x = false;
    float prediction_measurement_x = 0.0f;
    float prediction_feedforward_x = 0.0f;
    float prediction_measurement_dt_x = track.prediction_dt;
    const float prediction_counts_per_roi_pixel_x =
        frame.source_pixels_per_roi_pixel_x * config.counts_per_pixel_x;
    if (background_pair.valid &&
        std::isfinite(prediction_counts_per_roi_pixel_x) &&
        prediction_counts_per_roi_pixel_x > 0.0f) {
        const float safe_pair_dt = std::max(background_pair.source_dt, 0.001f);
        const float left_vel_roi = background_pair.world_left_dx_roi / safe_pair_dt;
        const float right_vel_roi = background_pair.world_right_dx_roi / safe_pair_dt;
        const float edge_alpha = safe_pair_dt / (0.016f + safe_pair_dt);
        if (std::isfinite(left_vel_roi) && std::isfinite(right_vel_roi)) {
            prediction_filtered_left_vel_roi +=
                (left_vel_roi - prediction_filtered_left_vel_roi) * edge_alpha;
            prediction_filtered_right_vel_roi +=
                (right_vel_roi - prediction_filtered_right_vel_roi) * edge_alpha;
        }
        float world_dx_roi = common_edge_motion(
            background_pair.world_left_dx_roi, background_pair.world_right_dx_roi);
        if (world_dx_roi != 0.0f) {
            prediction_recent_raw_common_hits = std::min(prediction_recent_raw_common_hits + 2, 6);
        } else {
            prediction_recent_raw_common_hits = std::max(prediction_recent_raw_common_hits - 1, 0);
            const float min_abs = std::min(
                std::fabs(prediction_filtered_left_vel_roi),
                std::fabs(prediction_filtered_right_vel_roi));
            const float max_abs = std::max(
                std::fabs(prediction_filtered_left_vel_roi),
                std::fabs(prediction_filtered_right_vel_roi));
            const float filtered_common_vel = common_edge_motion(
                prediction_filtered_left_vel_roi, prediction_filtered_right_vel_roi);
            const bool recent_bridge = prediction_recent_raw_common_hits > 0 &&
                filtered_common_vel != 0.0f && max_abs > 0.0f && min_abs >= 0.35f * max_abs;
            const bool jitter_bridge = prediction_recent_raw_common_hits > 0 &&
                filtered_common_vel != 0.0f && max_abs > 15.0f &&
                min_abs >= 0.60f * max_abs &&
                std::fabs(background_pair.world_left_dx_roi + background_pair.world_right_dx_roi) >
                    0.15f * std::fabs(filtered_common_vel) * safe_pair_dt;
            if (recent_bridge || jitter_bridge) {
                world_dx_roi = filtered_common_vel * background_pair.source_dt;
            }
        }
        const float measurement_counts = world_dx_roi * prediction_counts_per_roi_pixel_x;
        if (std::isfinite(measurement_counts) &&
            std::isfinite(measurement_counts / safe_pair_dt)) {
            precise_background_x = true;
            prediction_measurement_x = measurement_counts;
            prediction_feedforward_x = measurement_counts;
            prediction_measurement_dt_x = background_pair.source_dt;
        }
    } else if (track.raw_observation_pair_valid &&
               track.raw_previous_epoch == frame.observation_epoch &&
               frame.captured_at > track.raw_previous_at &&
               std::isfinite(prediction_counts_per_roi_pixel_x) &&
               prediction_counts_per_roi_pixel_x > 0.0f) {
        // 双轨世界速度备轨：光流缺口/遮挡期间使用 issued_commands * plant_pixels_per_count
        // 扣减自身相机位移，恢复目标在世界坐标系中的相对运动测量。
        const float source_dt = std::chrono::duration<float>(
            frame.captured_at - track.raw_previous_at).count();
        const float plant_px = effective_plant_source_pixels_per_count_x();
        const auto external_delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
        const auto external_pair = external_motion_issued_sum(
            frame.external_motion,
            track.raw_previous_at - external_delay,
            frame.captured_at - external_delay);
        const float external_x = external_pair ? static_cast<float>(external_pair->first) : 0.0f;
        const float delayed_cmd_x = external_x + source_pair_command_sum_x(
            frame, track, config.control_delay_ms,
            issued_commands, issued_command_next, issued_command_count,
            zero_anchor_history).value_or(0.0f);
        const float camera_dx_roi = -delayed_cmd_x * plant_px / frame.source_pixels_per_roi_pixel_x;
        const float world_left_dx = track.horizontal_raw_left_motion_x - camera_dx_roi;
        const float world_right_dx = track.horizontal_raw_right_motion_x - camera_dx_roi;
        const float world_dx_roi = common_edge_motion(world_left_dx, world_right_dx);
        const float measurement_counts = world_dx_roi * prediction_counts_per_roi_pixel_x;
        if (source_dt > 0.0f && std::isfinite(measurement_counts) &&
            std::isfinite(measurement_counts / std::max(source_dt, 0.001f))) {
            prediction_measurement_x = measurement_counts;
            prediction_feedforward_x = measurement_counts;
            prediction_measurement_dt_x = source_dt;
        }
    }
    if (precise_background_x) {
        const float projected_motion = prediction_measurement_x != 0.0f
            ? 0.5f * background_pair.world_left_dx_roi + 0.5f * background_pair.world_right_dx_roi
            : std::clamp(
                prediction_world_interval_velocity * prediction_measurement_dt_x,
                std::min(background_pair.world_left_dx_roi, background_pair.world_right_dx_roi),
                std::max(background_pair.world_left_dx_roi, background_pair.world_right_dx_roi));
        const float observed_velocity = projected_motion / prediction_measurement_dt_x;
        const float alpha = prediction_measurement_dt_x /
            (kTrackingTargetMotionFilterTimeSeconds + prediction_measurement_dt_x);
        const float next_velocity = prediction_world_interval_velocity +
            alpha * (observed_velocity - prediction_world_interval_velocity);
        const float observed_counts = projected_motion * prediction_counts_per_roi_pixel_x;
        if (std::isfinite(next_velocity) && std::isfinite(observed_counts)) {
            prediction_world_interval_velocity = next_velocity;
            const float roi_width = static_cast<float>(std::max(frame.roi_width, 1));
            if (!prediction_world_interval_evidence.initialized) {
                update_axis_motion_evidence(prediction_world_interval_evidence,
                    prediction_world_interval_position,
                    frame.background_motion_x.previous_captured_at);
            }
            const float interval_dx_roi = prediction_measurement_x /
                prediction_counts_per_roi_pixel_x;
            prediction_world_interval_position += interval_dx_roi / roi_width;
            update_axis_motion_evidence(prediction_world_interval_evidence,
                prediction_world_interval_position, frame.captured_at);
            prediction_feedforward_x = observed_counts;
        }
    }
    prediction_axis_measurement_x = prediction_measurement_x;
    update_prediction_axis(
        prediction_feedforward_x, prediction_measurement_x, track.vx,
        frame.source_pixels_per_roi_pixel_x, config.counts_per_pixel_x,
        config.prediction_establishment_ms / 1000.0f,
        prediction_world_velocity_x, prediction_low_motion_x_frames,
        prediction_motion_candidate_x_seconds,
        prediction_candidate_low_motion_x_frames,
        prediction_external_motion_evidence_x,
        prediction_measurement_dt_x, precise_background_x);
    if (!config.enable_vertical_prediction || frame.recoil_y_owned) {
        prediction_world_velocity_y = 0.0f;
        prediction_low_motion_y_frames = 0;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_y = false;
    } else {
        update_prediction_axis(
            prediction_y_feedforward, prediction_y_measurement, track.vy,
            frame.source_pixels_per_roi_pixel_y, config.counts_per_pixel_y,
            kPredictionVerticalMotionEstablishmentSeconds,
            prediction_world_velocity_y, prediction_low_motion_y_frames,
            prediction_motion_candidate_y_seconds,
            prediction_candidate_low_motion_y_frames,
            prediction_external_motion_evidence_y,
            track.prediction_dt, false);
    }
    if (prediction_world_velocity_x == 0.0f && prediction_world_velocity_y == 0.0f) {
        return {0.0f, 0.0f};
    }
    return {
        prediction_world_velocity_x / (config.counts_per_pixel_x * frame.source_pixels_per_roi_pixel_x),
        prediction_world_velocity_y / (config.counts_per_pixel_y * frame.source_pixels_per_roi_pixel_y)};
}

void Aim::Impl::reset_controller() noexcept {
    prediction_source_gap_preserved = false;
    prediction_last_valid_source_at = {};
    model_residual_x = {};
    prediction_axis_measurement_x = 0.0f;
    prediction_y_feedforward = 0.0f;
    prediction_y_measurement = 0.0f;
    prediction_forecast_applied = false;
    online_plant_pixels_per_count_x = 0.0f;
    online_plant_samples = 0;
    controller_track_id = 0;
    fast_pistol_burst_heat = 0.0f;
    last_fast_pistol_update_at = {};
    tracking_filtered_integral_x = 0.0f;
    tracking_filtered_proportional_x = 0.0f;
    filtered_x = 0.0f;
    filtered_y = 0.0f;
    shaped_x = 0.0f;
    shaped_y = 0.0f;
    residual_x = 0.0f;
    quantization_request_direction_x = 0;
    residual_y = 0.0f;
    feedforward_x = 0.0f;
    feedforward_y = 0.0f;
    tracking_previous_error_x = 0.0f;
    tracking_previous_control_center_x = 0.0f;
    tracking_error_derivative_x = 0.0f;
    tracking_error_derivative_initialized = false;
    tracking_target_velocity_counts_per_second_x = 0.0f;
    tracking_previous_velocity_measurement_valid_x = false;
    tracking_world_motion_observed_x = false;
    consecutive_inconsistent_bg_frames_x = 0;
    world_motion_measurement_x = 0.0f;
    world_motion_measurement_y = 0.0f;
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
    prediction_control_offset_x = 0.0f;
    prediction_control_offset_y = 0.0f;
    prediction_pending_projection_x = 0.0f;
    prediction_opposite_public_brake_x_frames = 0;
    prediction_low_motion_x_frames = 0;
    prediction_low_motion_y_frames = 0;
    issued_commands = {};
    issued_command_next = 0;
    issued_command_count = 0;
    zero_anchor_history = {};
    previous_command_x = 0.0f;
    previous_command_y = 0.0f;
    ramped_command_x = 0.0f;
    ramped_command_y = 0.0f;
    controller_at = {};
    controller_initialized = false;
    controller_lock_active = false;
    controller_has_history = false;
    shaper_initialized = false;
    active_pistol_gain_scale = 1.0f;
    active_pistol_cap = 0.0f;
    active_pistol_freeze_integral = false;
    active_human_guidance = {};
}

void Aim::Impl::clear_prediction_policy_state() noexcept {
    prediction_source_gap_preserved = false;
    prediction_last_valid_source_at = {};
    prediction_axis_measurement_x = 0.0f;
    prediction_y_feedforward = 0.0f;
    prediction_y_measurement = 0.0f;
    lead_track_id = 0;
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
    prediction_control_offset_x = 0.0f;
    prediction_control_offset_y = 0.0f;
    prediction_pending_projection_x = 0.0f;
    prediction_opposite_public_brake_x_frames = 0;
    prediction_low_motion_x_frames = 0;
    prediction_low_motion_y_frames = 0;
    prediction_forecast_applied = false;
}

void Aim::Impl::prepare_prediction_policy(const AimFrame& frame, const Track& track) noexcept {
    const auto background_pair = prediction_background_pair_x(frame, track);
    const bool recent_primary_source =
        prediction_last_valid_source_at != std::chrono::steady_clock::time_point{} &&
        frame.captured_at > prediction_last_valid_source_at &&
        frame.captured_at - prediction_last_valid_source_at <= std::chrono::milliseconds(150);
    const bool recoverable_bg_gap =
        frame.background_motion_x.status == AimBackgroundMotionStatus::FOREGROUND ||
        frame.background_motion_x.status == AimBackgroundMotionStatus::LOW_TEXTURE ||
        frame.background_motion_x.status == AimBackgroundMotionStatus::INCONSISTENT;
    const bool dual_track_fallback = config.enable_dual_track_world_velocity &&
        !background_pair.valid &&
        recoverable_bg_gap &&
        track.raw_observation_pair_valid &&
        track.raw_previous_epoch == frame.observation_epoch &&
        frame.captured_at > track.raw_previous_at &&
        (frame.external_motion.enabled || recent_primary_source);
    const bool enabled = config.enable_prediction &&
        (frame.lock_active || !config.enable_delay_compensation) &&
        !track.predicted && (background_pair.valid || dual_track_fallback);
    const bool lifecycle_changed = prediction_policy_track_id != track.id ||
        prediction_policy_epoch != frame.observation_epoch;
    const bool was_source_gap = prediction_source_gap_preserved;
    const float source_gap_seconds = std::chrono::duration<float>(
        frame.captured_at - prediction_last_valid_source_at).count();
    const float establishment_seconds = config.prediction_establishment_ms / 1000.0f;
    const float filtered_common_vel = common_edge_motion(
        prediction_filtered_left_vel_roi, prediction_filtered_right_vel_roi);
    const bool duplicate_frame_bridge =
        background_pair.world_left_dx_roi == 0.0f &&
        background_pair.world_right_dx_roi == 0.0f &&
        filtered_common_vel * lead_direction_x > 0.0f &&
        std::fabs(filtered_common_vel) > 15.0f;
    const bool preserve_source_state = !lifecycle_changed &&
        config.enable_prediction && config.control_delay_ms > 0.0f &&
        frame.lock_active && !track.predicted && lead_active &&
        std::fabs(prediction_motion_candidate_x_seconds) >= establishment_seconds &&
        prediction_last_valid_source_at != std::chrono::steady_clock::time_point{} &&
        source_gap_seconds > 0.0f &&
        source_gap_seconds < kPredictionStaticReleaseConfirmSeconds &&
        ((!enabled && recoverable_bg_gap) || (enabled && was_source_gap &&
            ((background_pair.world_left_dx_roi * lead_direction_x > 0.0f &&
              background_pair.world_right_dx_roi * lead_direction_x > 0.0f) ||
             duplicate_frame_bridge)));
    if (((enabled != frame_prediction_enabled || was_source_gap) &&
         !preserve_source_state) || lifecycle_changed ||
        (config.enable_delay_compensation && !frame.lock_active)) {
        const bool same_activation_lifecycle = !lifecycle_changed &&
            config.enable_prediction &&
            (frame.lock_active || !config.enable_delay_compensation);
        const bool previously_activated = lead_ever_activated;
        clear_prediction_policy_state();
        if (same_activation_lifecycle) {
            lead_track_id = track.id;
            lead_ever_activated = previously_activated;
        }
    }
    if (enabled && was_source_gap && preserve_source_state) {
        prediction_world_interval_evidence.last_at =
            frame.background_motion_x.previous_captured_at;
    }
    prediction_source_gap_preserved = !enabled && preserve_source_state;
    if (background_pair.valid && enabled) prediction_last_valid_source_at = frame.captured_at;
    frame_prediction_enabled = enabled;
    prediction_policy_track_id = track.id;
    prediction_policy_epoch = frame.observation_epoch;
}
