#include "aim/aim_impl_internal.h"

using namespace aim::detail;

AimBackgroundMotionUse Aim::Impl::paired_background_use_x(
        const AimFrame& frame, const Track& track) noexcept {
    const auto& background = frame.background_motion_x;
    if (background.status == AimBackgroundMotionStatus::MISSING) {
        return AimBackgroundMotionUse::MISSING;
    } else if (background.status != AimBackgroundMotionStatus::VALID ||
               !std::isfinite(background.dx_roi_pixels) ||
               !std::isfinite(background.min_response) ||
               !std::isfinite(background.disagreement_roi_pixels) ||
               !std::isfinite(background.dx_roi_pixels * frame.source_pixels_per_roi_pixel_x) ||
               background.min_response < 0.0f ||
               background.disagreement_roi_pixels < 0.0f ||
               background.usable_patch_count < 2 ||
               background.observation_epoch == 0) {
        return AimBackgroundMotionUse::INVALID;
    } else if (!track.raw_observation_pair_valid) {
        return AimBackgroundMotionUse::SEMANTICS_MISMATCH;
    } else if (background.sequence != frame.sequence ||
               background.previous_sequence != track.raw_previous_sequence ||
               background.captured_at != frame.captured_at ||
               background.previous_captured_at != track.raw_previous_at ||
               background.previous_captured_at >= background.captured_at ||
               background.previous_sequence >= background.sequence ||
               background.observation_epoch != frame.observation_epoch ||
               background.observation_epoch != track.raw_previous_epoch) {
        return AimBackgroundMotionUse::PAIR_MISMATCH;
    } else {
        return AimBackgroundMotionUse::CONSUMED;
    }
}

