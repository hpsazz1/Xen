#include "aim/aim_impl_internal.h"

using namespace aim::detail;

void Aim::Impl::log_status_transition(AimStatus status,
                                      std::uint64_t sequence,
                                      const char* reason) noexcept {
    if (status == logged_status) return;
    const AimStatus previous = logged_status;
    logged_status = status;
    switch (status) {
        case AimStatus::SUCCESS:
            LOG_INFO("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                     AimStatusName(previous), AimStatusName(status), sequence, reason);
            break;
        case AimStatus::INVALID_INPUT:
            LOG_WARN("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                     AimStatusName(previous), AimStatusName(status), sequence, reason);
            break;
        case AimStatus::TRACKING_FAILED:
        case AimStatus::CONTROL_FAILED:
            LOG_ERROR("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                      AimStatusName(previous), AimStatusName(status), sequence, reason);
            break;
        case AimStatus::NOT_RUN:
            LOG_INFO("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                     AimStatusName(previous), AimStatusName(status), sequence, reason);
            break;
    }
}

bool Aim::Impl::valid_config() const noexcept {
    return aim::detail::valid_aim_config(config);
}

bool Aim::Impl::valid_frame_order(
        const AimFrame& frame,
        std::chrono::steady_clock::time_point control_at) const noexcept {
    return last_sequence == 0 ||
        (frame.sequence > last_sequence &&
         frame.captured_at > last_captured_at &&
         control_at > last_control_at);
}

void Aim::Impl::commit_frame_order(
        const AimFrame& frame,
        std::chrono::steady_clock::time_point control_at) noexcept {
    last_sequence = frame.sequence;
    last_captured_at = frame.captured_at;
    last_control_at = control_at;
}

void Aim::Impl::reset_all() noexcept {
    activation_frame_seen = false;
    previous_frame_locked = false;
    held_control_track_id = 0;
    held_control_epoch = 0;
    target_transition_seconds = target_transition_duration_seconds();
    target_transition_gap = false;
    vertical_takeover = {};
    recoil_owned_started_at = {};
    recoil_released_at = {};
    recoil_release_ramp_active = false;
    recoil_spray_transfer_transition = false;
    human_trajectory.reset();
    last_pistol_shot_at = {};
    pistol_shot_seen = false;
    fast_pistol_burst_heat = 0.0f;
    last_fast_pistol_update_at = {};
    last_bolt_sniper_shot_at = {};
    bolt_sniper_shot_seen = false;
    pistol_reaim_brake_triggered = false;
    previous_pistol_cycle_moving = false;
    active_pistol_gain_scale = 1.0f;
    active_pistol_cap = 0.0f;
    active_pistol_freeze_integral = false;
    active_human_guidance = {};
    controller_has_history = false;
    frame_prediction_enabled = false;
    prediction_source_gap_preserved = false;
    prediction_last_valid_source_at = {};
    prediction_policy_track_id = 0;
    prediction_policy_epoch = 0;
    tracks.clear();
    collapsed_zones.clear();
    next_track_id = 1;
    last_sequence = 0;
    last_captured_at = {};
    last_control_at = {};
    selected_track_id = 0;
    leading_track_id = 0;
    leading_frames = 0;
    switch_cooldown = 0;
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
    world_motion_measurement_x = 0.0f;
    world_motion_measurement_y = 0.0f;
    acquisition_range_radius = 0.0f;
    active_range_radius = 0.0f;
    range_locked = false;
    range_allows_control = false;
    reset_controller();
}

const char* AimBackgroundMotionStatusName(AimBackgroundMotionStatus status) noexcept {
    switch (status) {
        case AimBackgroundMotionStatus::MISSING: return "MISSING";
        case AimBackgroundMotionStatus::WARMING: return "WARMING";
        case AimBackgroundMotionStatus::UNSUPPORTED: return "UNSUPPORTED";
        case AimBackgroundMotionStatus::INVALID_PAIR: return "INVALID_PAIR";
        case AimBackgroundMotionStatus::INVALID_GEOMETRY: return "INVALID_GEOMETRY";
        case AimBackgroundMotionStatus::FOREGROUND: return "FOREGROUND";
        case AimBackgroundMotionStatus::LOW_TEXTURE: return "LOW_TEXTURE";
        case AimBackgroundMotionStatus::INCONSISTENT: return "INCONSISTENT";
        case AimBackgroundMotionStatus::VALID: return "VALID";
        case AimBackgroundMotionStatus::ESTIMATION_FAILED: return "ESTIMATION_FAILED";
    }
    return "UNKNOWN";
}

const char* AimBackgroundMotionUseName(AimBackgroundMotionUse use) noexcept {
    switch (use) {
        case AimBackgroundMotionUse::NOT_EVALUATED: return "NOT_EVALUATED";
        case AimBackgroundMotionUse::MISSING: return "MISSING";
        case AimBackgroundMotionUse::INVALID: return "INVALID";
        case AimBackgroundMotionUse::PAIR_MISMATCH: return "PAIR_MISMATCH";
        case AimBackgroundMotionUse::SEMANTICS_MISMATCH: return "SEMANTICS_MISMATCH";
        case AimBackgroundMotionUse::OBSERVATION_UNAVAILABLE: return "OBSERVATION_UNAVAILABLE";
        case AimBackgroundMotionUse::CONSUMED: return "CONSUMED";
    }
    return "UNKNOWN";
}

const char* AimStatusName(AimStatus status) noexcept {
    switch (status) {
        case AimStatus::NOT_RUN: return "NOT_RUN";
        case AimStatus::SUCCESS: return "SUCCESS";
        case AimStatus::INVALID_INPUT: return "INVALID_INPUT";
        case AimStatus::TRACKING_FAILED: return "TRACKING_FAILED";
        case AimStatus::CONTROL_FAILED: return "CONTROL_FAILED";
    }
    return "UNKNOWN";
}

const char* AimReverseTranslationResetReasonName(
        AimReverseTranslationResetReason reason) noexcept {
    switch (reason) {
        case AimReverseTranslationResetReason::NONE: return "NONE";
        case AimReverseTranslationResetReason::CANDIDATE_INACTIVE:
            return "CANDIDATE_INACTIVE";
        case AimReverseTranslationResetReason::BASE_NOT_ALIGNED:
            return "BASE_NOT_ALIGNED";
        case AimReverseTranslationResetReason::PARTIAL_SEMANTICS:
            return "PARTIAL_SEMANTICS";
        case AimReverseTranslationResetReason::PREVIOUS_DIRECTION_PENDING:
            return "PREVIOUS_DIRECTION_PENDING";
        case AimReverseTranslationResetReason::ZERO_TRANSLATION:
            return "ZERO_TRANSLATION";
        case AimReverseTranslationResetReason::OPPOSING_TRANSLATION:
            return "OPPOSING_TRANSLATION";
        case AimReverseTranslationResetReason::WEAK_BUDGET_EXHAUSTED:
            return "WEAK_BUDGET_EXHAUSTED";
        case AimReverseTranslationResetReason::WEAK_WITHOUT_STRONG_HISTORY:
            return "WEAK_WITHOUT_STRONG_HISTORY";
    }
    return "UNKNOWN";
}

Aim::Aim(const AimConfig& config) : impl_(std::make_unique<Impl>(config)) {
    if (config.human_trajectory_enabled) {
        impl_->human_trajectory.set_profile(aim::detail::load_human_trajectory_profile());
    }
    Log::register_module("aim", LogLevel::INFO);
    LOG_INFO(
        "aim",
        "Aim 已初始化: config_valid={}, prediction={}, delay_compensation={}, human_traj={}, pistol_reaim={}, person_classes={}, head_classes={}",
        impl_->valid_config(), config.enable_prediction,
        config.enable_delay_compensation, config.human_trajectory_enabled,
        config.pistol_three_stage_reaim_enabled, config.person_class_ids.size(),
        config.head_class_ids.size());
}

Aim::~Aim() = default;
Aim::Aim(Aim&&) noexcept = default;
Aim& Aim::operator=(Aim&&) noexcept = default;

AimResult Aim::process(const AimFrame& frame) noexcept {
    AimResult result;
    using clock = std::chrono::steady_clock;
    using milliseconds = std::chrono::duration<double, std::milli>;
    const auto invoked_at = clock::now();
    const auto control_at = frame.control_at == clock::time_point{}
        ? std::max(invoked_at, frame.captured_at) : frame.control_at;
    const char* invalid_reason = nullptr;
    if (!impl_) {
        invalid_reason = "Aim 实例无效";
    } else if (!impl_->valid_config()) {
        invalid_reason = "AimConfig 非法";
    } else if (frame.roi_width <= 0 || frame.roi_height <= 0) {
        invalid_reason = "ROI 尺寸非法";
    } else if (frame.sequence == 0) {
        invalid_reason = "sequence 为 0";
    } else if (frame.captured_at == std::chrono::steady_clock::time_point{}) {
        invalid_reason = "captured_at 未设置";
    } else if (control_at < frame.captured_at) {
        invalid_reason = "control_at 早于 captured_at";
    } else if (!std::isfinite(frame.control_center_x) ||
               !std::isfinite(frame.control_center_y)) {
        invalid_reason = "控制中心不是有限值";
    } else if (!std::isfinite(frame.source_pixels_per_roi_pixel_x) ||
               !std::isfinite(frame.source_pixels_per_roi_pixel_y) ||
               frame.source_pixels_per_roi_pixel_x <= 0.0f ||
               frame.source_pixels_per_roi_pixel_y <= 0.0f) {
        invalid_reason = "ROI 到 source 的像素比例非法";
    } else if (frame.external_motion.enabled && !external_motion_issued_sum(frame.external_motion,
            frame.captured_at - std::max(
                std::chrono::duration_cast<clock::duration>(std::chrono::duration<float>(impl_->config.control_delay_ms / 1000.0f)),
                std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(static_cast<double>(impl_->config.control_delay_ms) / 1000.0))),
            control_at)) {
        invalid_reason = "外部位移账本缺失或覆盖不足";
    } else if (!impl_->valid_frame_order(frame, control_at)) {
        invalid_reason = "帧序号或时间未严格递增";
    }
    if (invalid_reason) {
        result.status = AimStatus::INVALID_INPUT;
        if (impl_) {
            impl_->vertical_takeover.gap = true;
            impl_->log_status_transition(result.status, frame.sequence, invalid_reason);
        }
        return result;
    }

    const auto started = clock::now();
    try {
        if (frame.recoil_y_owned && !impl_->recoil_y_owned) {
            impl_->recoil_owned_started_at = control_at;
            impl_->recoil_release_ramp_active = false;
        } else if (!frame.recoil_y_owned && impl_->recoil_y_owned) {
            impl_->recoil_released_at = control_at;
            impl_->recoil_release_ramp_active = impl_->config.human_trajectory_enabled;
        }
        if (frame.recoil_y_owned || frame.recoil_y_owned != impl_->recoil_y_owned) {
            impl_->filtered_y = impl_->shaped_y = impl_->feedforward_y = impl_->residual_y = 0.0f;
            impl_->previous_command_y = 0.0f;
        }
        impl_->recoil_y_owned = frame.recoil_y_owned;

        const bool same_activation_epoch = impl_->held_control_epoch == frame.observation_epoch;
        const bool activation_edge = frame.lock_active &&
            ((same_activation_epoch && impl_->activation_frame_seen && !impl_->previous_frame_locked) ||
             (frame.ease_first_activation && (!impl_->activation_frame_seen || !same_activation_epoch)));
        if (!frame.lock_active || impl_->held_control_epoch != frame.observation_epoch) {
            impl_->held_control_track_id = 0;
            impl_->target_transition_seconds = impl_->target_transition_duration_seconds();
            impl_->target_transition_gap = false;
            impl_->recoil_spray_transfer_transition = false;
            impl_->vertical_takeover = {};
        }
        if (activation_edge) {
            impl_->target_transition_seconds = 0.0f;
            impl_->begin_vertical_takeover(control_at);
            impl_->target_transition_at = control_at;
            impl_->target_transition_gap = true;
        }
        impl_->activation_frame_seen = true;
        impl_->previous_frame_locked = frame.lock_active;
        impl_->held_control_epoch = frame.observation_epoch;
        if (frame.is_bolt_sniper) {
            if (frame.shot_fired_edge) {
                impl_->bolt_sniper_shot_seen = true;
                impl_->last_bolt_sniper_shot_at = control_at;
            }
            if (impl_->bolt_sniper_shot_seen) {
                const double bolt_elapsed_ms = std::chrono::duration<double, std::milli>(
                    control_at - impl_->last_bolt_sniper_shot_at).count();
                if (bolt_elapsed_ms >= 0.0 && bolt_elapsed_ms < 320.0) {
                    impl_->tracks.clear();
                    impl_->selected_track_id = 0;
                    impl_->leading_track_id = 0;
                    impl_->leading_frames = 0;
                    impl_->human_trajectory.on_no_target();
                    impl_->target_transition_gap = true;
                    impl_->vertical_takeover.gap = true;
                    impl_->reset_controller();
                    const auto finished = clock::now();
                    result.profile.total_ms =
                        std::chrono::duration_cast<milliseconds>(finished - started).count();
                    result.status = AimStatus::SUCCESS;
                    impl_->commit_frame_order(frame, control_at);
                    impl_->log_status_transition(result.status, frame.sequence, "栓动狙击拉栓退镜退避");
                    return result;
                }
                impl_->bolt_sniper_shot_seen = false;
            }
        } else {
            impl_->bolt_sniper_shot_seen = false;
        }
        const auto observations = impl_->build_observations(frame);
        const auto observed = clock::now();
        impl_->update_tracks(observations, frame);
        const auto tracked = clock::now();
        Track* target = impl_->select_target(frame);
        result.acquisition_range_radius = impl_->acquisition_range_radius;
        result.active_range_radius = impl_->active_range_radius;
        result.range_locked = impl_->range_locked;
        result.range_allows_control = impl_->range_allows_control;
        const auto selected = clock::now();

        if (target && frame.external_motion.enabled && target->raw_observation_pair_valid &&
            !external_motion_issued_sum(frame.external_motion,
                target->raw_previous_at - std::chrono::duration_cast<clock::duration>(
                    std::chrono::duration<float>(impl_->config.control_delay_ms / 1000.0f)),
                frame.captured_at)) {
            result.status = AimStatus::INVALID_INPUT;
            impl_->log_status_transition(result.status, frame.sequence, "外部位移原始帧对覆盖不足");
            impl_->vertical_takeover.gap = true;
            return result;
        }
        if (target) {
            const bool same_prediction_reference = impl_->config.enable_prediction &&
                frame.lock_active &&
                impl_->prediction_policy_track_id == target->id &&
                impl_->prediction_policy_epoch == frame.observation_epoch;
            const float previous_prediction_offset_x = impl_->prediction_offset_x;
            const float previous_prediction_offset_y = impl_->prediction_offset_y;
            impl_->prepare_prediction_policy(frame, *target);
            auto projection = impl_->projected_aim_point(frame, *target, control_at);
            if (impl_->config.enable_delay_compensation && impl_->frame_prediction_enabled &&
                !impl_->prediction_forecast_applied) {
                projection.final_x = projection.delay_compensated_x = projection.base_x;
                projection.final_y = projection.delay_compensated_y = projection.base_y;
                projection.delay_x = projection.delay_y = 0.0f;
                projection.active = projection.delay_active = false;
            }
            if (same_prediction_reference) {
                float committed_offset_x = previous_prediction_offset_x;
                float committed_offset_y = previous_prediction_offset_y;
                aim::detail::slew_prediction_offset(
                    projection.final_x - projection.base_x,
                    projection.final_y - projection.base_y,
                    projection.delay_x, projection.delay_y,
                    std::hypot(target->x2 - target->x1, target->y2 - target->y1),
                    impl_->config.max_prediction_lead_percent,
                    kPredictionOffsetMaximumSlewDiagonalsPerSecond,
                    target->prediction_dt, committed_offset_x, committed_offset_y);
                impl_->prediction_offset_x = committed_offset_x;
                impl_->prediction_offset_y = frame.recoil_y_owned ? 0.0f : committed_offset_y;
                projection.final_x = projection.base_x + committed_offset_x;
                projection.final_y = projection.base_y + impl_->prediction_offset_y;
                projection.active = std::hypot(committed_offset_x - projection.delay_x,
                    impl_->prediction_offset_y - projection.delay_y) > 0.001f;
                impl_->prediction_forecast_applied = projection.active;
            }
            if (frame.recoil_y_owned) {
                impl_->prediction_offset_y = 0.0f;
                projection.final_y = projection.delay_compensated_y = projection.base_y;
            }
            if (frame.is_fast_pistol && frame.lock_active && !frame.recoil_y_owned && !target->predicted) {
                if (impl_->controller_track_id != target->id) {
                    impl_->fast_pistol_burst_heat = 0.0f;
                    impl_->last_fast_pistol_update_at = control_at;
                } else if (impl_->last_fast_pistol_update_at != std::chrono::steady_clock::time_point{} &&
                           control_at > impl_->last_fast_pistol_update_at) {
                    const float dt_ms = std::clamp(static_cast<float>(
                        std::chrono::duration<double, std::milli>(
                            control_at - impl_->last_fast_pistol_update_at).count()), 0.0f, 500.0f);
                    impl_->fast_pistol_burst_heat *= std::exp(-dt_ms / 260.0f);
                }
                impl_->last_fast_pistol_update_at = control_at;
                if (frame.shot_fired_edge) {
                    impl_->fast_pistol_burst_heat = std::min(1.0f, impl_->fast_pistol_burst_heat + 0.34f);
                }
                if (impl_->fast_pistol_burst_heat > 0.05f) {
                    float drop_y = 0.0f;
                    float max_y = projection.base_y;
                    if (!target->head_only) {
                        const float body_h = std::max(1.0f, target->y2 - target->y1);
                        drop_y = 0.10f * body_h * impl_->fast_pistol_burst_heat;
                        max_y = target->y1 + 0.34f * body_h;
                    } else {
                        const float head_h = std::max(1.0f, target->y2 - target->y1);
                        drop_y = 0.22f * head_h * impl_->fast_pistol_burst_heat;
                        max_y = target->y2;
                    }
                    const float applied_drop = std::max(0.0f, std::min(drop_y, max_y - projection.base_y));
                    if (applied_drop > 0.0f) {
                        projection.base_y += applied_drop;
                        projection.delay_compensated_y += applied_drop;
                        projection.final_y += applied_drop;
                    }
                }
            } else {
                impl_->fast_pistol_burst_heat = 0.0f;
                impl_->last_fast_pistol_update_at = {};
            }
            impl_->update_prediction_y_observer(frame, *target, control_at);
            result.has_target = true;
            result.target.track_id = target->id;
            result.target.state = target->state;
            result.target.x1 = target->x1;
            result.target.y1 = target->y1;
            result.target.x2 = target->x2;
            result.target.y2 = target->y2;
            result.target.matched_observation_valid = target->matched_observation_valid;
            result.target.matched_observation_x1 = target->matched_observation_x1;
            result.target.matched_observation_y1 = target->matched_observation_y1;
            result.target.matched_observation_x2 = target->matched_observation_x2;
            result.target.matched_observation_y2 = target->matched_observation_y2;
            result.target.matched_observation_head_only = target->matched_observation_head_only;
            result.target.matched_observation_aim_from_head = target->matched_observation_aim_from_head;
            result.target.base_aim_x = projection.base_x;
            result.target.base_aim_y = projection.base_y;
            result.target.delay_compensated_aim_x = projection.delay_compensated_x;
            result.target.delay_compensated_aim_y = projection.delay_compensated_y;
            result.target.prediction_aim_x = projection.final_x;
            result.target.prediction_aim_y = projection.final_y;
            result.target.aim_x = projection.final_x;
            result.target.aim_y = projection.final_y;
            result.target.velocity_x = target->vx;
            result.target.velocity_y = target->vy;
            result.target.lead_x = projection.final_x - projection.delay_compensated_x;
            result.target.lead_y = projection.final_y - projection.delay_compensated_y;
            result.target.delay_compensation_x = projection.delay_x;
            result.target.delay_compensation_y = projection.delay_y;
            result.target.delay_compensation_ms_x = projection.delay_active
                ? projection.delay_seconds_x * 1000.0f : 0.0f;
            result.target.delay_compensation_ms_y = projection.delay_active
                ? projection.delay_seconds_y * 1000.0f : 0.0f;
            result.target.delay_compensation_ms = projection.delay_active
                ? std::max(projection.delay_seconds_x, projection.delay_seconds_y) * 1000.0f : 0.0f;
            result.target.observation_age_ms = projection.observation_age_seconds * 1000.0f;
            result.target.confidence = target->confidence;
            result.target.lead_active = projection.active;
            result.target.delay_compensation_active = projection.delay_active;
            result.target.predicted = target->predicted;
            if (impl_->range_allows_control) {
                if (!frame.lock_active) {
                    impl_->human_trajectory.on_no_target();
                    impl_->pistol_shot_seen = false;
                    impl_->pistol_reaim_brake_triggered = false;
                    impl_->fast_pistol_burst_heat = 0.0f;
                    impl_->last_fast_pistol_update_at = {};
                }
                result.has_command = impl_->control(
                    frame, *target,
                    projection.base_x, projection.base_y,
                    projection.delay_compensated_x, projection.delay_compensated_y,
                    projection.final_x, projection.final_y,
                    projection.modelled_response_x_counts,
                    control_at, result.control, result.command);
            } else {
                impl_->human_trajectory.on_no_target();
                impl_->pistol_shot_seen = false;
                impl_->pistol_reaim_brake_triggered = false;
                impl_->fast_pistol_burst_heat = 0.0f;
                impl_->last_fast_pistol_update_at = {};
                impl_->target_transition_gap = true;
                impl_->vertical_takeover.gap = true;
                impl_->reset_controller();
            }
        } else {
            impl_->human_trajectory.on_no_target();
            impl_->pistol_shot_seen = false;
            impl_->pistol_reaim_brake_triggered = false;
            impl_->fast_pistol_burst_heat = 0.0f;
            impl_->last_fast_pistol_update_at = {};
            impl_->target_transition_gap = true;
            impl_->vertical_takeover.gap = true;
            impl_->reset_controller();
        }
        const auto finished = clock::now();
        result.profile.observation_ms =
            std::chrono::duration_cast<milliseconds>(observed - started).count();
        result.profile.tracking_ms =
            std::chrono::duration_cast<milliseconds>(tracked - observed).count();
        result.profile.selection_ms =
            std::chrono::duration_cast<milliseconds>(selected - tracked).count();
        result.profile.control_ms =
            std::chrono::duration_cast<milliseconds>(finished - selected).count();
        result.profile.total_ms =
            std::chrono::duration_cast<milliseconds>(finished - started).count();
        result.status = AimStatus::SUCCESS;
        impl_->commit_frame_order(frame, control_at);
        impl_->log_status_transition(result.status, frame.sequence, "处理成功");
        LOG_TRACE("aim", "seq={} tracks={} target={} command={} total={:.3f}ms",
                  frame.sequence, impl_->tracks.size(), result.has_target,
                  result.has_command, result.profile.total_ms);
        return result;
    } catch (const std::exception& error) {
        impl_->reset_all();
        result.status = AimStatus::TRACKING_FAILED;
        impl_->log_status_transition(result.status, frame.sequence, error.what());
        return result;
    } catch (...) {
        impl_->reset_all();
        result.status = AimStatus::TRACKING_FAILED;
        impl_->log_status_transition(result.status, frame.sequence, "未知异常");
        return result;
    }
}

bool Aim::record_backend_completed_command(
        std::uint64_t sequence,
        std::chrono::steady_clock::time_point backend_completed_at,
        int dx_counts,
        int dy_counts) noexcept {
    return impl_ && impl_->record_backend_completed_command(
        sequence, backend_completed_at, dx_counts, dy_counts);
}

void Aim::reset() noexcept {
    if (impl_) impl_->reset_all();
}
