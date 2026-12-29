#include "debug/debug_internal.h"
#include "debug/recoil_report.h"
#include "debug/auxiliary_report.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <type_traits>
#include <vector>

namespace xen::debug::detail {

std::string csv_escape(const std::string& value) {
    std::string escaped = "\"";
    for (const char ch : value) {
        if (ch == '"') escaped += "\"\"";
        else escaped += ch;
    }
    escaped += '"';
    return escaped;
}

std::string json_escape(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size() + 8);
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (ch < 0x20) escaped += '?';
                else escaped += static_cast<char>(ch);
                break;
        }
    }
    return escaped;
}

const char* bool_name(bool value) noexcept {
    return value ? "true" : "false";
}

std::string auto_stop_metadata_json(const AutoStopConfig& config,
                                    const AutoStopSnapshot& snapshot) {
    std::ostringstream output;
    output << "{\"schema\":2,\"enabled\":" << bool_name(config.enabled)
           << ",\"activation_virtual_key\":" << config.activation_virtual_key
           << ",\"strategy\":\"" << (config.corrected_cycle_timing ? "CORRECTED_CYCLE_TIMING" :
                config.experimental_hud_model ? "HUD_REFERENCE_EXPERIMENT" :
                config.use_counterpulse_timing ? "H40_COUNTERPULSE" : "LEGACY_ESTIMATED") << '"'
           << ",\"hud_seeded\":" << bool_name(snapshot.hud_seeded)
           << ",\"hud_velocity\":[" << snapshot.hud_velocity[0] << ',' << snapshot.hud_velocity[1] << ']'
           << ",\"hud_plan_ms\":[" << snapshot.hud_plan_ms[0] << ',' << snapshot.hud_plan_ms[1] << ']'
           << ",\"counter_hold_ms\":" << config.counter_hold_ms
           << ",\"shot_after_release_ms\":" << config.shot_after_release_ms
           << ",\"status\":\"" << AutoStopStatusName(snapshot.status)
           << "\",\"block_reason\":\"" << AutoStopBlockReasonName(snapshot.block_reason)
           << "\",\"device_protocol_available\":"
           << bool_name(snapshot.device_protocol_available)
           << ",\"stop_evidence_available\":"
           << bool_name(snapshot.stop_evidence_available)
           << ",\"fire_permitted\":" << bool_name(snapshot.fire_permitted)
           << ",\"telemetry_available\":" << bool_name(snapshot.telemetry_available);
    const auto metric = [&](const char* name, auto value, bool measured) {
        output << ",\"" << name << "\":";
        if (snapshot.telemetry_available && measured) output << value;
        else output << "null";
    };
    metric("request_id", snapshot.request_id, snapshot.requests != 0);
    const auto stop_stamp = [&](const char* name, std::int64_t value) {
        output << ",\"" << name << "\":";
        if (snapshot.telemetry_available && snapshot.use_counterpulse_timing && value > 0)
            output << '"' << value << '"';
        else output << "null";
    };
    stop_stamp("counter_release_ack_steady_ns", snapshot.counter_release_ack_ns);
    stop_stamp("completion_ready_steady_ns", snapshot.completion_ready_ns);
    metric("requests", snapshot.requests, true);
    metric("completed", snapshot.completed, true);
    metric("canceled", snapshot.canceled, true);
    metric("aim_skips", snapshot.aim_skips, true);
    metric("acknowledged_commands", snapshot.acknowledged_commands, true);
    metric("cleanup_attempts", snapshot.cleanup_attempts, true);
    metric("cleanup_failures", snapshot.cleanup_failures, true);
    metric("release_commands", snapshot.release_commands, true);
    metric("arbiter_wait_samples", snapshot.arbiter_wait_samples, true);
    metric("max_release_overshoot_ns", snapshot.max_release_overshoot_ns,
           snapshot.release_commands != 0);
    metric("max_ack_wait_ns", snapshot.max_ack_wait_ns,
           snapshot.acknowledged_commands != 0);
    metric("max_arbiter_wait_ns", snapshot.max_arbiter_wait_ns,
           snapshot.arbiter_wait_samples != 0);
    output << ",\"cleanup_unknown\":";
    if (snapshot.telemetry_available) output << bool_name(snapshot.cleanup_unknown);
    else output << "null";
    output << ",\"speed_shadow\":{\"configured\":"
           << bool_name(config.calibrated_speed_shadow)
           << ",\"enabled\":" << bool_name(snapshot.speed_shadow_enabled)
           << ",\"model_valid\":" << bool_name(snapshot.speed_shadow_model_valid)
           << ",\"mode_stable\":" << bool_name(snapshot.speed_shadow_mode_stable)
           << ",\"would_allow\":" << bool_name(snapshot.speed_shadow_would_allow)
           << ",\"ak47_stable_speed\":" << config.ak47_stable_speed
           << ",\"ak47_target_speed\":" << snapshot.ak47_target_speed
           << ",\"ak47_threshold_used\":" << bool_name(snapshot.ak47_threshold_used)
           << ",\"horizontal_speed\":" << snapshot.speed_shadow_horizontal_speed
           << ",\"accurate_speed\":" << snapshot.speed_shadow_accurate_speed << '}';
    output << ",\"corrected_cycle_timing\":" << bool_name(config.corrected_cycle_timing)
           << ",\"cycle_phase\":\"" << AutoStopCyclePhaseName(snapshot.cycle_phase) << '"'
           << ",\"recovery_wait_ms\":" << snapshot.recovery_wait_ms
           << ",\"cycle_move_ms\":" << snapshot.cycle_move_ms
           << ",\"cycle_counter_ms\":" << snapshot.cycle_counter_ms
           << ",\"cycle_wait_ms\":" << snapshot.cycle_wait_ms
           << ",\"cycle_last_overrun_ns\":" << snapshot.cycle_last_overrun_ns;
    output << '}';
    return output.str();
}