void Aim::Impl::update_tracking_world_observation_x(
        const AimFrame& frame, const Track& track,
        const TrackingWorldObservationContext& context,
        AimControlDiagnostics& diagnostics) noexcept {
    const float controller_dt = context.controller_dt;
    const float model_observer_dt = track.raw_observation_pair_valid && frame.captured_at > track.raw_previous_at
        ? std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count()
        : controller_dt;
    const float current_common_motion_x = context.current_common_motion_x;
    const float current_common_consistency = context.current_common_consistency;
    const auto external_delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
    const auto external_pair = track.raw_observation_pair_valid
        ? external_motion_issued_sum(frame.external_motion,
            track.raw_previous_at - external_delay, frame.captured_at - external_delay)
        : std::optional<std::pair<double, double>>{std::pair{0.0, 0.0}};
    if (!external_pair && paired_background_use_x(frame, track) != AimBackgroundMotionUse::CONSUMED) return;
    const float external_x = external_pair ? static_cast<float>(external_pair->first) : 0.0f;
    const float delayed_command_x = external_x + source_pair_command_sum_x(frame, track,
        config.control_delay_ms, issued_commands, issued_command_next,
        issued_command_count, zero_anchor_history).value_or(
            delayed_issued_command(frame.captured_at).first);
    const float tracking_plant_pixels_per_count_x = context.tracking_plant_pixels_per_count_x;
    if (frame.lock_active) {
        float modelled_camera_motion_x =
            -delayed_command_x * tracking_plant_pixels_per_count_x;
        const auto& background = frame.background_motion_x;
        auto& use = diagnostics.background_motion_use_x;
        use = paired_background_use_x(frame, track);
        if (use == AimBackgroundMotionUse::CONSUMED) {
            modelled_camera_motion_x = background.dx_roi_pixels * frame.source_pixels_per_roi_pixel_x;
        }
        const float model_geometry_consistency_x = current_common_consistency;
        const bool valid_model_source_pair_x =
            track.raw_observation_pair_valid &&
            track.raw_previous_epoch == frame.observation_epoch &&
            frame.captured_at > track.raw_previous_at;
        const float model_camera_evidence_weight = valid_model_source_pair_x
            ? 1.0f : std::sqrt(std::sqrt(model_geometry_consistency_x));
        float camera_motion_evidence_weight =
            use == AimBackgroundMotionUse::CONSUMED ? 1.0f : model_camera_evidence_weight;
        float observer_dt = use == AimBackgroundMotionUse::CONSUMED
            ? std::chrono::duration<float>(
                  background.captured_at - background.previous_captured_at).count()
            : model_observer_dt;
        const auto measure_camera = [&](float camera_motion_x, float dt) {
            float observer_common_motion_x = current_common_motion_x;
            if (use == AimBackgroundMotionUse::CONSUMED || valid_model_source_pair_x) {
                const float raw_left_motion_x =
                    track.horizontal_raw_left_motion_x * frame.source_pixels_per_roi_pixel_x;
                const float raw_right_motion_x =
                    track.horizontal_raw_right_motion_x * frame.source_pixels_per_roi_pixel_x;
                const float prior_relative_motion_x =
                    tracking_plant_pixels_per_count_x * dt * tracking_target_velocity_counts_per_second_x +
                    camera_motion_x * camera_motion_evidence_weight;
                observer_common_motion_x = use == AimBackgroundMotionUse::CONSUMED
                    ? 0.5f * raw_left_motion_x + 0.5f * raw_right_motion_x
                    : std::clamp(prior_relative_motion_x,
                        std::min(raw_left_motion_x, raw_right_motion_x),
                        std::max(raw_left_motion_x, raw_right_motion_x));
            }
            const float unexplained_motion_x =
                observer_common_motion_x - camera_motion_x * camera_motion_evidence_weight;
            // 已建立有效背景光流追踪后，若某帧因大后坐力开火枪口猛踢（如 Deagle viewpunch 25~43px）+ 枪口火光
            // 导致光流短暂失效（use != CONSUMED），单帧未解释跳变远超真实人物物理步长（> 9.5 source px）：
            // 按零证据衰减世界速度，禁止将未建模镜头跳变误当作目标以数千 counts/s 瞬移灌入后续帧 world_preview。
            constexpr float kMaxUnconfirmedWorldStepSourcePixels = 9.5f;
            if (use != AimBackgroundMotionUse::CONSUMED &&
                tracking_world_motion_observed_x &&
                std::fabs(unexplained_motion_x) > kMaxUnconfirmedWorldStepSourcePixels) {
                return 0.0f;
            }
            const float raw_velocity =
                unexplained_motion_x / tracking_plant_pixels_per_count_x / dt;
            if (!std::isfinite(raw_velocity)) {
                return raw_velocity;
            }
            // 仅在启用人类轨迹或狙击上下文时拦截靶场刷新瞬移 / 开镜局部光流超物理跳变，
            // 保留离线数值/观测器闭式单元测试对无限大溢出与超高速合成轨迹的零回归语义。
            if (config.human_trajectory_enabled || frame.is_sniper) {
                constexpr float kMaxPlausibleWorldStepSourcePixels = 16.0f;
                if (use == AimBackgroundMotionUse::CONSUMED &&
                    std::fabs(unexplained_motion_x) > kMaxPlausibleWorldStepSourcePixels &&
                    std::fabs(camera_motion_x) < 0.35f * std::fabs(observer_common_motion_x)) {
                    return 0.0f;
                }
                constexpr float kMaxPlausibleWorldVelocityCountsPerSecond = 550.0f;
                return std::clamp(
                    raw_velocity,
                    -kMaxPlausibleWorldVelocityCountsPerSecond,
                    kMaxPlausibleWorldVelocityCountsPerSecond);
            }
            return raw_velocity;
        };
        float target_velocity_measurement_counts_per_second_x =
            measure_camera(modelled_camera_motion_x, observer_dt);
        float target_motion_alpha = observer_dt /
            (kTrackingTargetMotionFilterTimeSeconds + observer_dt);
        const bool zero_model_interval = source_pair_has_proven_zero_commands(
            frame, track, config.control_delay_ms, issued_commands,
            issued_command_next, issued_command_count, zero_anchor_history) &&
            external_motion_issued_proven_zero_x(frame.external_motion,
                track.raw_previous_at - external_delay, frame.captured_at - external_delay);
        const auto proposed_observer_velocity = [&]() -> double {
            if (!std::isfinite(observer_dt) || observer_dt <= 0.0f ||
                !std::isfinite(target_velocity_measurement_counts_per_second_x) ||
                !std::isfinite(tracking_target_velocity_counts_per_second_x)) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            if (use != AimBackgroundMotionUse::CONSUMED) {
                if (zero_model_interval) return 0.0;
                return tracking_target_velocity_counts_per_second_x + target_motion_alpha *
                    (target_velocity_measurement_counts_per_second_x - tracking_target_velocity_counts_per_second_x);
            }
            const bool same_measurement_interval = tracking_previous_velocity_measurement_valid_x &&
                track.raw_observation_pair_valid &&
                track.raw_previous_at == tracking_velocity_measurement_source_at_x &&
                frame.observation_epoch == tracking_velocity_measurement_epoch_x &&
                track.raw_previous_epoch == frame.observation_epoch &&
                frame.source_pixels_per_roi_pixel_x == tracking_velocity_measurement_scale_x &&
                (use == AimBackgroundMotionUse::CONSUMED) == tracking_velocity_measurement_background_x;
            const double prior_measurement = same_measurement_interval
                ? tracking_previous_velocity_measurement_x
                : tracking_target_velocity_counts_per_second_x;
            const double interval_weight = static_cast<double>(observer_dt) /
                (2.0 * kTrackingTargetMotionFilterTimeSeconds + observer_dt);
            return
                (1.0 - 2.0 * interval_weight) * tracking_target_velocity_counts_per_second_x +
                interval_weight * (prior_measurement + target_velocity_measurement_counts_per_second_x);
        };
        const auto valid_observer_velocity = [](double velocity) {
            return std::isfinite(velocity) &&
                std::fabs(velocity) <= std::numeric_limits<float>::max();
        };
        double proposed_velocity = proposed_observer_velocity();
        if (use == AimBackgroundMotionUse::CONSUMED &&
            !valid_observer_velocity(proposed_velocity)) {
            tracking_previous_velocity_measurement_valid_x = false;
            use = AimBackgroundMotionUse::INVALID;
            modelled_camera_motion_x =
                -delayed_command_x * tracking_plant_pixels_per_count_x;
            camera_motion_evidence_weight = model_camera_evidence_weight;
            observer_dt = model_observer_dt;
            target_velocity_measurement_counts_per_second_x =
                measure_camera(modelled_camera_motion_x, observer_dt);
            target_motion_alpha = observer_dt /
                (kTrackingTargetMotionFilterTimeSeconds + observer_dt);
            proposed_velocity = proposed_observer_velocity();
        }
        diagnostics.observer_camera_motion_x_source_pixels =
            modelled_camera_motion_x * camera_motion_evidence_weight;
        if (use == AimBackgroundMotionUse::CONSUMED || valid_model_source_pair_x) {
            if (valid_observer_velocity(proposed_velocity)) {
                tracking_target_velocity_counts_per_second_x = static_cast<float>(proposed_velocity);
                if (use == AimBackgroundMotionUse::CONSUMED) {
                    tracking_world_motion_observed_x = true;
                    tracking_previous_velocity_measurement_x = target_velocity_measurement_counts_per_second_x;
                    tracking_previous_velocity_measurement_valid_x = true;
                    tracking_velocity_measurement_source_at_x = frame.captured_at;
                    tracking_velocity_measurement_epoch_x = frame.observation_epoch;
                    tracking_velocity_measurement_scale_x = frame.source_pixels_per_roi_pixel_x;
                    tracking_velocity_measurement_background_x = true;
                    if (config.adapt_plant_scale && std::fabs(delayed_command_x) >= 1.5f) {
                        const float instant_plant = std::clamp(
                            -modelled_camera_motion_x / delayed_command_x, 0.05f, 10.0f);
                        if (std::isfinite(instant_plant)) {
                            if (online_plant_samples == 0) {
                                online_plant_pixels_per_count_x =
                                    effective_plant_source_pixels_per_count_x();
                            }
                            online_plant_pixels_per_count_x +=
                                (instant_plant - online_plant_pixels_per_count_x) * 0.10f;
                            ++online_plant_samples;
                        }
                    }
                } else {
                    tracking_previous_velocity_measurement_valid_x = false;
                }
            } else {
                use = AimBackgroundMotionUse::INVALID;
                tracking_previous_velocity_measurement_valid_x = false;
            }
        } else {
            tracking_previous_velocity_measurement_valid_x = false;
        }
    } else {
        tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
        tracking_world_motion_observed_x = false;
        consecutive_inconsistent_bg_frames_x = 0;
    }
    diagnostics.observer_target_velocity_x_counts_per_second =
        tracking_target_velocity_counts_per_second_x;
}

void Aim::Impl::begin_vertical_takeover(std::chrono::steady_clock::time_point at) noexcept {
    vertical_takeover = {};
    vertical_takeover.elapsed = 0.0f;
    vertical_takeover.pending = true;
    vertical_takeover.at = at;
}

float Aim::Impl::vertical_takeover_limit(const AimFrame& frame, float roi_error,
                                         std::chrono::steady_clock::time_point at) noexcept {
    const float effective_max_counts = frame.is_sniper
        ? std::max(config.max_counts_per_frame, 11.5f)
        : config.max_counts_per_frame;
    if (!frame.lock_active) return effective_max_counts;
    if (config.soft_zone_radius_percent <= 0.0f || config.soft_zone_min_strength >= 1.0f) {
        return effective_max_counts;
    }
    if (frame.recoil_y_owned) {
        vertical_takeover.gap = true;
        return 0.0f;
    }
    if (vertical_takeover.pending) {
        const float radius = std::min(frame.roi_width, frame.roi_height) *
            0.5f * config.soft_zone_radius_percent / 100.0f;
        const float excess = radius > 0.0f
            ? std::clamp(std::fabs(roi_error) / radius - 1.0f, 0.0f, 1.0f) : 0.0f;
        vertical_takeover.duration = target_transition_duration_seconds() *
            (1.0f + (1.0f - config.soft_zone_min_strength) * excess);
        vertical_takeover.elapsed = 0.0f;
        vertical_takeover.pending = false;
        vertical_takeover.gap = false;
        vertical_takeover.at = at;
    } else if (vertical_takeover.elapsed < vertical_takeover.duration) {
        const auto interval = at - vertical_takeover.at;
        const float dt = vertical_takeover.gap || interval > AimFrame::kObservationHorizon
            ? 0.0f : std::max(0.0f, std::chrono::duration<float>(interval).count());
        vertical_takeover.elapsed = std::min(vertical_takeover.duration,
            vertical_takeover.elapsed + dt);
        vertical_takeover.at = at;
        vertical_takeover.gap = false;
    }
    if (vertical_takeover.duration <= target_transition_duration_seconds()) {
        return effective_max_counts;
    }
    return effective_max_counts *
        std::min(1.0f, vertical_takeover.elapsed / vertical_takeover.duration);
}