std::string aim_external_motion_events_json(const RuntimeAimMotionEvidence& evidence) {
    std::ostringstream output;
    output << '[';
    const auto count = std::min<std::size_t>(evidence.event_count, evidence.events.size());
    for (std::size_t index = 0; index < count; ++index) {
        if (index) output << ',';
        const auto& event = evidence.events[index];
        output << "{\"id\":\"" << event.id
               << "\",\"issued_at_ns\":\""
               << std::chrono::duration_cast<std::chrono::nanoseconds>(event.issued_at.time_since_epoch()).count()
               << "\",\"completed_at_ns\":\""
               << std::chrono::duration_cast<std::chrono::nanoseconds>(event.completed_at.time_since_epoch()).count()
               << "\",\"dx_counts\":" << event.dx_counts
               << ",\"dy_counts\":" << event.dy_counts << '}';
    }
    output << ']';
    return output.str();
}

std::string trigger_metadata_json(const TriggerConfig& config,
                                  const RuntimeSnapshot& runtime) {
    std::ostringstream output;
    output << std::setprecision(9) << std::boolalpha;
    output << "{\"schema\":1,\"config\":{\"enabled\":" << config.enabled;
    const auto field = [&](const char* name, auto value) {
        output << ",\"" << name << "\":";
        if constexpr (std::is_floating_point_v<decltype(value)>) {
            if (!std::isfinite(value)) { output << "null"; return; }
        }
        output << value;
    };
    const auto ids = [&](const char* name, const std::vector<int>& values) {
        output << ",\"" << name << "\":[";
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i) output << ',';
            output << values[i];
        }
        output << ']';
    };
    field("hold_virtual_key", config.hold_virtual_key);
    field("fire_enabled", config.fire_enabled);
    field("random_timing_enabled", config.random_timing_enabled);
    field("require_stop", config.require_stop);
    field("allow_estimated_stop", config.allow_estimated_stop);
    field("calibrated_speed_allow", config.calibrated_speed_allow);
    field("fire_delay_ms", config.fire_delay_ms);
    field("shot_interval_ms", config.shot_interval_ms);
    field("press_duration_ms", config.press_duration_ms);
    field("max_hold_ms", config.max_hold_ms);
    field("max_observation_age_ms", config.max_observation_age_ms);
    field("head_width_percent", config.head_width_percent);
    field("range_percent", config.range_percent);
    field("head_height_percent", config.head_height_percent);
    field("body_width_percent", config.body_width_percent);
    field("body_height_percent", config.body_height_percent);
    field("general_width_percent", config.general_width_percent);
    field("general_height_percent", config.general_height_percent);
    field("min_confidence", config.min_confidence);
    ids("person_class_ids", config.person_class_ids);
    ids("head_class_ids", config.head_class_ids);
    ids("general_class_ids", config.general_class_ids);
    output << ",\"fire_mode\":\"" << (config.fire_mode == TriggerFireMode::SINGLE ? "SINGLE" :
        config.fire_mode == TriggerFireMode::AUTOMATIC ? "AUTOMATIC" : "UNKNOWN") << "\"}";
    const auto& snapshot = runtime.trigger;
    output << ",\"telemetry_available\":" << runtime.trigger_telemetry_available << ",\"final\":";
    const auto nullable_id = [&](const char* name, std::uint64_t value) {
        output << ",\"" << name << "\":";
        if (value) output << value; else output << "null";
    };
    if (!runtime.trigger_telemetry_available) output << "null";
    else {
        const auto phase = [&]() {
            switch (snapshot.phase) {
                case TriggerPhase::DISABLED: return "DISABLED";
                case TriggerPhase::WAITING: return "WAITING";
                case TriggerPhase::QUALIFYING: return "QUALIFYING";
                case TriggerPhase::WAIT_STOP: return "WAIT_STOP";
                case TriggerPhase::DOWN_PENDING: return "DOWN_PENDING";
                case TriggerPhase::HELD: return "HELD";
                case TriggerPhase::UP_PENDING: return "UP_PENDING";
                case TriggerPhase::COOLDOWN: return "COOLDOWN";
                case TriggerPhase::FAULT: return "FAULT";
            }
            return "UNKNOWN";
        };
        const auto region = [&]() {
            switch (snapshot.region) {
                case TriggerRegion::NONE: return "NONE";
                case TriggerRegion::HEAD: return "HEAD";
                case TriggerRegion::BODY: return "BODY";
                case TriggerRegion::GENERAL: return "GENERAL";
            }
            return "UNKNOWN";
        };
        output << "{\"phase\":\"" << phase() << "\",\"reason\":\"" << TriggerReasonName(snapshot.reason)
               << "\",\"region\":\"" << region() << '"';
        nullable_id("candidate_id", snapshot.candidate_id);
        nullable_id("observation_epoch", snapshot.observation_epoch);
        nullable_id("observation_sequence", snapshot.observation_sequence);
        nullable_id("command_id", snapshot.command_id);
        nullable_id("stop_request_id", snapshot.stop_request_id);
        output << ",\"normalized_margin\":";
        if (snapshot.region != TriggerRegion::NONE && std::isfinite(snapshot.normalized_margin)) output << snapshot.normalized_margin;
        else output << "null";
        field("faulted", snapshot.faulted);
        field("button_may_be_down", snapshot.button_may_be_down);
        field("sampled_fire_delay_ms", snapshot.sampled_fire_delay_ms);
        field("sampled_release_interval_ms", snapshot.sampled_release_interval_ms);
        field("speed_gate_required", snapshot.speed_gate_required);
        field("speed_gate_observed_allow", snapshot.speed_gate_observed_allow);
        output << '}';
    }
    // 只读取公开状态；报告接口不接触源端token、host或环境变量。
    const auto& source = runtime.source_context;
    output << ",\"source_context\":{\"available\":" << source.available << ",\"focused\":";
    if (source.available) output << source.focused; else output << "null";
    nullable_id("session_id", source.session_id);
    nullable_id("sequence", source.sequence);
    output << ",\"age_ms\":";
    if (source.age_ms >= 0) output << source.age_ms; else output << "null";
    output << "},\"execution\":" << trigger_execution_json(runtime)
           << ",\"output_arbitration\":" << output_arbitration_json(runtime) << '}';
    return output.str();
}