void Aim::Impl::update_prediction_y_observer(
        const AimFrame& frame, const Track& track,
        std::chrono::steady_clock::time_point at) noexcept {
    if (!frame_prediction_enabled) return;
    const float controller_dt = controller_at == std::chrono::steady_clock::time_point{}
        ? track.prediction_dt : clamp_delta_seconds(std::chrono::duration<double>(at - controller_at).count());
    auto delayed = delayed_issued_command(at);
    if (frame.external_motion.enabled && track.raw_observation_pair_valid) {
        const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
        const auto external = external_motion_issued_sum(frame.external_motion,
            track.raw_previous_at - delay, frame.captured_at - delay);
        if (!external) return;
        const float source_dt = std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count();
        if (!std::isfinite(source_dt) || source_dt <= 0.0f) return;
        delayed.second += static_cast<float>(external->second) * controller_dt / source_dt;
    }
    const float hold_band = std::max(kControllerIntegralMinimumErrorPixels, config.deadzone_pixels * 1.5f);
    const auto update_feedforward = [&](float base_error,
                                        float relative_velocity,
                                        float source_scale,
                                        float counts_per_pixel,
                                        float delayed_command,
                                        float observer_gain_per_second,
                                        float& feedforward,
                                        float& world_motion_measurement,
                                        bool& external_motion_evidence) {
        world_motion_measurement = 0.0f;
        if (frame_prediction_enabled && !config.enable_delay_compensation) {
            feedforward *= std::exp(-kControllerFeedforwardLeakPerSecond * controller_dt);
        } else if (track.predicted) {
            feedforward *= std::exp(-kControllerFeedforwardLeakPerSecond * controller_dt);
        } else if (track.state != TrackState::CONFIRMED) {
            feedforward = 0.0f;
        } else {
            const float relative_motion_counts =
                relative_velocity * source_scale * controller_dt *
                counts_per_pixel * kControllerFeedforwardVelocityScale;
            const float measurement = delayed_command + relative_motion_counts;
            const float measurement_dt = controller_dt;
            world_motion_measurement = measurement;
            if (std::fabs(delayed_command) > 0.001f &&
                std::fabs(relative_motion_counts) > kPredictionWorldMotionMinimumCounts &&
                delayed_command * relative_motion_counts > 0.0f) {
                external_motion_evidence = true;
            }
            const float alpha = 1.0f - std::exp(-observer_gain_per_second * measurement_dt);
            feedforward += (measurement - feedforward) * alpha;
            if (frame_prediction_enabled && config.enable_delay_compensation &&
                std::fabs(measurement) <= kPredictionWorldMotionMinimumCounts) {
                feedforward *= std::exp(-kPredictionWorldMotionReleasePerSecond * measurement_dt);
            }
            if (std::fabs(base_error) > hold_band &&
                base_error * feedforward < 0.0f && std::fabs(measurement) < 0.80f) {
                feedforward = 0.0f;
            }
            if (std::fabs(base_error) <= hold_band &&
                base_error * relative_velocity < 0.0f) {
                feedforward *= std::exp(-20.0f * measurement_dt);
            }
            feedforward = std::clamp(
                feedforward,
                -kControllerFeedforwardMaximumCounts,
                kControllerFeedforwardMaximumCounts);
        }
    };
    update_feedforward((track.aim_y - frame.control_center_y) * frame.source_pixels_per_roi_pixel_y,
        track.vy, frame.source_pixels_per_roi_pixel_y, config.counts_per_pixel_y,
        delayed.second, kControllerFeedforwardObserverGainPerSecond, prediction_y_feedforward,
        prediction_y_measurement, prediction_external_motion_evidence_y);
}