std::string aim_config_json(const AimConfig& config) {
    std::ostringstream output;
    output << std::setprecision(9) << std::boolalpha << '{';
    bool first = true;
    const auto field = [&](const char* name, auto value) {
        if (!first) output << ',';
        first = false;
        output << '"' << name << "\":";
        if constexpr (std::is_floating_point_v<decltype(value)>) {
            if (!std::isfinite(value)) { output << "null"; return; }
        }
        output << value;
    };
    const auto classes = [&](const char* name, const std::vector<int>& values) {
        if (!first) output << ',';
        first = false;
        output << '"' << name << "\":[";
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (index != 0) output << ',';
            output << values[index];
        }
        output << ']';
    };
    classes("person_class_ids", config.person_class_ids);
    classes("head_class_ids", config.head_class_ids);
    field("high_confidence", config.high_confidence);
    field("low_confidence", config.low_confidence);
    field("min_confirmed_hits", config.min_confirmed_hits);
    field("max_lost_frames", config.max_lost_frames);
    field("min_iou", config.min_iou);
    field("max_center_distance", config.max_center_distance);
    field("switch_margin", config.switch_margin);
    field("switch_confirm_frames", config.switch_confirm_frames);
    field("switch_cooldown_frames", config.switch_cooldown_frames);
    field("acquisition_range_percent", config.acquisition_range_percent);
    field("body_aim_height_ratio", config.body_aim_height_ratio);
    field("body_aim_range_percent", config.body_aim_range_percent);
    field("deadzone_pixels", config.deadzone_pixels);
    field("soft_zone_radius_percent", config.soft_zone_radius_percent);
    field("soft_zone_min_strength", config.soft_zone_min_strength);
    field("smoothing", config.smoothing);
    field("counts_per_pixel_x", config.counts_per_pixel_x);
    field("counts_per_pixel_y", config.counts_per_pixel_y);
    field("max_counts_per_frame", config.max_counts_per_frame);
    field("output_slew_counts_per_second", config.output_slew_counts_per_second);
    field("human_trajectory_enabled", config.human_trajectory_enabled);
    field("human_tempo_scale", config.human_tempo_scale);
    field("human_arc_strength", config.human_arc_strength);
    field("human_micro_jitter_scale", config.human_micro_jitter_scale);
    field("pistol_three_stage_reaim_enabled", config.pistol_three_stage_reaim_enabled);
    field("enable_delay_compensation", config.enable_delay_compensation);
    field("control_delay_ms", config.control_delay_ms);
    field("max_delay_compensation_ms", config.max_delay_compensation_ms);
    field("max_delay_compensation_percent", config.max_delay_compensation_percent);
    field("enable_prediction", config.enable_prediction);
    field("max_prediction_lead_percent", config.max_prediction_lead_percent);
    field("predicted_gain", config.predicted_gain);
    output << '}';
    return output.str();
}

const char* track_state_name(TrackState state) noexcept {
    switch (state) {
        case TrackState::TENTATIVE: return "TENTATIVE";
        case TrackState::CONFIRMED: return "CONFIRMED";
        case TrackState::LOST: return "LOST";
    }
    return "UNKNOWN";
}

const char* runtime_state_name(RuntimeState state) noexcept {
    switch (state) {
        case RuntimeState::STOPPED: return "STOPPED";
        case RuntimeState::STARTING: return "STARTING";
        case RuntimeState::RUNNING: return "RUNNING";
        case RuntimeState::STOPPING: return "STOPPING";
        case RuntimeState::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

const char* capture_status_name(CaptureStatus status) noexcept {
    switch (status) {
        case CaptureStatus::CLOSED: return "CLOSED";
        case CaptureStatus::READY: return "READY";
        case CaptureStatus::FRAME: return "FRAME";
        case CaptureStatus::NO_FRAME: return "NO_FRAME";
        case CaptureStatus::ACCESS_LOST: return "ACCESS_LOST";
        case CaptureStatus::INVALID_CONFIG: return "INVALID_CONFIG";
        case CaptureStatus::UNSUPPORTED: return "UNSUPPORTED";
        case CaptureStatus::FAILURE: return "FAILURE";
    }
    return "UNKNOWN";
}

void append_json_timing(std::ostringstream& output,
                        const char* name,
                        const DebugTimingSummary& timing,
                        bool last) {
    output << "    \"" << name << "\": {\"sample_count\": "
           << timing.sample_count
           << ", \"mean_ms\": " << timing.mean_ms
           << ", \"p50_ms\": " << timing.p50_ms
           << ", \"p95_ms\": " << timing.p95_ms
           << ", \"p99_ms\": " << timing.p99_ms
           << ", \"max_ms\": " << timing.max_ms << "}";
    output << (last ? '\n' : ',');
}

void append_csv_timing(std::ostringstream& output,
                       const char* name,
                       const DebugTimingSummary& timing) {
    output << "# timing," << name << ',' << timing.sample_count << ','
           << timing.mean_ms << ',' << timing.p50_ms << ','
           << timing.p95_ms << ',' << timing.p99_ms << ','
           << timing.max_ms << '\n';
}

void append_csv_queue_depth(
        std::ostringstream& output,
        const DebugQueueDepthSummary& summary) {
    output << "# ndi_video_queue_depth," << summary.sample_count << ','
           << summary.mean_frames << ',' << summary.p50_frames << ','
           << summary.p95_frames << ',' << summary.p99_frames << ','
           << summary.max_frames << '\n';
}

void append_csv_coverage_phase(
        std::ostringstream& output,
        const char* name,
        const DebugCoveragePhaseSummary& phase) {
    output << "# coverage_phase," << name << ',' << phase.sample_count << ','
           << phase.first_sequence << ',' << phase.last_sequence << ','
           << phase.runtime_overwritten_frames << ',' << phase.sequence_gaps
           << ',' << phase.trailing_runtime_overwritten_frames << ','
           << bool_name(phase.counter_matches_sequence_gaps) << '\n';
}

void append_csv_coverage(
        std::ostringstream& output,
        const DebugCoverageSummary& coverage) {
    output << "# coverage_available," << bool_name(coverage.available) << '\n'
           << "# warmup_start_overwritten_frames,"
           << coverage.warmup_start_overwritten_frames << '\n'
           << "# warmup_end_overwritten_frames,"
           << coverage.warmup_end_overwritten_frames << '\n'
           << "# formal_end_overwritten_frames,"
           << coverage.formal_end_overwritten_frames << '\n';
    append_csv_coverage_phase(output, "startup", coverage.startup);
    append_csv_coverage_phase(output, "warmup", coverage.warmup);
    append_csv_coverage_phase(output, "formal", coverage.formal);
}

void append_json_queue_depth(
        std::ostringstream& output,
        const DebugQueueDepthSummary& summary) {
    output << "  \"ndi_video_queue_depth\": {\"sample_count\": "
           << summary.sample_count
           << ", \"mean_frames\": " << summary.mean_frames
           << ", \"p50_frames\": " << summary.p50_frames
           << ", \"p95_frames\": " << summary.p95_frames
           << ", \"p99_frames\": " << summary.p99_frames
           << ", \"max_frames\": " << summary.max_frames << "},\n";
}

void append_json_coverage_phase(
        std::ostringstream& output,
        const char* name,
        const DebugCoveragePhaseSummary& phase,
        bool last) {
    output << "    \"" << name << "\": {\"sample_count\": "
           << phase.sample_count
           << ", \"first_sequence\": " << phase.first_sequence
           << ", \"last_sequence\": " << phase.last_sequence
           << ", \"runtime_overwritten_frames\": "
           << phase.runtime_overwritten_frames
           << ", \"sequence_gaps\": " << phase.sequence_gaps
           << ", \"trailing_runtime_overwritten_frames\": "
           << phase.trailing_runtime_overwritten_frames
           << ", \"counter_matches_sequence_gaps\": "
           << bool_name(phase.counter_matches_sequence_gaps) << "}"
           << (last ? '\n' : ',');
}

void append_json_coverage(
        std::ostringstream& output,
        const DebugCoverageSummary& coverage) {
    output << "  \"coverage\": {\n"
           << "    \"available\": " << bool_name(coverage.available)
           << ",\n    \"warmup_start_overwritten_frames\": "
           << coverage.warmup_start_overwritten_frames
           << ",\n    \"warmup_end_overwritten_frames\": "
           << coverage.warmup_end_overwritten_frames
           << ",\n    \"formal_end_overwritten_frames\": "
           << coverage.formal_end_overwritten_frames << ",\n";
    append_json_coverage_phase(output, "startup", coverage.startup, false);
    append_json_coverage_phase(output, "warmup", coverage.warmup, false);
    append_json_coverage_phase(output, "formal", coverage.formal, true);
    output << "  },\n";
}

std::string aim_dispatch_rejections_json(const AimDispatchRejectionSummary& summary) {
    const auto reason_name = [](AimDispatchRejection reason) {
        switch (reason) {
        case AimDispatchRejection::ENTRY_DEADLINE_EXPIRED: return "ENTRY_DEADLINE_EXPIRED";
        case AimDispatchRejection::WAIT_DEADLINE_EXPIRED: return "WAIT_DEADLINE_EXPIRED";
        case AimDispatchRejection::ACQUIRED_DEADLINE_EXPIRED: return "ACQUIRED_DEADLINE_EXPIRED";
        case AimDispatchRejection::COMPUTE_DEADLINE_EXPIRED: return "COMPUTE_DEADLINE_EXPIRED";
        case AimDispatchRejection::OUTPUT_FAULT: return "OUTPUT_FAULT";
        default: return "NONE";
        }
    };
    std::ostringstream output;
    output << std::setprecision(9);
    const auto record = [&](const AimDispatchRejectionRecord& value) {
        if (summary.total == 0) { output << "null"; return; }
        output << "{\"sequence\": \"" << value.sequence << "\", \"reason\": \""
               << reason_name(value.reason) << "\", \"wait_ms\": ";
        if (std::isfinite(value.wait_ms)) output << value.wait_ms; else output << "null";
        output << ", \"observation_age_ms\": ";
        if (std::isfinite(value.observation_age_ms)) output << value.observation_age_ms;
        else output << "null";
        output << ", \"uses_source_time\": " << bool_name(value.uses_source_time) << '}';
    };
    output << "{\"schema\": 1, \"scope\": \"runtime_cumulative\", \"total\": " << summary.total
           << ", \"entry_deadline_expired\": " << summary.entry_deadline_expired
           << ", \"wait_deadline_expired\": " << summary.wait_deadline_expired
           << ", \"acquired_deadline_expired\": " << summary.acquired_deadline_expired
           << ", \"compute_deadline_expired\": " << summary.compute_deadline_expired
           << ", \"output_fault\": " << summary.output_fault << ", \"first\": ";
    record(summary.first);
    output << ", \"last\": ";
    record(summary.last);
    output << '}';
    return output.str();
}

void append_csv_snapshot(std::ostringstream& output,
                         const RuntimeSnapshot& snapshot) {
    output << "# final_aim_dispatch_rejections,"
           << csv_escape(aim_dispatch_rejections_json(snapshot.aim_dispatch_rejections)) << '\n';
    output
        << "# final_runtime_state," << runtime_state_name(snapshot.state) << '\n'
        << "# final_capture_status,"
        << capture_status_name(snapshot.capture_status) << '\n'
        << "# final_detection_status,"
        << DetectionStatusName(snapshot.detection_status) << '\n'
        << "# final_aim_status," << AimStatusName(snapshot.aim_status) << '\n'
        << "# final_mouse_status,"
        << MouseStatusName(snapshot.mouse_status) << '\n'
        << "# final_provider," << csv_escape(snapshot.provider) << '\n'
        << "# final_active_model_path,"
        << csv_escape(snapshot.active_model_path) << '\n'
        << "# final_last_error," << csv_escape(snapshot.last_error) << '\n'
        << "# final_detector_reload_error,"
        << csv_escape(snapshot.detector_reload_error) << '\n'
        << "# final_detector_generation,"
        << snapshot.detector_generation << '\n'
        << "# final_captured_frames," << snapshot.captured_frames << '\n'
        << "# final_processed_frames," << snapshot.processed_frames << '\n'
        << "# final_failed_frames," << snapshot.failed_frames << '\n'
        << "# final_source_dropped_frames,"
        << snapshot.source_dropped_frames << '\n'
        << "# final_duplication_recoveries,"
        << snapshot.duplication_recoveries << '\n'
        << "# final_transport_dropped_frames,"
        << snapshot.transport_dropped_frames << '\n'
        << "# final_transport_invalid_packets,"
        << snapshot.transport_invalid_packets << '\n'
        << "# final_source_received_frames,"
        << snapshot.source_received_frames << '\n'
        << "# final_overwritten_frames,"
        << snapshot.overwritten_frames << '\n'
        << "# final_mouse_commands," << snapshot.mouse_commands << '\n'
        << "# final_debug_samples_dropped,"
        << snapshot.debug_samples_dropped << '\n'
        << "# final_preview_enabled,"
        << bool_name(snapshot.preview_enabled) << '\n'
        << "# final_preview_sampled_frames,"
        << snapshot.preview_sampled_frames << '\n'
        << "# final_preview_dropped_frames,"
        << snapshot.preview_dropped_frames << '\n'
        << "# final_last_sequence," << snapshot.last_sequence << '\n'
        << "# final_encoded_width," << snapshot.encoded_width << '\n'
        << "# final_encoded_height," << snapshot.encoded_height << '\n'
        << "# final_source_width," << snapshot.source_width << '\n'
        << "# final_source_height," << snapshot.source_height << '\n'
        << "# final_roi_x," << snapshot.capture_roi_x << '\n'
        << "# final_roi_y," << snapshot.capture_roi_y << '\n'
        << "# final_roi_width," << snapshot.capture_roi_width << '\n'
        << "# final_roi_height," << snapshot.capture_roi_height << '\n'
        << "# final_source_pixels_per_pixel_x,"
        << snapshot.source_pixels_per_pixel_x << '\n'
        << "# final_source_pixels_per_pixel_y,"
        << snapshot.source_pixels_per_pixel_y << '\n'
        << "# final_capture_fps," << snapshot.capture_fps << '\n'
        << "# final_source_fps," << snapshot.source_fps << '\n'
        << "# final_control_latency_available,"
        << bool_name(snapshot.control_latency_available) << '\n'
        << "# final_control_latency_sample_count,"
        << snapshot.control_latency_sample_count << '\n'
        << "# final_control_latency_last_ms,"
        << snapshot.control_latency_last_ms << '\n'
        << "# final_control_latency_p50_ms,"
        << snapshot.control_latency_p50_ms << '\n'
        << "# final_control_latency_p95_ms,"
        << snapshot.control_latency_p95_ms << '\n'
        << "# final_d3d11_cuda_interop,"
        << bool_name(snapshot.d3d11_cuda_interop) << '\n'
        << "# final_d3d11_directml_interop,"
        << bool_name(snapshot.d3d11_directml_interop) << '\n'
        << "# final_output_allowed_by_config,"
        << bool_name(snapshot.output_allowed_by_config) << '\n'
        << "# final_output_armed," << bool_name(snapshot.output_armed) << '\n'
        << "# final_emergency_stopped,"
        << bool_name(snapshot.emergency_stopped) << '\n';
}

void append_json_snapshot(std::ostringstream& output,
                          const RuntimeSnapshot& snapshot) {
    output
        << "  \"final_snapshot\": {\n"
        << "    \"aim_dispatch_rejections\": "
        << aim_dispatch_rejections_json(snapshot.aim_dispatch_rejections) << ",\n"
        << "    \"runtime_state\": \"" << runtime_state_name(snapshot.state)
        << "\",\n    \"capture_status\": \""
        << capture_status_name(snapshot.capture_status)
        << "\",\n    \"detection_status\": \""
        << DetectionStatusName(snapshot.detection_status)
        << "\",\n    \"aim_status\": \""
        << AimStatusName(snapshot.aim_status)
        << "\",\n    \"mouse_status\": \""
        << MouseStatusName(snapshot.mouse_status)
        << "\",\n    \"provider\": \"" << json_escape(snapshot.provider)
        << "\",\n    \"active_model_path\": \""
        << json_escape(snapshot.active_model_path)
        << "\",\n    \"last_error\": \""
        << json_escape(snapshot.last_error)
        << "\",\n    \"detector_reload_error\": \""
        << json_escape(snapshot.detector_reload_error) << "\",\n"
        << "    \"detector_generation\": "
        << snapshot.detector_generation << ",\n"
        << "    \"captured_frames\": " << snapshot.captured_frames << ",\n"
        << "    \"processed_frames\": " << snapshot.processed_frames << ",\n"
        << "    \"failed_frames\": " << snapshot.failed_frames << ",\n"
        << "    \"source_dropped_frames\": "
        << snapshot.source_dropped_frames << ",\n"
        << "    \"duplication_recoveries\": "
        << snapshot.duplication_recoveries << ",\n"
        << "    \"transport_dropped_frames\": "
        << snapshot.transport_dropped_frames << ",\n"
        << "    \"transport_invalid_packets\": "
        << snapshot.transport_invalid_packets << ",\n"
        << "    \"source_received_frames\": "
        << snapshot.source_received_frames << ",\n"
        << "    \"overwritten_frames\": "
        << snapshot.overwritten_frames << ",\n"
        << "    \"mouse_commands\": " << snapshot.mouse_commands << ",\n"
        << "    \"debug_samples_dropped\": "
        << snapshot.debug_samples_dropped << ",\n"
        << "    \"preview_enabled\": "
        << bool_name(snapshot.preview_enabled) << ",\n"
        << "    \"preview_sampled_frames\": "
        << snapshot.preview_sampled_frames << ",\n"
        << "    \"preview_dropped_frames\": "
        << snapshot.preview_dropped_frames << ",\n"
        << "    \"last_sequence\": " << snapshot.last_sequence << ",\n"
        << "    \"encoded_width\": " << snapshot.encoded_width << ",\n"
        << "    \"encoded_height\": " << snapshot.encoded_height << ",\n"
        << "    \"source_width\": " << snapshot.source_width << ",\n"
        << "    \"source_height\": " << snapshot.source_height << ",\n"
        << "    \"roi_x\": " << snapshot.capture_roi_x << ",\n"
        << "    \"roi_y\": " << snapshot.capture_roi_y << ",\n"
        << "    \"roi_width\": " << snapshot.capture_roi_width << ",\n"
        << "    \"roi_height\": " << snapshot.capture_roi_height << ",\n"
        << "    \"source_pixels_per_pixel_x\": "
        << snapshot.source_pixels_per_pixel_x << ",\n"
        << "    \"source_pixels_per_pixel_y\": "
        << snapshot.source_pixels_per_pixel_y << ",\n"
        << "    \"capture_fps\": " << snapshot.capture_fps << ",\n"
        << "    \"source_fps\": " << snapshot.source_fps << ",\n"
        << "    \"control_latency_available\": "
        << bool_name(snapshot.control_latency_available) << ",\n"
        << "    \"control_latency_sample_count\": "
        << snapshot.control_latency_sample_count << ",\n"
        << "    \"control_latency_last_ms\": "
        << snapshot.control_latency_last_ms << ",\n"
        << "    \"control_latency_p50_ms\": "
        << snapshot.control_latency_p50_ms << ",\n"
        << "    \"control_latency_p95_ms\": "
        << snapshot.control_latency_p95_ms << ",\n"
        << "    \"d3d11_cuda_interop\": "
        << bool_name(snapshot.d3d11_cuda_interop) << ",\n"
        << "    \"d3d11_directml_interop\": "
        << bool_name(snapshot.d3d11_directml_interop) << ",\n"
        << "    \"output_allowed_by_config\": "
        << bool_name(snapshot.output_allowed_by_config) << ",\n"
        << "    \"output_armed\": " << bool_name(snapshot.output_armed)
        << ",\n    \"emergency_stopped\": "
        << bool_name(snapshot.emergency_stopped) << "\n  },\n";
}

} // namespace xen::debug::detail
