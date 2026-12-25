#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "debug/debug.h"
#include "debug/session_statistics_internal.h"
#include "debug/recoil_report.h"
#include "debug/auxiliary_report.h"
#include "runtime/statistics_internal.h"

#include "log/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <type_traits>
#include <vector>

namespace {

constexpr char kAimLockMarkerSuffix[] = ".aim-lock-active";
constexpr auto kAimLockMarkerHeartbeatInterval =
    std::chrono::milliseconds(250);

struct TimingValues {
    std::vector<double> capture;
    std::vector<double> queue;
    std::vector<double> preprocess;
    std::vector<double> inference;
    std::vector<double> h2d;
    std::vector<double> d3d11_to_cuda;
    std::vector<double> d3d11_to_directml;
    std::vector<double> gpu_preprocess;
    std::vector<double> execution;
    std::vector<double> d2h;
    std::vector<double> postprocess;
    std::vector<double> background_motion;
    std::vector<double> aim;
    std::vector<double> mouse;
    std::vector<double> total;
    std::vector<double> source_to_capture;
    std::vector<double> source_to_control;
    std::vector<double> source_clock_uncertainty;
    std::vector<double> source_clock_round_trip;
    std::vector<double> source_clock_mapping_age;
    std::vector<double> capture_to_control;
    std::vector<double> control_to_mouse_backend_completion;
    std::vector<double> capture_to_mouse_backend_completion;
    std::vector<double> source_to_mouse_backend_completion;
    std::vector<double> control_to_mouse_protocol_ack;
    std::vector<double> capture_to_mouse_protocol_ack;
    std::vector<double> source_to_mouse_protocol_ack;
    std::vector<double> control_to_mouse_physical_effect;
    std::vector<double> capture_to_mouse_physical_effect;
    std::vector<double> source_to_mouse_physical_effect;
    std::vector<double> ndi_receive_call;
    std::vector<double> ndi_metadata;
    std::vector<double> ndi_geometry;
    std::vector<double> ndi_pool_acquire;
    std::vector<double> ndi_color_convert;
    std::vector<double> ndi_performance_query;
    std::vector<double> ndi_queue_query;
    std::vector<double> ndi_pool_publish;
    std::vector<double> runtime_capture_grab;
    std::vector<double> runtime_queue_publish;
    std::vector<double> runtime_handoff;
    std::vector<double> preview;
    std::vector<double> snapshot;
    std::vector<double> snapshot_lock_wait;
    std::vector<double> debug_ring;
    std::vector<double> profile_window;
    std::vector<double> service_tail;
    std::vector<double> pipeline_service;
    std::vector<double> pipeline_complete;
    std::vector<double> ndi_video_queue_depth;
};

void set_error(std::string& output, const std::string& value) noexcept {
    try {
        output = value;
    } catch (...) {
    }
}

DebugTimingSummary summarize(std::vector<double>& values) {
    DebugTimingSummary result;
    result.sample_count = values.size();
    if (values.empty()) return result;
    result.mean_ms = std::accumulate(values.begin(), values.end(), 0.0) /
                    static_cast<double>(values.size());
    result.max_ms = *std::max_element(values.begin(), values.end());
    // 先按原始顺序求均值，再原地排序一次供三个分位数使用。
    std::sort(values.begin(), values.end());
    result.p50_ms = runtime::detail::sorted_percentile(values, 0.50);
    result.p95_ms = runtime::detail::sorted_percentile(values, 0.95);
    result.p99_ms = runtime::detail::sorted_percentile(values, 0.99);
    return result;
}

DebugQueueDepthSummary summarize_queue_depth(
        std::vector<double>& values) {
    DebugQueueDepthSummary result;
    result.sample_count = values.size();
    if (values.empty()) return result;
    result.mean_frames =
        std::accumulate(values.begin(), values.end(), 0.0) /
        static_cast<double>(values.size());
    result.max_frames = static_cast<int>(
        *std::max_element(values.begin(), values.end()));
    std::sort(values.begin(), values.end());
    result.p50_frames = runtime::detail::sorted_percentile(values, 0.50);
    result.p95_frames = runtime::detail::sorted_percentile(values, 0.95);
    result.p99_frames = runtime::detail::sorted_percentile(values, 0.99);
    return result;
}

void collect_timing(TimingValues& values,
                    const RuntimePipelineSample& sample) {
    values.capture.push_back(sample.profile.capture_ms);
    values.queue.push_back(sample.profile.queue_ms);
    values.preprocess.push_back(sample.profile.detector.preprocess_ms);
    values.inference.push_back(sample.profile.detector.inference_ms);
    values.h2d.push_back(sample.profile.detector.h2d_ms);
    values.d3d11_to_cuda.push_back(
        sample.profile.detector.d3d11_to_cuda_ms);
    values.d3d11_to_directml.push_back(
        sample.profile.detector.d3d11_to_directml_ms);
    values.gpu_preprocess.push_back(
        sample.profile.detector.gpu_preprocess_ms);
    values.execution.push_back(sample.profile.detector.execution_ms);
    values.d2h.push_back(sample.profile.detector.d2h_ms);
    values.postprocess.push_back(sample.profile.detector.postprocess_ms);
    values.background_motion.push_back(sample.profile.background_motion_ms);
    values.aim.push_back(sample.profile.aim.total_ms);
    values.mouse.push_back(sample.profile.mouse_ms);
    values.total.push_back(sample.profile.total_ms);
    if (sample.profile.source_timing_valid) {
        values.source_to_capture.push_back(
            sample.profile.source_to_capture_ms);
        values.source_to_control.push_back(
            sample.profile.source_to_control_ms);
        values.source_clock_uncertainty.push_back(
            sample.profile.source_clock_uncertainty_ms);
        values.source_clock_round_trip.push_back(
            sample.profile.source_clock_round_trip_ms);
        values.source_clock_mapping_age.push_back(
            sample.profile.source_clock_mapping_age_ms);
    }
    if (sample.profile.control_timing_valid) {
        values.capture_to_control.push_back(
            sample.profile.capture_to_control_ms);
    }
    if (sample.profile.mouse_backend_completion_timing_valid) {
        values.control_to_mouse_backend_completion.push_back(
            sample.profile.control_to_mouse_backend_completion_ms);
        values.capture_to_mouse_backend_completion.push_back(
            sample.profile.capture_to_mouse_backend_completion_ms);
        if (sample.profile.source_timing_valid) {
            values.source_to_mouse_backend_completion.push_back(
                sample.profile.source_to_mouse_backend_completion_ms);
        }
    }
    if (sample.profile.mouse_protocol_ack_timing_valid) {
        values.control_to_mouse_protocol_ack.push_back(
            sample.profile.control_to_mouse_protocol_ack_ms);
        values.capture_to_mouse_protocol_ack.push_back(
            sample.profile.capture_to_mouse_protocol_ack_ms);
        if (sample.profile.source_timing_valid) {
            values.source_to_mouse_protocol_ack.push_back(
                sample.profile.source_to_mouse_protocol_ack_ms);
        }
    }
    if (sample.profile.mouse_physical_effect_timing_valid) {
        values.control_to_mouse_physical_effect.push_back(
            sample.profile.control_to_mouse_physical_effect_ms);
        values.capture_to_mouse_physical_effect.push_back(
            sample.profile.capture_to_mouse_physical_effect_ms);
        if (sample.profile.source_timing_valid) {
            values.source_to_mouse_physical_effect.push_back(
                sample.profile.source_to_mouse_physical_effect_ms);
        }
    }
    const auto& capture = sample.capture_stages;
    if (capture.ndi_valid) {
        values.ndi_receive_call.push_back(capture.receive_call_ms);
        values.ndi_metadata.push_back(capture.metadata_ms);
        values.ndi_geometry.push_back(capture.geometry_ms);
        values.ndi_pool_acquire.push_back(capture.pool_acquire_ms);
        values.ndi_color_convert.push_back(capture.color_convert_ms);
        values.ndi_pool_publish.push_back(capture.pool_publish_ms);
        if (capture.performance_query_sampled) {
            values.ndi_performance_query.push_back(
                capture.performance_query_ms);
        }
        if (capture.queue_depth_sampled) {
            values.ndi_queue_query.push_back(capture.queue_query_ms);
            values.ndi_video_queue_depth.push_back(
                static_cast<double>(capture.queued_video_frames));
        }
    }
    if (capture.runtime_handoff_valid) {
        values.runtime_capture_grab.push_back(
            capture.runtime_capture_grab_ms);
        values.runtime_queue_publish.push_back(
            capture.runtime_queue_publish_ms);
        values.runtime_handoff.push_back(
            capture.runtime_capture_grab_ms +
            capture.runtime_queue_publish_ms);
    }
    if (sample.service.valid) {
        values.preview.push_back(sample.service.preview_ms);
        values.snapshot.push_back(sample.service.snapshot_ms);
        values.snapshot_lock_wait.push_back(
            sample.service.snapshot_lock_wait_ms);
        values.debug_ring.push_back(sample.service.debug_ring_ms);
        values.profile_window.push_back(sample.service.profile_window_ms);
        values.service_tail.push_back(sample.service.service_tail_ms);
        values.pipeline_service.push_back(
            sample.service.pipeline_service_ms);
        values.pipeline_complete.push_back(
            sample.service.pipeline_complete_ms);
    }
}

DebugReportSummary make_summary(
        const std::vector<RuntimePipelineSample>& samples,
        std::uint64_t report_dropped,
        std::uint64_t runtime_dropped) {
    DebugReportSummary result;
    result.sample_count = samples.size();
    result.report_samples_dropped = report_dropped;
    result.runtime_samples_dropped = runtime_dropped;
    TimingValues values;
    std::size_t successful_count = 0;
    for (const auto& sample : samples) {
        if (!debug_sample_succeeded(sample)) continue;
        ++successful_count;
        collect_timing(values, sample);
    }
    result.successful_samples = successful_count;
    result.failed_samples = result.sample_count - successful_count;
    result.capture = summarize(values.capture);
    result.queue = summarize(values.queue);
    result.preprocess = summarize(values.preprocess);
    result.inference = summarize(values.inference);
    result.h2d = summarize(values.h2d);
    result.d3d11_to_cuda = summarize(values.d3d11_to_cuda);
    result.d3d11_to_directml = summarize(
        values.d3d11_to_directml);
    result.gpu_preprocess = summarize(values.gpu_preprocess);
    result.execution = summarize(values.execution);
    result.d2h = summarize(values.d2h);
    result.postprocess = summarize(values.postprocess);
    result.aim = summarize(values.aim);
    result.background_motion = summarize(values.background_motion);
    result.mouse = summarize(values.mouse);
    result.total = summarize(values.total);
    result.source_to_capture = summarize(values.source_to_capture);
    result.source_to_control = summarize(values.source_to_control);
    result.source_clock_uncertainty = summarize(
        values.source_clock_uncertainty);
    result.source_clock_round_trip = summarize(
        values.source_clock_round_trip);
    result.source_clock_mapping_age = summarize(
        values.source_clock_mapping_age);
    result.capture_to_control = summarize(values.capture_to_control);
    result.control_to_mouse_backend_completion = summarize(
        values.control_to_mouse_backend_completion);
    result.capture_to_mouse_backend_completion = summarize(
        values.capture_to_mouse_backend_completion);
    result.source_to_mouse_backend_completion = summarize(
        values.source_to_mouse_backend_completion);
    result.control_to_mouse_protocol_ack = summarize(
        values.control_to_mouse_protocol_ack);
    result.capture_to_mouse_protocol_ack = summarize(
        values.capture_to_mouse_protocol_ack);
    result.source_to_mouse_protocol_ack = summarize(
        values.source_to_mouse_protocol_ack);
    result.control_to_mouse_physical_effect = summarize(
        values.control_to_mouse_physical_effect);
    result.capture_to_mouse_physical_effect = summarize(
        values.capture_to_mouse_physical_effect);
    result.source_to_mouse_physical_effect = summarize(
        values.source_to_mouse_physical_effect);
    result.ndi_receive_call = summarize(values.ndi_receive_call);
    result.ndi_metadata = summarize(values.ndi_metadata);
    result.ndi_geometry = summarize(values.ndi_geometry);
    result.ndi_pool_acquire = summarize(values.ndi_pool_acquire);
    result.ndi_color_convert = summarize(values.ndi_color_convert);
    result.ndi_performance_query = summarize(
        values.ndi_performance_query);
    result.ndi_queue_query = summarize(values.ndi_queue_query);
    result.ndi_pool_publish = summarize(values.ndi_pool_publish);
    result.runtime_capture_grab = summarize(values.runtime_capture_grab);
    result.runtime_queue_publish = summarize(
        values.runtime_queue_publish);
    result.runtime_handoff = summarize(values.runtime_handoff);
    result.preview = summarize(values.preview);
    result.snapshot = summarize(values.snapshot);
    result.snapshot_lock_wait = summarize(values.snapshot_lock_wait);
    result.debug_ring = summarize(values.debug_ring);
    result.profile_window = summarize(values.profile_window);
    result.service_tail = summarize(values.service_tail);
    result.pipeline_service = summarize(values.pipeline_service);
    result.pipeline_complete = summarize(values.pipeline_complete);
    result.ndi_video_queue_depth = summarize_queue_depth(
        values.ndi_video_queue_depth);
    return result;
}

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
        << "# final_source_context_error," << csv_escape(snapshot.source_context_error) << '\n'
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
        << "\",\n    \"source_context_error\": \""
        << json_escape(snapshot.source_context_error)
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

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return std::string(encoded.begin(), encoded.end());
}

bool write_atomically(const std::string& path,
                      const std::string& content,
                      std::string& error) noexcept {
    try {
        if (path.empty()) {
            set_error(error, "Debug 报告路径不能为空");
            return false;
        }
        // 配置与 Benchmark 传入 UTF-8；所有临时文件和 W API 路径从同一原生路径派生。
        const auto target = std::filesystem::u8path(path);
        const auto parent = target.parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);

        std::filesystem::path temporary = target;
        temporary += ".tmp." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId()));
        {
            std::ofstream stream(temporary,
                                 std::ios::binary | std::ios::trunc);
            if (!stream) {
                set_error(error, "无法创建 Debug 报告临时文件: " +
                                  path_to_utf8(temporary));
                return false;
            }
            stream.write(content.data(),
                         static_cast<std::streamsize>(content.size()));
            stream.flush();
            // flush成功不代表关闭成功；显式关闭也使失败清理不再持有文件。
            stream.close();
            if (!stream) {
                std::error_code ignored;
                std::filesystem::remove(temporary, ignored);
                set_error(error, "Debug 报告临时文件写入失败: " +
                                  path_to_utf8(temporary));
                return false;
            }
        }
        const std::wstring source_name = temporary.wstring();
        const std::wstring target_name = target.wstring();
        if (!MoveFileExW(source_name.c_str(), target_name.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD code = GetLastError();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error, "Debug 报告原子发布失败，Win32Error=" +
                              std::to_string(code));
            return false;
        }
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("Debug 报告发布异常: ") +
                          exception.what());
        return false;
    } catch (...) {
        set_error(error, "Debug 报告发布时发生未知异常");
        return false;
    }
}

struct ReportCsvRollback {
    std::filesystem::path path;
    std::wstring target_name;
    std::wstring path_name;
    bool had_previous = false;
    bool owned = false;
    bool csv_published = false;
};

DWORD restore_report_csv(ReportCsvRollback& rollback) noexcept {
    if (!rollback.csv_published) return ERROR_SUCCESS;
    if (rollback.had_previous) {
        if (!MoveFileExW(rollback.path_name.c_str(),
                         rollback.target_name.c_str(),
                         MOVEFILE_REPLACE_EXISTING |
                             MOVEFILE_WRITE_THROUGH)) {
            return GetLastError();
        }
        rollback.owned = false;
    } else if (!DeleteFileW(rollback.target_name.c_str())) {
        const DWORD win32_error = GetLastError();
        if (win32_error != ERROR_FILE_NOT_FOUND &&
            win32_error != ERROR_PATH_NOT_FOUND) {
            return win32_error;
        }
    }
    rollback.csv_published = false;
    return ERROR_SUCCESS;
}

DWORD cleanup_report_csv_rollback(ReportCsvRollback& rollback) noexcept {
    if (!rollback.owned) return ERROR_SUCCESS;
    if (!DeleteFileW(rollback.path_name.c_str())) {
        const DWORD win32_error = GetLastError();
        if (win32_error != ERROR_FILE_NOT_FOUND &&
            win32_error != ERROR_PATH_NOT_FOUND) {
            return win32_error;
        }
    }
    rollback.owned = false;
    return ERROR_SUCCESS;
}

bool publish_report_pair(const std::string& csv_path,
                         const std::string& csv_content,
                         const std::string& json_path,
                         const std::string& json_content,
                         std::string& error) noexcept {
    ReportCsvRollback rollback;
    try {
        const auto csv_target = std::filesystem::u8path(csv_path);
        rollback.path = csv_target;
        rollback.path += ".rollback." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId())) + "." +
            std::to_string(static_cast<unsigned long long>(GetTickCount64()));
        rollback.target_name = csv_target.wstring();
        rollback.path_name = rollback.path.wstring();

        const DWORD csv_attributes =
            GetFileAttributesW(rollback.target_name.c_str());
        rollback.had_previous =
            csv_attributes != INVALID_FILE_ATTRIBUTES;
        if (!rollback.had_previous) {
            const DWORD probe_error = GetLastError();
            if (probe_error != ERROR_FILE_NOT_FOUND &&
                probe_error != ERROR_PATH_NOT_FOUND) {
                set_error(error,
                          "无法检查旧 Debug CSV，Win32Error=" +
                              std::to_string(probe_error));
                return false;
            }
        } else {
            if ((csv_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                set_error(error, "Debug CSV 目标不能是目录");
                return false;
            }
            if (!CopyFileW(rollback.target_name.c_str(),
                           rollback.path_name.c_str(), TRUE)) {
                const DWORD copy_error = GetLastError();
                DWORD cleanup_error = ERROR_SUCCESS;
                if (copy_error != ERROR_FILE_EXISTS &&
                    copy_error != ERROR_ALREADY_EXISTS &&
                    GetFileAttributesW(rollback.path_name.c_str()) !=
                        INVALID_FILE_ATTRIBUTES &&
                    !DeleteFileW(rollback.path_name.c_str())) {
                    cleanup_error = GetLastError();
                }
                set_error(error, cleanup_error == ERROR_SUCCESS
                    ? "无法创建 Debug CSV 同目录回滚文件，Win32Error=" +
                          std::to_string(copy_error)
                    : "Debug CSV 回滚复制与清理均失败，CopyError=" +
                          std::to_string(copy_error) + ", CleanupError=" +
                          std::to_string(cleanup_error) + ", path=" +
                          path_to_utf8(rollback.path));
                return false;
            }
            rollback.owned = true;
        }

        std::string publish_error;
        if (!write_atomically(csv_path, csv_content, publish_error)) {
            const DWORD cleanup_error =
                cleanup_report_csv_rollback(rollback);
            set_error(error, cleanup_error == ERROR_SUCCESS
                ? publish_error
                : publish_error +
                      "; Debug CSV 回滚文件清理失败，Win32Error=" +
                      std::to_string(cleanup_error) + ", path=" +
                      path_to_utf8(rollback.path));
            return false;
        }
        rollback.csv_published = true;

        if (!write_atomically(json_path, json_content, publish_error)) {
            const DWORD rollback_error = restore_report_csv(rollback);
            if (rollback_error != ERROR_SUCCESS) {
                set_error(error, publish_error +
                    "; Debug CSV 回滚失败，Win32Error=" +
                    std::to_string(rollback_error) + ", path=" +
                    path_to_utf8(rollback.path));
                return false;
            }
            set_error(error, publish_error);
            return false;
        }

        // 本实现未把两个固定路径纳入同一事务。旧 CSV 只作为同卷、拒绝覆盖的
        // 回滚所有者；补偿只覆盖单写者进程内且恢复成功的第二步发布失败，不提供
        // 并发读取隔离，也不承诺进程崩溃或断电持久性。
        rollback.csv_published = false;
        const DWORD cleanup_error = cleanup_report_csv_rollback(rollback);
        if (cleanup_error != ERROR_SUCCESS) {
            set_error(error,
                      "Debug report pair 已提交，但回滚文件清理失败，Win32Error=" +
                          std::to_string(cleanup_error) + ", path=" +
                          path_to_utf8(rollback.path));
            return false;
        }
        return true;
    } catch (...) {
        const DWORD rollback_error = restore_report_csv(rollback);
        const DWORD cleanup_error = rollback_error == ERROR_SUCCESS
            ? cleanup_report_csv_rollback(rollback)
            : ERROR_SUCCESS;
        set_error(error, rollback_error != ERROR_SUCCESS
            ? "Debug report pair 发布异常且 CSV 回滚失败，Win32Error=" +
                  std::to_string(rollback_error) + ", path=" +
                  path_to_utf8(rollback.path)
            : cleanup_error != ERROR_SUCCESS
                ? "Debug report pair 发布异常且回滚文件清理失败，Win32Error=" +
                      std::to_string(cleanup_error) + ", path=" +
                      path_to_utf8(rollback.path)
                : "Debug report pair 发布时发生未知异常");
        return false;
    }
}

} // namespace

bool debug_sample_succeeded(
        const RuntimePipelineSample& sample) noexcept {
    return runtime::detail::pipeline_sample_succeeded(sample.detection_status,
        sample.aim_status, sample.mouse_status, sample.mouse_sent);
}

DebugReport::DebugReport() {
    Log::register_module("debug", LogLevel::INFO);
}

DebugReport::~DebugReport() {
    if (active_ || aim_lock_state_active_ || aim_lock_marker_published_) {
        aim_lock_state_active_ = false;
        remove_aim_lock_marker();
    }
}

bool DebugReport::remove_aim_lock_marker() noexcept {
    if (!config_.enable_lock_marker) return true;
    try {
        if (config_.json_path.empty()) {
            aim_lock_marker_published_ = false;
            return true;
        }
        std::error_code error;
        std::filesystem::remove(
            std::filesystem::u8path(config_.json_path + kAimLockMarkerSuffix),
            error);
        if (error) {
            // 删除失败时保留 published 状态，后续 inactive 样本会有界重试；
            // 脚本侧 lease 仍会让未刷新的旧 marker 自动失效。
            aim_lock_marker_published_ = true;
            return false;
        }
        aim_lock_marker_published_ = false;
        return true;
    } catch (...) {
        aim_lock_marker_published_ = true;
        return false;
    }
}

void DebugReport::update_aim_lock_marker(
        bool aim_lock_active, std::uint64_t sequence) noexcept {
    if (!config_.enable_lock_marker) return;
    const auto now = std::chrono::steady_clock::now();
    if (!aim_lock_active) {
        const bool transition = aim_lock_state_active_;
        aim_lock_state_active_ = false;
        if (transition ||
            (aim_lock_marker_published_ &&
             (aim_lock_marker_last_write_attempt_.time_since_epoch().count() ==
                  0 ||
              now - aim_lock_marker_last_write_attempt_ >=
                  kAimLockMarkerHeartbeatInterval))) {
            aim_lock_marker_last_write_attempt_ = now;
            remove_aim_lock_marker();
        }
        return;
    }

    if (!aim_lock_state_active_) {
        aim_lock_state_active_ = true;
        ++aim_lock_activation_epoch_;
        aim_lock_marker_last_write_attempt_ = {};
    } else if (aim_lock_marker_last_write_attempt_.time_since_epoch().count() !=
                   0 &&
               now - aim_lock_marker_last_write_attempt_ <
                   kAimLockMarkerHeartbeatInterval) {
        return;
    }
    aim_lock_marker_last_write_attempt_ = now;

    try {
        // activation epoch 区分轮询间隔内发生的 false→true；heartbeat
        // 让断流后遗留文件在脚本 lease 到期后自动 fail-closed。
        std::ostringstream marker;
        marker << "{\n"
               << "  \"schema\": 2,\n"
               << "  \"session_id\": \""
               << json_escape(config_.session_id) << "\",\n"
               << "  \"gate\": \"AIM_LOCK_ACTIVE\",\n"
               << "  \"activation_epoch\": "
               << aim_lock_activation_epoch_ << ",\n"
               << "  \"sequence\": " << sequence << "\n"
               << "}\n";
        std::string ignored_error;
        aim_lock_marker_published_ = write_atomically(
            config_.json_path + kAimLockMarkerSuffix,
            marker.str(), ignored_error);
        if (!aim_lock_marker_published_) remove_aim_lock_marker();
    } catch (...) {
        remove_aim_lock_marker();
    }
}

bool DebugReport::start(const DebugReportConfig& config,
                        std::string& error) noexcept {
    try {
        if (config.csv_path.empty() || config.json_path.empty()) {
            set_error(error, "Debug 报告 CSV/JSON 路径不能为空");
            return false;
        }
        if (config.max_samples == 0 || config.max_samples > 100000) {
            set_error(error, "Debug 报告样本容量必须在 1..100000");
            return false;
        }
        if (active_ || aim_lock_state_active_ ||
            aim_lock_marker_published_) {
            aim_lock_state_active_ = false;
            remove_aim_lock_marker();
        }
        // 进入重置后任何分配失败都必须保持inactive，禁止旧聚合状态混入新会话。
        active_ = false;
        config_ = config;
        samples_.clear();
        samples_.reserve(config.max_samples);
        session_statistics_ = std::make_unique<xen::debug::detail::SessionStatistics>();
        sample_head_ = 0;
        summary_ = {};
        report_samples_dropped_ = 0;
        aim_lock_activation_epoch_ = 0;
        aim_lock_marker_last_write_attempt_ = {};
        aim_lock_state_active_ = false;
        remove_aim_lock_marker();
        last_error_.clear();
        active_ = true;
        error.clear();
        LOG_INFO("debug", "Debug 报告已开始: csv={}, json={}, capacity={}",
                 config_.csv_path, config_.json_path, config_.max_samples);
        return true;
    } catch (...) {
        remove_aim_lock_marker();
        active_ = false;
        set_error(error, "Debug 报告初始化时发生未知异常");
        return false;
    }
}

void DebugReport::ingest(
        std::span<const RuntimePipelineSample> samples) noexcept {
    if (!active_) return;
    // 聚合器无分配且不抛出；即使原始留样失败，已交付的全程计数仍完整。
    for (const auto& sample : samples) session_statistics_->observe(sample);
    std::size_t retained = 0;
    try {
        for (const auto& sample : samples) {
            update_aim_lock_marker(
                sample.aim_lock_active, sample.sequence);
            if (samples_.size() == config_.max_samples) {
                samples_[sample_head_] = sample;
                sample_head_ = (sample_head_ + 1) % samples_.size();
                ++report_samples_dropped_;
            } else {
                samples_.push_back(sample);
            }
            ++retained;
        }
    } catch (...) {
        session_statistics_->record_raw_ingest_failure(samples.size() - retained);
        // 原始留样未提交的余批单列，不冒充Runtime丢样或报告正常尾窗省略。
    }
}

bool DebugReport::finalize(const RuntimeSnapshot& final_snapshot,
                           std::string& error,
                           const DebugCoverageSummary* coverage) noexcept {
    aim_lock_state_active_ = false;
    remove_aim_lock_marker();
    if (!active_) {
        set_error(error, "Debug 报告尚未开始");
        return false;
    }
    try {
        // 汇总和序列化沿用时间序。发布失败后仍允许继续采集和重试，
        // 因而归序后立即复位，不能等发布成功才清除环索引。
        if (sample_head_ != 0) {
            std::rotate(samples_.begin(), samples_.begin() + sample_head_,
                        samples_.end());
            sample_head_ = 0;
        }
        summary_ = make_summary(
            samples_, report_samples_dropped_,
            final_snapshot.debug_samples_dropped);
        if (coverage) summary_.coverage = *coverage;
        std::ostringstream csv;
        csv << "# Xen Runtime Debug Report v20\n"
            << "# session_id," << csv_escape(config_.session_id) << '\n'
            << "# steady_clock_basis,STD_CHRONO_STEADY_CLOCK_SESSION_LOCAL\n"
            << "# model_path," << csv_escape(config_.model_path) << '\n'
            << "# provider," << csv_escape(config_.provider) << '\n'
            << "# capture_backend," << csv_escape(config_.capture_backend)
            << '\n'
            << "# mouse_backend," << csv_escape(config_.mouse_backend)
            << '\n'
            << "# performance_probes_enabled,"
            << bool_name(config_.performance_probes_enabled) << '\n'
            << "# sample_count," << summary_.sample_count << '\n'
            << "# successful_samples," << summary_.successful_samples << '\n'
            << "# failed_samples," << summary_.failed_samples << '\n'
            << "# report_samples_dropped," <<
                summary_.report_samples_dropped << '\n'
            << "# runtime_samples_dropped," <<
                summary_.runtime_samples_dropped << '\n';
        if (config_.aim_config) {
            csv << "# aim_config," << csv_escape(aim_config_json(*config_.aim_config)) << '\n';
        }
        if (config_.auto_stop_config) {
            csv << "# auto_stop," << csv_escape(auto_stop_metadata_json(
                *config_.auto_stop_config, final_snapshot.auto_stop)) << '\n';
        }
        if (config_.recoil_config) csv << "# recoil," << csv_escape(recoil_metadata_json(*config_.recoil_config, final_snapshot)) << '\n';
        if (config_.trigger_config) {
            csv << "# trigger," << csv_escape(trigger_metadata_json(*config_.trigger_config, final_snapshot)) << '\n';
        }
        csv << "# session_aggregate_schema,1\n"
            << "# session_aggregate_scope,all_ingested_samples\n"
            << "# session_aggregate_detail,json_session_aggregate_and_minute_trend\n";
        append_csv_snapshot(csv, final_snapshot);
        append_csv_coverage(csv, summary_.coverage);
        append_csv_timing(csv, "capture", summary_.capture);
        append_csv_timing(csv, "queue", summary_.queue);
        append_csv_timing(csv, "preprocess", summary_.preprocess);
        append_csv_timing(csv, "inference", summary_.inference);
        append_csv_timing(csv, "h2d", summary_.h2d);
        append_csv_timing(
            csv, "d3d11_to_cuda", summary_.d3d11_to_cuda);
        append_csv_timing(
            csv, "d3d11_to_directml", summary_.d3d11_to_directml);
        append_csv_timing(
            csv, "gpu_preprocess", summary_.gpu_preprocess);
        append_csv_timing(csv, "execution", summary_.execution);
        append_csv_timing(csv, "d2h", summary_.d2h);
        append_csv_timing(csv, "postprocess", summary_.postprocess);
        append_csv_timing(csv, "aim", summary_.aim);
        append_csv_timing(csv, "background_motion", summary_.background_motion);
        append_csv_timing(csv, "mouse", summary_.mouse);
        append_csv_timing(csv, "total", summary_.total);
        append_csv_timing(
            csv, "source_to_capture", summary_.source_to_capture);
        append_csv_timing(
            csv, "source_to_control", summary_.source_to_control);
        append_csv_timing(
            csv, "source_clock_uncertainty",
            summary_.source_clock_uncertainty);
        append_csv_timing(
            csv, "source_clock_round_trip",
            summary_.source_clock_round_trip);
        append_csv_timing(
            csv, "source_clock_mapping_age",
            summary_.source_clock_mapping_age);
        append_csv_timing(
            csv, "capture_to_control", summary_.capture_to_control);
        append_csv_timing(
            csv, "control_to_mouse_backend_completion",
            summary_.control_to_mouse_backend_completion);
        append_csv_timing(
            csv, "capture_to_mouse_backend_completion",
            summary_.capture_to_mouse_backend_completion);
        append_csv_timing(
            csv, "source_to_mouse_backend_completion",
            summary_.source_to_mouse_backend_completion);
        append_csv_timing(
            csv, "control_to_mouse_protocol_ack",
            summary_.control_to_mouse_protocol_ack);
        append_csv_timing(
            csv, "capture_to_mouse_protocol_ack",
            summary_.capture_to_mouse_protocol_ack);
        append_csv_timing(
            csv, "source_to_mouse_protocol_ack",
            summary_.source_to_mouse_protocol_ack);
        append_csv_timing(
            csv, "control_to_mouse_physical_effect",
            summary_.control_to_mouse_physical_effect);
        append_csv_timing(
            csv, "capture_to_mouse_physical_effect",
            summary_.capture_to_mouse_physical_effect);
        append_csv_timing(
            csv, "source_to_mouse_physical_effect",
            summary_.source_to_mouse_physical_effect);
        append_csv_timing(
            csv, "ndi_receive_call", summary_.ndi_receive_call);
        append_csv_timing(csv, "ndi_metadata", summary_.ndi_metadata);
        append_csv_timing(csv, "ndi_geometry", summary_.ndi_geometry);
        append_csv_timing(
            csv, "ndi_pool_acquire", summary_.ndi_pool_acquire);
        append_csv_timing(
            csv, "ndi_color_convert", summary_.ndi_color_convert);
        append_csv_timing(
            csv, "ndi_performance_query", summary_.ndi_performance_query);
        append_csv_timing(
            csv, "ndi_queue_query", summary_.ndi_queue_query);
        append_csv_timing(
            csv, "ndi_pool_publish", summary_.ndi_pool_publish);
        append_csv_timing(
            csv, "runtime_capture_grab", summary_.runtime_capture_grab);
        append_csv_timing(
            csv, "runtime_queue_publish", summary_.runtime_queue_publish);
        append_csv_timing(
            csv, "runtime_handoff", summary_.runtime_handoff);
        append_csv_timing(csv, "preview", summary_.preview);
        append_csv_timing(csv, "snapshot", summary_.snapshot);
        append_csv_timing(
            csv, "snapshot_lock_wait", summary_.snapshot_lock_wait);
        append_csv_timing(csv, "debug_ring", summary_.debug_ring);
        append_csv_timing(
            csv, "profile_window", summary_.profile_window);
        append_csv_timing(csv, "service_tail", summary_.service_tail);
        append_csv_timing(
            csv, "pipeline_service", summary_.pipeline_service);
        append_csv_timing(
            csv, "pipeline_complete", summary_.pipeline_complete);
        append_csv_queue_depth(csv, summary_.ndi_video_queue_depth);
        csv << "sequence,capture_ms,queue_ms,preprocess_ms,inference_ms,"
               "h2d_ms,d3d11_to_cuda_ms,d3d11_to_directml_ms,"
               "gpu_preprocess_ms,execution_ms,d2h_ms,"
               "postprocess_ms,aim_ms,mouse_ms,"
               "total_ms,control_timing_valid,"
               "mouse_backend_completion_timing_valid,"
               "mouse_protocol_ack_timing_valid,"
               "mouse_physical_effect_timing_valid,capture_to_control_ms,"
               "control_to_mouse_backend_completion_ms,"
               "capture_to_mouse_backend_completion_ms,"
               "source_to_mouse_backend_completion_ms,"
               "control_to_mouse_protocol_ack_ms,"
               "capture_to_mouse_protocol_ack_ms,source_to_mouse_protocol_ack_ms,"
               "control_to_mouse_physical_effect_ms,"
               "capture_to_mouse_physical_effect_ms,"
               "source_to_mouse_physical_effect_ms,detection_status,aim_status,"
               "mouse_status,mouse_sent,aim_lock_active,"
               "aim_has_target,aim_has_command,aim_track_id,aim_track_state,"
               "aim_track_predicted,aim_lead_active,"
               "aim_delay_compensation_active,"
               "aim_base_point_inside_box,aim_prediction_point_outside_box,"
               "aim_command_toward_target,aim_control_center_x,"
               "aim_control_center_y,aim_acquisition_range_radius,"
               "aim_active_range_radius,aim_range_locked,"
               "aim_range_allows_control,aim_box_x1,aim_box_y1,aim_box_x2,"
               "aim_box_y2,aim_matched_observation_valid,"
               "aim_matched_observation_x1,aim_matched_observation_y1,"
               "aim_matched_observation_x2,aim_matched_observation_y2,"
               "aim_matched_observation_head_only,"
               "aim_matched_observation_aim_from_head,"
               "aim_landmark_status,aim_landmark_semantic_kind,"
               "aim_landmark_sequence,aim_landmark_track_id,"
               "aim_landmark_candidate_count,aim_landmark_valid,"
               "aim_landmark_fresh,aim_landmark_occluded,"
               "aim_landmark_control_eligible,aim_landmark_x,aim_landmark_y,"
               "aim_landmark_x1,aim_landmark_y1,aim_landmark_x2,"
               "aim_landmark_y2,aim_landmark_confidence,"
               "aim_landmark_class_id,aim_base_x,aim_base_y,"
               "aim_delay_compensated_x,aim_delay_compensated_y,"
               "aim_prediction_x,aim_prediction_y,"
               "aim_final_x,aim_final_y,"
               "aim_velocity_x,aim_velocity_y,aim_lead_x,aim_lead_y,"
               "aim_delay_compensation_x,aim_delay_compensation_y,"
               "aim_delay_compensation_ms_x,aim_delay_compensation_ms_y,"
                "aim_delay_compensation_ms,aim_observation_age_ms,"
                "aim_command_dx_counts,"
                "aim_command_dy_counts,"
                "aim_control_evaluated,aim_controller_dt_ms,"
                "aim_proportional_x_counts,"
                "aim_execution_proportional_x_counts,"
                "aim_residual_role_x,"
                "aim_residual_background_role_x,"
                "aim_execution_world_preview_x_counts,"
                "aim_execution_unseen_command_x_counts,"
                "aim_feedforward_x_counts,"
                "aim_desired_before_reverse_x_counts,aim_desired_x_counts,"
                "aim_filtered_x_counts,aim_shaped_x_counts,"
                "aim_residual_before_quantization_x_counts,"
                "aim_delayed_command_x_counts,aim_pending_net_x_counts,"
                "aim_pending_absolute_x_counts,"
                "aim_modelled_response_x_counts,"
                "aim_observer_phase_command_x_counts,"
                "aim_observer_consistency_weight_x,"
                "aim_pending_positive_x,"
                "aim_pending_negative_x,aim_reverse_output_direction_x,"
                "aim_reverse_candidate_x,"
                "aim_reverse_previous_direction_pending_x,"
                "aim_reverse_partial_semantics_transition_x,"
                "aim_reverse_deformation_active_x,"
                "aim_reverse_evidence_ratio_seconds_x,"
                "aim_reverse_position_ratio_seconds_x,"
                "aim_reverse_position_peak_error_x,"
                "aim_reverse_translation_seconds_x,"
                "aim_reverse_translation_raw_left_x_roi_pixels,"
                "aim_reverse_translation_raw_right_x_roi_pixels,"
                "aim_reverse_translation_raw_common_x_roi_pixels,"
                "aim_reverse_translation_control_evidence_x,"
                "aim_reverse_translation_gap_seconds_x,"
                "aim_reverse_translation_fresh_evidence_x,"
                "aim_reverse_translation_reset_reason_x,"
                "aim_reverse_deformation_seconds_x,"
                "aim_reverse_required_evidence_ratio_seconds_x,"
                "aim_reverse_required_position_ratio_seconds_x,"
                "aim_reverse_probe_direction_x,aim_reverse_probe_age_ms_x,"
                "aim_reverse_evidence_ready_x,"
                "aim_reverse_translation_ready_x,"
                "aim_reverse_position_ready_x,"
                "aim_reverse_position_improvement_reset_x,"
                "aim_reverse_gate_blocked_x,"
                "aim_reverse_probe_active_x,aim_reverse_probe_limited_x,"
                "aim_pending_inventory_hold_blocked_x,aim_deadzone_quiet,"
                "aim_shaper_direction_reset_x,"
                "aim_post_alignment_sign_change_blocked_x,"
                "aim_post_alignment_growth_limited_x,"
                "aim_closing_response_tapered_x,"
                "aim_integer_direction_blocked_x,"
                "aim_command_sign_change_blocked_x,"
                "aim_quantization_zero_x,"
                "person_detection_count,head_detection_count,"
               "max_person_confidence,max_head_confidence,"
               "detection_count_by_class,max_confidence_by_class,detections,"
               "explicit_device_copy,gpu_preprocess,d3d11_cuda_interop,"
               "d3d11_directml_interop,"
               "input_upload_bytes,input_device_copy_bytes,"
               "encoded_width,"
               "encoded_height,source_width,source_height,roi_x,roi_y,"
               "roi_width,roi_height,source_pixels_per_pixel_x,"
               "source_pixels_per_pixel_y,success,performance_probes,"
               "ndi_probe_valid,runtime_handoff_valid,"
               "ndi_receive_call_ms,ndi_metadata_ms,ndi_geometry_ms,"
               "ndi_pool_acquire_ms,ndi_color_convert_ms,"
               "ndi_performance_query_sampled,ndi_performance_query_ms,"
               "ndi_queue_depth_sampled,ndi_queue_query_ms,"
               "ndi_queued_video_frames,ndi_queued_audio_frames,"
               "ndi_queued_metadata_frames,ndi_pool_publish_ms,"
               "runtime_capture_grab_ms,runtime_queue_publish_ms,"
               "preview_attempted,preview_published,preview_ms,"
               "snapshot_ms,snapshot_lock_wait_ms,debug_ring_ms,"
               "profile_window_ms,service_tail_ms,pipeline_service_ms,"
               "pipeline_complete_ms,source_dropped_frames,"
               "transport_dropped_frames,transport_invalid_packets,"
               "runtime_overwritten_frames,source_time_basis,"
               "source_clock_status,source_timing_valid,"
               "source_to_capture_ms,source_to_control_ms,"
               "source_clock_uncertainty_ms,source_clock_round_trip_ms,"
               "source_clock_rate,source_clock_mapping_age_ms,"
               "source_clock_sample_count,source_clock_session_id,"
               "source_sequence,source_sequence_valid,"
               "source_timecode,source_timecode_valid,"
               "source_timestamp,source_timestamp_valid,"
               "source_time_steady_ns,source_time_steady_ns_valid,"
               "capture_steady_ns,capture_steady_ns_valid,"
               "aim_observation_steady_ns,aim_observation_steady_ns_valid,"
               "control_steady_ns,control_steady_ns_valid,"
               "aim_observation_epoch,aim_background_motion_status_x,"
               "aim_background_previous_sequence,aim_background_sequence,"
               "aim_background_previous_captured_at_ns,"
               "aim_background_captured_at_ns,aim_background_observation_epoch,"
               "aim_background_dx_roi_pixels,aim_background_min_response,"
               "aim_background_disagreement_roi_pixels,"
               "aim_background_usable_patch_count,aim_background_motion_use_x,"
               "aim_observer_camera_motion_x_source_pixels,"
               "aim_observer_target_velocity_x_counts_per_second,"
               "aim_history_adjusted_x_counts,aim_filtered_integral_x_counts,"
               "aim_pre_eligibility_filtered_x_counts,"
               "aim_target_motion_maintenance_x_counts,"
               "aim_error_derivative_x_source_pixels_per_second,"
               "aim_filter_reset_x,aim_opening_weight_x,"
               "background_motion_ms,aim_input_motion_recorded,aim_recoil_y_owned,"
               "aim_external_motion_enabled,aim_external_motion_complete,"
               "aim_external_motion_revision,aim_external_motion_covered_from_ns,"
               "aim_external_motion_covered_until_ns,aim_external_motion_source_event_count,"
               "aim_external_motion_source_first_event_id,aim_external_motion_event_count,"
               "aim_external_motion_events_truncated,aim_external_motion_events\n";
        csv << std::setprecision(9);
        for (const auto& sample : samples_) {
            csv << sample.sequence << ',' << sample.profile.capture_ms << ','
                << sample.profile.queue_ms << ','
                << sample.profile.detector.preprocess_ms << ','
                << sample.profile.detector.inference_ms << ','
                << sample.profile.detector.h2d_ms << ','
                << sample.profile.detector.d3d11_to_cuda_ms << ','
                << sample.profile.detector.d3d11_to_directml_ms << ','
                << sample.profile.detector.gpu_preprocess_ms << ','
                << sample.profile.detector.execution_ms << ','
                << sample.profile.detector.d2h_ms << ','
                << sample.profile.detector.postprocess_ms << ','
                << sample.profile.aim.total_ms << ','
                << sample.profile.mouse_ms << ','
                << sample.profile.total_ms << ','
                << bool_name(sample.profile.control_timing_valid) << ','
                << bool_name(sample.profile
                    .mouse_backend_completion_timing_valid) << ','
                << bool_name(
                    sample.profile.mouse_protocol_ack_timing_valid) << ','
                << bool_name(
                    sample.profile.mouse_physical_effect_timing_valid) << ','
                << sample.profile.capture_to_control_ms << ','
                << sample.profile.control_to_mouse_backend_completion_ms << ','
                << sample.profile.capture_to_mouse_backend_completion_ms << ','
                << sample.profile.source_to_mouse_backend_completion_ms << ','
                << sample.profile.control_to_mouse_protocol_ack_ms << ','
                << sample.profile.capture_to_mouse_protocol_ack_ms << ','
                << sample.profile.source_to_mouse_protocol_ack_ms << ','
                << sample.profile.control_to_mouse_physical_effect_ms << ','
                << sample.profile.capture_to_mouse_physical_effect_ms << ','
                << sample.profile.source_to_mouse_physical_effect_ms << ','
                << DetectionStatusName(sample.detection_status) << ','
                << AimStatusName(sample.aim_status) << ','
                << MouseStatusName(sample.mouse_status) << ','
                << bool_name(sample.mouse_sent) << ','
                << bool_name(sample.aim_lock_active) << ','
                << bool_name(sample.aim_has_target) << ','
                << bool_name(sample.aim_has_command) << ','
                << sample.aim_target.track_id << ','
                << track_state_name(sample.aim_target.state) << ','
                << bool_name(sample.aim_target.predicted) << ','
                << bool_name(sample.aim_target.lead_active) << ','
                << bool_name(
                    sample.aim_target.delay_compensation_active) << ','
                << bool_name(sample.aim_base_point_inside_box) << ','
                << bool_name(sample.aim_prediction_point_outside_box) << ','
                << bool_name(sample.aim_command_toward_target) << ','
                << sample.aim_control_center_x << ','
                << sample.aim_control_center_y << ','
                << sample.aim_acquisition_range_radius << ','
                << sample.aim_active_range_radius << ','
                << bool_name(sample.aim_range_locked) << ','
                << bool_name(sample.aim_range_allows_control) << ','
                << sample.aim_target.x1 << ','
                << sample.aim_target.y1 << ','
                << sample.aim_target.x2 << ','
                << sample.aim_target.y2 << ','
                << bool_name(sample.aim_target.matched_observation_valid) << ','
                << sample.aim_target.matched_observation_x1 << ','
                << sample.aim_target.matched_observation_y1 << ','
                << sample.aim_target.matched_observation_x2 << ','
                << sample.aim_target.matched_observation_y2 << ','
                << bool_name(
                    sample.aim_target.matched_observation_head_only) << ','
                << bool_name(
                    sample.aim_target.matched_observation_aim_from_head) << ','
                << aim_landmark::status_name(sample.aim_landmark.status) << ','
                << aim_landmark::semantic_kind_name(
                    sample.aim_landmark.semantic_kind) << ','
                << sample.aim_landmark.sequence << ','
                << sample.aim_landmark.track_id << ','
                << sample.aim_landmark.candidate_count << ','
                << bool_name(sample.aim_landmark.valid) << ','
                << bool_name(sample.aim_landmark.fresh) << ','
                << bool_name(sample.aim_landmark.occluded) << ','
                << bool_name(sample.aim_landmark.control_eligible) << ','
                << sample.aim_landmark.x << ','
                << sample.aim_landmark.y << ','
                << sample.aim_landmark.x1 << ','
                << sample.aim_landmark.y1 << ','
                << sample.aim_landmark.x2 << ','
                << sample.aim_landmark.y2 << ','
                << sample.aim_landmark.confidence << ','
                << sample.aim_landmark.class_id << ','
                << sample.aim_target.base_aim_x << ','
                << sample.aim_target.base_aim_y << ','
                << sample.aim_target.delay_compensated_aim_x << ','
                << sample.aim_target.delay_compensated_aim_y << ','
                << sample.aim_target.prediction_aim_x << ','
                << sample.aim_target.prediction_aim_y << ','
                << sample.aim_target.aim_x << ','
                << sample.aim_target.aim_y << ','
                << sample.aim_target.velocity_x << ','
                << sample.aim_target.velocity_y << ','
                << sample.aim_target.lead_x << ','
                << sample.aim_target.lead_y << ','
                << sample.aim_target.delay_compensation_x << ','
                << sample.aim_target.delay_compensation_y << ','
                << sample.aim_target.delay_compensation_ms_x << ','
                << sample.aim_target.delay_compensation_ms_y << ','
                << sample.aim_target.delay_compensation_ms << ','
                << sample.aim_target.observation_age_ms << ','
                << sample.aim_command.dx_counts << ','
                << sample.aim_command.dy_counts << ','
                << bool_name(sample.aim_control.evaluated) << ','
                << sample.aim_control.controller_dt_ms << ','
                << sample.aim_control.proportional_x_counts << ','
                << sample.aim_control.execution_proportional_x_counts << ','
                << bool_name(sample.aim_control.residual_role_x) << ','
                << bool_name(sample.aim_control.residual_background_role_x) << ','
                << std::setprecision(17)
                << sample.aim_control.execution_world_preview_x_counts << ','
                << sample.aim_control.execution_unseen_command_x_counts << ','
                << std::setprecision(9)
                << sample.aim_control.feedforward_x_counts << ','
                << sample.aim_control.desired_before_reverse_x_counts << ','
                << sample.aim_control.desired_x_counts << ','
                << sample.aim_control.filtered_x_counts << ','
                << sample.aim_control.shaped_x_counts << ','
                << sample.aim_control.residual_before_quantization_x_counts
                << ','
                << sample.aim_control.delayed_command_x_counts << ','
                << sample.aim_control.pending_net_x_counts << ','
                << sample.aim_control.pending_absolute_x_counts << ','
                << sample.aim_control.modelled_response_x_counts << ','
                << sample.aim_control.observer_phase_command_x_counts << ','
                << sample.aim_control.observer_consistency_weight_x << ','
                << bool_name(sample.aim_control.pending_positive_x) << ','
                << bool_name(sample.aim_control.pending_negative_x) << ','
                << sample.aim_control.reverse_output_direction_x << ','
                << bool_name(sample.aim_control.reverse_candidate_x) << ','
                << bool_name(
                    sample.aim_control.reverse_previous_direction_pending_x)
                << ','
                << bool_name(
                    sample.aim_control.reverse_partial_semantics_transition_x)
                << ','
                << bool_name(
                    sample.aim_control.reverse_deformation_active_x) << ','
                << sample.aim_control.reverse_evidence_ratio_seconds_x << ','
                << sample.aim_control.reverse_position_ratio_seconds_x << ','
                << sample.aim_control.reverse_position_peak_error_x << ','
                << sample.aim_control.reverse_translation_seconds_x << ','
                << sample.aim_control
                    .reverse_translation_raw_left_x_roi_pixels << ','
                << sample.aim_control
                    .reverse_translation_raw_right_x_roi_pixels << ','
                << sample.aim_control
                    .reverse_translation_raw_common_x_roi_pixels << ','
                << sample.aim_control
                    .reverse_translation_control_evidence_x << ','
                << sample.aim_control.reverse_translation_gap_seconds_x << ','
                << bool_name(sample.aim_control
                    .reverse_translation_fresh_evidence_x) << ','
                << AimReverseTranslationResetReasonName(
                    sample.aim_control.reverse_translation_reset_reason_x)
                << ','
                << sample.aim_control.reverse_deformation_seconds_x << ','
                << sample.aim_control
                    .reverse_required_evidence_ratio_seconds_x << ','
                << sample.aim_control
                    .reverse_required_position_ratio_seconds_x << ','
                << sample.aim_control.reverse_probe_direction_x << ','
                << sample.aim_control.reverse_probe_age_ms_x << ','
                << bool_name(sample.aim_control.reverse_evidence_ready_x) << ','
                << bool_name(sample.aim_control.reverse_translation_ready_x)
                << ','
                << bool_name(sample.aim_control.reverse_position_ready_x) << ','
                << bool_name(sample.aim_control
                    .reverse_position_improvement_reset_x) << ','
                << bool_name(sample.aim_control.reverse_gate_blocked_x) << ','
                << bool_name(sample.aim_control.reverse_probe_active_x) << ','
                << bool_name(sample.aim_control.reverse_probe_limited_x) << ','
                << bool_name(
                    sample.aim_control.pending_inventory_hold_blocked_x) << ','
                << bool_name(sample.aim_control.deadzone_quiet) << ','
                << bool_name(sample.aim_control.shaper_direction_reset_x) << ','
                << bool_name(
                    sample.aim_control.post_alignment_sign_change_blocked_x)
                << ','
                << bool_name(
                    sample.aim_control.post_alignment_growth_limited_x) << ','
                << bool_name(sample.aim_control.closing_response_tapered_x)
                << ','
                << bool_name(sample.aim_control.integer_direction_blocked_x)
                << ','
                << bool_name(
                    sample.aim_control.command_sign_change_blocked_x) << ','
                << bool_name(sample.aim_control.quantization_zero_x) << ','
                << sample.person_detection_count << ','
                << sample.head_detection_count << ','
                << sample.max_person_confidence << ','
                << sample.max_head_confidence << ",\"";
            for (std::size_t index = 0;
                 index < sample.detection_count_by_class.size(); ++index) {
                if (index != 0) csv << ';';
                csv << sample.detection_count_by_class[index];
            }
            csv << "\",\"";
            for (std::size_t index = 0;
                 index < sample.max_confidence_by_class.size(); ++index) {
                if (index != 0) csv << ';';
                csv << sample.max_confidence_by_class[index];
            }
            csv << "\",\"";
            for (std::size_t index = 0; index < sample.detection_sample_count; ++index) {
                if (index != 0) csv << ';';
                const RuntimeDetectionSample& detection =
                    sample.detection_samples[index];
                csv << detection.class_id << ':' << detection.confidence << ':'
                    << detection.x1 << ':' << detection.y1 << ':'
                    << detection.x2 << ':' << detection.y2;
            }
            csv << "\"," << bool_name(
                    sample.profile.detector.explicit_device_copy) << ','
                << bool_name(sample.profile.detector.gpu_preprocess) << ','
                << bool_name(
                    sample.profile.detector.d3d11_cuda_interop) << ','
                << bool_name(
                    sample.profile.detector.d3d11_directml_interop) << ','
                << sample.profile.detector.input_upload_bytes << ','
                << sample.profile.detector.input_device_copy_bytes << ','
                << sample.geometry.encoded_width << ','
                << sample.geometry.encoded_height << ','
                << sample.geometry.source_width << ','
                << sample.geometry.source_height << ','
                << sample.geometry.roi_x << ','
                << sample.geometry.roi_y << ','
                << sample.geometry.roi_width << ','
                << sample.geometry.roi_height << ','
                << sample.geometry.source_pixels_per_pixel_x << ','
                << sample.geometry.source_pixels_per_pixel_y << ','
                << bool_name(debug_sample_succeeded(sample)) << ','
                << bool_name(sample.service.valid) << ','
                << bool_name(sample.capture_stages.ndi_valid) << ','
                << bool_name(
                    sample.capture_stages.runtime_handoff_valid) << ','
                << sample.capture_stages.receive_call_ms << ','
                << sample.capture_stages.metadata_ms << ','
                << sample.capture_stages.geometry_ms << ','
                << sample.capture_stages.pool_acquire_ms << ','
                << sample.capture_stages.color_convert_ms << ','
                << bool_name(
                    sample.capture_stages.performance_query_sampled) << ','
                << sample.capture_stages.performance_query_ms << ','
                << bool_name(
                    sample.capture_stages.queue_depth_sampled) << ','
                << sample.capture_stages.queue_query_ms << ','
                << sample.capture_stages.queued_video_frames << ','
                << sample.capture_stages.queued_audio_frames << ','
                << sample.capture_stages.queued_metadata_frames << ','
                << sample.capture_stages.pool_publish_ms << ','
                << sample.capture_stages.runtime_capture_grab_ms << ','
                << sample.capture_stages.runtime_queue_publish_ms << ','
                << bool_name(sample.service.preview_attempted) << ','
                << bool_name(sample.service.preview_published) << ','
                << sample.service.preview_ms << ','
                << sample.service.snapshot_ms << ','
                << sample.service.snapshot_lock_wait_ms << ','
                << sample.service.debug_ring_ms << ','
                << sample.service.profile_window_ms << ','
                << sample.service.service_tail_ms << ','
                << sample.service.pipeline_service_ms << ','
                << sample.service.pipeline_complete_ms << ','
                << sample.source_dropped_frames << ','
                << sample.transport_dropped_frames << ','
                << sample.transport_invalid_packets << ','
                << sample.runtime_overwritten_frames << ','
                << SourceTimeBasisName(sample.profile.source_time_basis) << ','
                << SourceClockStatusName(
                    sample.profile.source_clock_status) << ','
                << bool_name(sample.profile.source_timing_valid) << ','
                << sample.profile.source_to_capture_ms << ','
                << sample.profile.source_to_control_ms << ','
                << sample.profile.source_clock_uncertainty_ms << ','
                << sample.profile.source_clock_round_trip_ms << ','
                << sample.profile.source_clock_rate << ','
                << sample.profile.source_clock_mapping_age_ms << ','
                << sample.profile.source_clock_sample_count << ','
                << sample.profile.source_clock_session_id << ','
                << sample.frame_timing.source_sequence << ','
                << bool_name(sample.frame_timing.source_sequence_valid) << ','
                << sample.frame_timing.source_timecode << ','
                << bool_name(sample.frame_timing.source_timecode_valid) << ','
                << sample.frame_timing.source_timestamp << ','
                << bool_name(sample.frame_timing.source_timestamp_valid) << ','
                << sample.frame_timing.source_steady_ns << ','
                << bool_name(sample.frame_timing.source_steady_valid) << ','
                << sample.frame_timing.capture_steady_ns << ','
                << bool_name(sample.frame_timing.capture_steady_valid) << ','
                << sample.frame_timing.observation_steady_ns << ','
                << bool_name(sample.frame_timing.observation_steady_valid) << ','
                << sample.frame_timing.control_steady_ns << ','
                << bool_name(sample.frame_timing.control_steady_valid) << ','
                << sample.aim_observation_epoch << ','
                << AimBackgroundMotionStatusName(sample.background_motion_x.status) << ','
                << sample.background_motion_x.previous_sequence << ','
                << sample.background_motion_x.sequence << ','
                << std::chrono::duration_cast<std::chrono::nanoseconds>(
                       sample.background_motion_x.previous_captured_at.time_since_epoch()).count() << ','
                << std::chrono::duration_cast<std::chrono::nanoseconds>(
                       sample.background_motion_x.captured_at.time_since_epoch()).count() << ','
                << sample.background_motion_x.observation_epoch << ','
                << sample.background_motion_x.dx_roi_pixels << ','
                << sample.background_motion_x.min_response << ','
                << sample.background_motion_x.disagreement_roi_pixels << ','
                << sample.background_motion_x.usable_patch_count << ','
                << AimBackgroundMotionUseName(sample.aim_control.background_motion_use_x) << ','
                << sample.aim_control.observer_camera_motion_x_source_pixels << ','
                << sample.aim_control.observer_target_velocity_x_counts_per_second << ','
                << sample.aim_control.history_adjusted_x_counts << ','
                << sample.aim_control.filtered_integral_x_counts << ','
                << sample.aim_control.pre_eligibility_filtered_x_counts << ','
                << sample.aim_control.target_motion_maintenance_x_counts << ','
                << sample.aim_control.error_derivative_x_source_pixels_per_second << ','
                << (sample.aim_control.filter_reset_x ? "true" : "false") << ','
                << sample.aim_control.opening_weight_x << ','
                << sample.profile.background_motion_ms << ','
                << bool_name(sample.aim_motion.recorded) << ','
                << bool_name(sample.aim_motion.recoil_y_owned) << ','
                << bool_name(sample.aim_motion.external_enabled) << ','
                << bool_name(sample.aim_motion.external_complete) << ','
                << sample.aim_motion.external_revision << ','
                << sample.aim_motion.covered_from_ns << ','
                << sample.aim_motion.covered_until_ns << ','
                << sample.aim_motion.source_event_count << ','
                << sample.aim_motion.source_first_event_id << ','
                << sample.aim_motion.event_count << ','
                << bool_name(sample.aim_motion.events_truncated) << ','
                << csv_escape(aim_external_motion_events_json(sample.aim_motion)) << '\n';
        }

        std::ostringstream json;
        json << std::setprecision(9)
             << "{\n  \"schema\": 20,\n"
             << "  \"steady_clock_basis\": \"STD_CHRONO_STEADY_CLOCK_SESSION_LOCAL\",\n"
             << "  \"session_id\": \"" << json_escape(config_.session_id)
             << "\",\n  \"model_path\": \""
             << json_escape(config_.model_path) << "\",\n"
             << "  \"provider\": \"" << json_escape(config_.provider)
             << "\",\n  \"capture_backend\": \""
             << json_escape(config_.capture_backend)
             << "\",\n  \"mouse_backend\": \""
             << json_escape(config_.mouse_backend) << "\",\n"
             << "  \"performance_probes_enabled\": "
             << bool_name(config_.performance_probes_enabled) << ",\n"
             << "  \"sample_count\": " << summary_.sample_count << ",\n"
             << "  \"successful_samples\": "
             << summary_.successful_samples << ",\n"
             << "  \"failed_samples\": " << summary_.failed_samples << ",\n"
             << "  \"report_samples_dropped\": "
             << summary_.report_samples_dropped << ",\n"
             << "  \"runtime_samples_dropped\": "
             << summary_.runtime_samples_dropped << ",\n";
        if (config_.aim_config) {
            json << "  \"aim_config\": " << aim_config_json(*config_.aim_config) << ",\n";
        }
        if (config_.auto_stop_config) {
            json << "  \"auto_stop\": " << auto_stop_metadata_json(
                *config_.auto_stop_config, final_snapshot.auto_stop) << ",\n";
        }
        json << "  \"auto_stop_execution\": " << auto_stop_execution_json(final_snapshot) << ",\n";
        if (config_.recoil_config) json << "  \"recoil\": " << recoil_metadata_json(*config_.recoil_config, final_snapshot) << ",\n";
        if (config_.trigger_config) {
            json << "  \"trigger\": " << trigger_metadata_json(*config_.trigger_config, final_snapshot) << ",\n";
        }
        session_statistics_->write_json(json, final_snapshot);
        append_json_coverage(json, summary_.coverage);
        append_json_queue_depth(json, summary_.ndi_video_queue_depth);
        append_json_snapshot(json, final_snapshot);
        json << "  \"timing\": {\n";
        append_json_timing(json, "capture", summary_.capture, false);
        append_json_timing(json, "queue", summary_.queue, false);
        append_json_timing(json, "preprocess", summary_.preprocess, false);
        append_json_timing(json, "inference", summary_.inference, false);
        append_json_timing(json, "h2d", summary_.h2d, false);
        append_json_timing(
            json, "d3d11_to_cuda", summary_.d3d11_to_cuda, false);
        append_json_timing(
            json, "d3d11_to_directml",
            summary_.d3d11_to_directml, false);
        append_json_timing(
            json, "gpu_preprocess", summary_.gpu_preprocess, false);
        append_json_timing(json, "execution", summary_.execution, false);
        append_json_timing(json, "d2h", summary_.d2h, false);
        append_json_timing(json, "postprocess", summary_.postprocess, false);
        append_json_timing(json, "aim", summary_.aim, false);
        append_json_timing(json, "background_motion", summary_.background_motion, false);
        append_json_timing(json, "mouse", summary_.mouse, false);
        append_json_timing(json, "total", summary_.total, false);
        append_json_timing(
            json, "source_to_capture", summary_.source_to_capture, false);
        append_json_timing(
            json, "source_to_control", summary_.source_to_control, false);
        append_json_timing(
            json, "source_clock_uncertainty",
            summary_.source_clock_uncertainty, false);
        append_json_timing(
            json, "source_clock_round_trip",
            summary_.source_clock_round_trip, false);
        append_json_timing(
            json, "source_clock_mapping_age",
            summary_.source_clock_mapping_age, false);
        append_json_timing(
            json, "capture_to_control", summary_.capture_to_control,
            false);
        append_json_timing(
            json, "control_to_mouse_backend_completion",
            summary_.control_to_mouse_backend_completion, false);
        append_json_timing(
            json, "capture_to_mouse_backend_completion",
            summary_.capture_to_mouse_backend_completion, false);
        append_json_timing(
            json, "source_to_mouse_backend_completion",
            summary_.source_to_mouse_backend_completion, false);
        append_json_timing(
            json, "control_to_mouse_protocol_ack",
            summary_.control_to_mouse_protocol_ack, false);
        append_json_timing(
            json, "capture_to_mouse_protocol_ack",
            summary_.capture_to_mouse_protocol_ack, false);
        append_json_timing(
            json, "source_to_mouse_protocol_ack",
            summary_.source_to_mouse_protocol_ack, false);
        append_json_timing(
            json, "control_to_mouse_physical_effect",
            summary_.control_to_mouse_physical_effect, false);
        append_json_timing(
            json, "capture_to_mouse_physical_effect",
            summary_.capture_to_mouse_physical_effect, false);
        append_json_timing(
            json, "source_to_mouse_physical_effect",
            summary_.source_to_mouse_physical_effect, false);
        append_json_timing(
            json, "ndi_receive_call", summary_.ndi_receive_call, false);
        append_json_timing(
            json, "ndi_metadata", summary_.ndi_metadata, false);
        append_json_timing(
            json, "ndi_geometry", summary_.ndi_geometry, false);
        append_json_timing(
            json, "ndi_pool_acquire", summary_.ndi_pool_acquire, false);
        append_json_timing(
            json, "ndi_color_convert", summary_.ndi_color_convert, false);
        append_json_timing(
            json, "ndi_performance_query",
            summary_.ndi_performance_query, false);
        append_json_timing(
            json, "ndi_queue_query", summary_.ndi_queue_query, false);
        append_json_timing(
            json, "ndi_pool_publish", summary_.ndi_pool_publish, false);
        append_json_timing(
            json, "runtime_capture_grab",
            summary_.runtime_capture_grab, false);
        append_json_timing(
            json, "runtime_queue_publish",
            summary_.runtime_queue_publish, false);
        append_json_timing(
            json, "runtime_handoff", summary_.runtime_handoff, false);
        append_json_timing(json, "preview", summary_.preview, false);
        append_json_timing(json, "snapshot", summary_.snapshot, false);
        append_json_timing(
            json, "snapshot_lock_wait", summary_.snapshot_lock_wait, false);
        append_json_timing(
            json, "debug_ring", summary_.debug_ring, false);
        append_json_timing(
            json, "profile_window", summary_.profile_window, false);
        append_json_timing(
            json, "service_tail", summary_.service_tail, false);
        append_json_timing(
            json, "pipeline_service", summary_.pipeline_service, false);
        append_json_timing(
            json, "pipeline_complete", summary_.pipeline_complete, true);
        json << "  },\n";
        if (!config_.include_json_samples) {
            json << "  \"samples_omitted\": true,\n  \"samples_csv\": \""
                 << json_escape(path_to_utf8(
                        std::filesystem::u8path(config_.csv_path).filename())) << "\",\n";
        }
        json << "  \"samples\": [\n";
        for (std::size_t index = 0; config_.include_json_samples && index < samples_.size(); ++index) {
            const auto& sample = samples_[index];
            json << "    {\"sequence\": " << sample.sequence
                 << ", \"detection_status\": \""
                 << DetectionStatusName(sample.detection_status)
                 << "\", \"aim_status\": \""
                 << AimStatusName(sample.aim_status)
                 << "\", \"mouse_status\": \""
                 << MouseStatusName(sample.mouse_status)
                 << "\", \"mouse_sent\": "
                 << bool_name(sample.mouse_sent)
                 << ", \"aim_lock_active\": "
                 << bool_name(sample.aim_lock_active)
                 << ", \"control_timing_valid\": "
                 << bool_name(sample.profile.control_timing_valid)
                 << ", \"mouse_backend_completion_timing_valid\": "
                 << bool_name(sample.profile
                     .mouse_backend_completion_timing_valid)
                 << ", \"mouse_protocol_ack_timing_valid\": "
                 << bool_name(
                     sample.profile.mouse_protocol_ack_timing_valid)
                 << ", \"mouse_physical_effect_timing_valid\": "
                 << bool_name(
                     sample.profile.mouse_physical_effect_timing_valid)
                 << ", \"capture_to_control_ms\": "
                 << sample.profile.capture_to_control_ms
                 << ", \"control_to_mouse_backend_completion_ms\": "
                 << sample.profile.control_to_mouse_backend_completion_ms
                 << ", \"capture_to_mouse_backend_completion_ms\": "
                 << sample.profile.capture_to_mouse_backend_completion_ms
                 << ", \"source_to_mouse_backend_completion_ms\": "
                 << sample.profile.source_to_mouse_backend_completion_ms
                 << ", \"control_to_mouse_protocol_ack_ms\": "
                 << sample.profile.control_to_mouse_protocol_ack_ms
                 << ", \"capture_to_mouse_protocol_ack_ms\": "
                 << sample.profile.capture_to_mouse_protocol_ack_ms
                 << ", \"source_to_mouse_protocol_ack_ms\": "
                 << sample.profile.source_to_mouse_protocol_ack_ms
                 << ", \"control_to_mouse_physical_effect_ms\": "
                 << sample.profile.control_to_mouse_physical_effect_ms
                 << ", \"capture_to_mouse_physical_effect_ms\": "
                 << sample.profile.capture_to_mouse_physical_effect_ms
                 << ", \"source_to_mouse_physical_effect_ms\": "
                 << sample.profile.source_to_mouse_physical_effect_ms
                 << ", \"aim_has_target\": "
                 << bool_name(sample.aim_has_target)
                 << ", \"aim_has_command\": "
                 << bool_name(sample.aim_has_command)
                 << ", \"aim_track_id\": " << sample.aim_target.track_id
                 << ", \"aim_track_state\": \""
                 << track_state_name(sample.aim_target.state)
                 << "\", \"aim_track_predicted\": "
                 << bool_name(sample.aim_target.predicted)
                 << ", \"aim_lead_active\": "
                 << bool_name(sample.aim_target.lead_active)
                 << ", \"aim_delay_compensation_active\": "
                 << bool_name(
                     sample.aim_target.delay_compensation_active)
                 << ", \"aim_base_point_inside_box\": "
                 << bool_name(sample.aim_base_point_inside_box)
                 << ", \"aim_prediction_point_outside_box\": "
                 << bool_name(sample.aim_prediction_point_outside_box)
                 << ", \"aim_command_toward_target\": "
                 << bool_name(sample.aim_command_toward_target)
                 << ", \"aim_control_center_x\": "
                 << sample.aim_control_center_x
                 << ", \"aim_control_center_y\": "
                 << sample.aim_control_center_y
                 << ", \"aim_acquisition_range_radius\": "
                 << sample.aim_acquisition_range_radius
                 << ", \"aim_active_range_radius\": "
                 << sample.aim_active_range_radius
                 << ", \"aim_range_locked\": "
                 << bool_name(sample.aim_range_locked)
                 << ", \"aim_range_allows_control\": "
                 << bool_name(sample.aim_range_allows_control)
                  << ", \"aim_box\": [" << sample.aim_target.x1 << ", "
                  << sample.aim_target.y1 << ", " << sample.aim_target.x2
                  << ", " << sample.aim_target.y2 << ']'
                  << ", \"aim_matched_observation_valid\": "
                  << bool_name(sample.aim_target.matched_observation_valid)
                  << ", \"aim_matched_observation_box\": ["
                  << sample.aim_target.matched_observation_x1 << ", "
                  << sample.aim_target.matched_observation_y1 << ", "
                  << sample.aim_target.matched_observation_x2 << ", "
                  << sample.aim_target.matched_observation_y2 << ']'
                  << ", \"aim_matched_observation_head_only\": "
                  << bool_name(
                      sample.aim_target.matched_observation_head_only)
                  << ", \"aim_matched_observation_aim_from_head\": "
                  << bool_name(
                      sample.aim_target.matched_observation_aim_from_head)
                  << ", \"aim_landmark_status\": \""
                  << aim_landmark::status_name(sample.aim_landmark.status)
                  << "\", \"aim_landmark_semantic_kind\": \""
                  << aim_landmark::semantic_kind_name(
                      sample.aim_landmark.semantic_kind)
                  << "\", \"aim_landmark_sequence\": "
                  << sample.aim_landmark.sequence
                  << ", \"aim_landmark_track_id\": "
                  << sample.aim_landmark.track_id
                  << ", \"aim_landmark_candidate_count\": "
                  << sample.aim_landmark.candidate_count
                  << ", \"aim_landmark_valid\": "
                  << bool_name(sample.aim_landmark.valid)
                  << ", \"aim_landmark_fresh\": "
                  << bool_name(sample.aim_landmark.fresh)
                  << ", \"aim_landmark_occluded\": "
                  << bool_name(sample.aim_landmark.occluded)
                  << ", \"aim_landmark_control_eligible\": "
                  << bool_name(sample.aim_landmark.control_eligible)
                  << ", \"aim_landmark_point\": ["
                  << sample.aim_landmark.x << ", "
                  << sample.aim_landmark.y << ']'
                  << ", \"aim_landmark_box\": ["
                  << sample.aim_landmark.x1 << ", "
                  << sample.aim_landmark.y1 << ", "
                  << sample.aim_landmark.x2 << ", "
                  << sample.aim_landmark.y2 << ']'
                  << ", \"aim_landmark_confidence\": "
                  << sample.aim_landmark.confidence
                  << ", \"aim_landmark_class_id\": "
                  << sample.aim_landmark.class_id
                  << ", \"aim_base_point\": ["
                 << sample.aim_target.base_aim_x << ", "
                 << sample.aim_target.base_aim_y << ']'
                 << ", \"aim_delay_compensated_point\": ["
                 << sample.aim_target.delay_compensated_aim_x << ", "
                 << sample.aim_target.delay_compensated_aim_y << ']'
                 << ", \"aim_prediction_point\": ["
                 << sample.aim_target.prediction_aim_x << ", "
                 << sample.aim_target.prediction_aim_y << ']'
                 << ", \"aim_final_point\": ["
                 << sample.aim_target.aim_x << ", "
                 << sample.aim_target.aim_y << ']'
                 << ", \"aim_velocity\": ["
                 << sample.aim_target.velocity_x << ", "
                 << sample.aim_target.velocity_y << ']'
                 << ", \"aim_lead\": [" << sample.aim_target.lead_x
                 << ", " << sample.aim_target.lead_y << ']'
                 << ", \"aim_delay_compensation\": ["
                 << sample.aim_target.delay_compensation_x << ", "
                 << sample.aim_target.delay_compensation_y << ']'
                 << ", \"aim_delay_compensation_ms_x\": "
                 << sample.aim_target.delay_compensation_ms_x
                 << ", \"aim_delay_compensation_ms_y\": "
                 << sample.aim_target.delay_compensation_ms_y
                 << ", \"aim_delay_compensation_ms\": "
                 << sample.aim_target.delay_compensation_ms
                 << ", \"aim_observation_age_ms\": "
                 << sample.aim_target.observation_age_ms
                 << ", \"aim_command\": ["
                 << sample.aim_command.dx_counts << ", "
                 << sample.aim_command.dy_counts << ']'
                 << ", \"aim_control_evaluated\": "
                 << bool_name(sample.aim_control.evaluated)
                 << ", \"aim_controller_dt_ms\": "
                 << sample.aim_control.controller_dt_ms
                 << ", \"aim_proportional_x_counts\": "
                 << sample.aim_control.proportional_x_counts
                 << ", \"aim_execution_proportional_x_counts\": "
                 << sample.aim_control.execution_proportional_x_counts
                 << ", \"aim_residual_role_x\": "
                 << bool_name(sample.aim_control.residual_role_x)
                 << ", \"aim_residual_background_role_x\": "
                 << bool_name(sample.aim_control.residual_background_role_x)
                 << std::setprecision(17)
                 << ", \"aim_execution_world_preview_x_counts\": "
                 << sample.aim_control.execution_world_preview_x_counts
                 << ", \"aim_execution_unseen_command_x_counts\": "
                 << sample.aim_control.execution_unseen_command_x_counts
                 << std::setprecision(9)
                 << ", \"aim_feedforward_x_counts\": "
                 << sample.aim_control.feedforward_x_counts
                 << ", \"aim_desired_before_reverse_x_counts\": "
                 << sample.aim_control.desired_before_reverse_x_counts
                 << ", \"aim_desired_x_counts\": "
                 << sample.aim_control.desired_x_counts
                 << ", \"aim_filtered_x_counts\": "
                 << sample.aim_control.filtered_x_counts
                 << ", \"aim_shaped_x_counts\": "
                 << sample.aim_control.shaped_x_counts
                 << ", \"aim_residual_before_quantization_x_counts\": "
                 << sample.aim_control.residual_before_quantization_x_counts
                 << ", \"aim_delayed_command_x_counts\": "
                 << sample.aim_control.delayed_command_x_counts
                 << ", \"aim_pending_net_x_counts\": "
                 << sample.aim_control.pending_net_x_counts
                 << ", \"aim_pending_absolute_x_counts\": "
                 << sample.aim_control.pending_absolute_x_counts
                 << ", \"aim_modelled_response_x_counts\": "
                 << sample.aim_control.modelled_response_x_counts
                 << ", \"aim_observer_phase_command_x_counts\": "
                 << sample.aim_control.observer_phase_command_x_counts
                 << ", \"aim_observer_consistency_weight_x\": "
                 << sample.aim_control.observer_consistency_weight_x
                 << ", \"aim_pending_positive_x\": "
                 << bool_name(sample.aim_control.pending_positive_x)
                 << ", \"aim_pending_negative_x\": "
                 << bool_name(sample.aim_control.pending_negative_x)
                 << ", \"aim_reverse_output_direction_x\": "
                 << sample.aim_control.reverse_output_direction_x
                 << ", \"aim_reverse_candidate_x\": "
                 << bool_name(sample.aim_control.reverse_candidate_x)
                 << ", \"aim_reverse_previous_direction_pending_x\": "
                 << bool_name(sample.aim_control
                     .reverse_previous_direction_pending_x)
                 << ", \"aim_reverse_partial_semantics_transition_x\": "
                 << bool_name(sample.aim_control
                     .reverse_partial_semantics_transition_x)
                 << ", \"aim_reverse_deformation_active_x\": "
                 << bool_name(sample.aim_control.reverse_deformation_active_x)
                 << ", \"aim_reverse_evidence_ratio_seconds_x\": "
                 << sample.aim_control.reverse_evidence_ratio_seconds_x
                 << ", \"aim_reverse_position_ratio_seconds_x\": "
                 << sample.aim_control.reverse_position_ratio_seconds_x
                 << ", \"aim_reverse_position_peak_error_x\": "
                 << sample.aim_control.reverse_position_peak_error_x
                 << ", \"aim_reverse_translation_seconds_x\": "
                 << sample.aim_control.reverse_translation_seconds_x
                 << ", \"aim_reverse_translation_raw_left_x_roi_pixels\": "
                 << sample.aim_control
                     .reverse_translation_raw_left_x_roi_pixels
                 << ", \"aim_reverse_translation_raw_right_x_roi_pixels\": "
                 << sample.aim_control
                     .reverse_translation_raw_right_x_roi_pixels
                 << ", \"aim_reverse_translation_raw_common_x_roi_pixels\": "
                 << sample.aim_control
                     .reverse_translation_raw_common_x_roi_pixels
                 << ", \"aim_reverse_translation_control_evidence_x\": "
                 << sample.aim_control
                     .reverse_translation_control_evidence_x
                 << ", \"aim_reverse_translation_gap_seconds_x\": "
                 << sample.aim_control.reverse_translation_gap_seconds_x
                 << ", \"aim_reverse_translation_fresh_evidence_x\": "
                 << bool_name(sample.aim_control
                     .reverse_translation_fresh_evidence_x)
                 << ", \"aim_reverse_translation_reset_reason_x\": \""
                 << AimReverseTranslationResetReasonName(
                     sample.aim_control.reverse_translation_reset_reason_x)
                 << '"'
                 << ", \"aim_reverse_deformation_seconds_x\": "
                 << sample.aim_control.reverse_deformation_seconds_x
                 << ", \"aim_reverse_required_evidence_ratio_seconds_x\": "
                 << sample.aim_control
                     .reverse_required_evidence_ratio_seconds_x
                 << ", \"aim_reverse_required_position_ratio_seconds_x\": "
                 << sample.aim_control
                      .reverse_required_position_ratio_seconds_x
                 << ", \"aim_reverse_probe_direction_x\": "
                 << sample.aim_control.reverse_probe_direction_x
                 << ", \"aim_reverse_probe_age_ms_x\": "
                 << sample.aim_control.reverse_probe_age_ms_x
                 << ", \"aim_reverse_evidence_ready_x\": "
                 << bool_name(sample.aim_control.reverse_evidence_ready_x)
                 << ", \"aim_reverse_translation_ready_x\": "
                 << bool_name(sample.aim_control.reverse_translation_ready_x)
                 << ", \"aim_reverse_position_ready_x\": "
                 << bool_name(sample.aim_control.reverse_position_ready_x)
                 << ", \"aim_reverse_position_improvement_reset_x\": "
                 << bool_name(sample.aim_control
                     .reverse_position_improvement_reset_x)
                 << ", \"aim_reverse_gate_blocked_x\": "
                 << bool_name(sample.aim_control.reverse_gate_blocked_x)
                 << ", \"aim_reverse_probe_active_x\": "
                 << bool_name(sample.aim_control.reverse_probe_active_x)
                 << ", \"aim_reverse_probe_limited_x\": "
                 << bool_name(sample.aim_control.reverse_probe_limited_x)
                 << ", \"aim_pending_inventory_hold_blocked_x\": "
                 << bool_name(sample.aim_control
                     .pending_inventory_hold_blocked_x)
                 << ", \"aim_deadzone_quiet\": "
                 << bool_name(sample.aim_control.deadzone_quiet)
                 << ", \"aim_shaper_direction_reset_x\": "
                 << bool_name(sample.aim_control.shaper_direction_reset_x)
                 << ", \"aim_post_alignment_sign_change_blocked_x\": "
                 << bool_name(sample.aim_control
                     .post_alignment_sign_change_blocked_x)
                 << ", \"aim_post_alignment_growth_limited_x\": "
                 << bool_name(sample.aim_control
                     .post_alignment_growth_limited_x)
                 << ", \"aim_closing_response_tapered_x\": "
                 << bool_name(sample.aim_control.closing_response_tapered_x)
                 << ", \"aim_integer_direction_blocked_x\": "
                 << bool_name(sample.aim_control.integer_direction_blocked_x)
                 << ", \"aim_command_sign_change_blocked_x\": "
                 << bool_name(sample.aim_control
                     .command_sign_change_blocked_x)
                 << ", \"aim_quantization_zero_x\": "
                 << bool_name(sample.aim_control.quantization_zero_x)
                 << ", \"person_detection_count\": "
                 << sample.person_detection_count
                 << ", \"head_detection_count\": "
                 << sample.head_detection_count
                 << ", \"max_person_confidence\": "
                 << sample.max_person_confidence
                 << ", \"max_head_confidence\": "
                 << sample.max_head_confidence
                 << ", \"detection_count_by_class\": [";
            for (std::size_t class_index = 0;
                 class_index < sample.detection_count_by_class.size();
                 ++class_index) {
                if (class_index != 0) json << ", ";
                json << sample.detection_count_by_class[class_index];
            }
            json << "], \"max_confidence_by_class\": [";
            for (std::size_t class_index = 0;
                 class_index < sample.max_confidence_by_class.size();
                 ++class_index) {
                if (class_index != 0) json << ", ";
                json << sample.max_confidence_by_class[class_index];
            }
            json << "], \"detections\": [";
            for (std::size_t index = 0; index < sample.detection_sample_count; ++index) {
                if (index != 0) json << ", ";
                const RuntimeDetectionSample& detection =
                    sample.detection_samples[index];
                json << "{\"class_id\": " << detection.class_id
                     << ", \"confidence\": " << detection.confidence
                     << ", \"x1\": " << detection.x1
                     << ", \"y1\": " << detection.y1
                     << ", \"x2\": " << detection.x2
                     << ", \"y2\": " << detection.y2 << '}';
            }
            json << ']'
                 << ", \"explicit_device_copy\": "
                 << bool_name(
                     sample.profile.detector.explicit_device_copy)
                 << ", \"gpu_preprocess\": "
                 << bool_name(sample.profile.detector.gpu_preprocess)
                 << ", \"d3d11_cuda_interop\": "
                 << bool_name(
                     sample.profile.detector.d3d11_cuda_interop)
                 << ", \"d3d11_directml_interop\": "
                 << bool_name(
                     sample.profile.detector.d3d11_directml_interop)
                 << ", \"input_upload_bytes\": "
                 << sample.profile.detector.input_upload_bytes
                 << ", \"input_device_copy_bytes\": "
                 << sample.profile.detector.input_device_copy_bytes
                 << ", \"encoded_width\": "
                 << sample.geometry.encoded_width
                 << ", \"encoded_height\": "
                 << sample.geometry.encoded_height
                 << ", \"source_width\": "
                 << sample.geometry.source_width
                 << ", \"source_height\": "
                 << sample.geometry.source_height
                 << ", \"roi_x\": " << sample.geometry.roi_x
                 << ", \"roi_y\": " << sample.geometry.roi_y
                 << ", \"roi_width\": " << sample.geometry.roi_width
                 << ", \"roi_height\": " << sample.geometry.roi_height
                 << ", \"source_pixels_per_pixel_x\": "
                 << sample.geometry.source_pixels_per_pixel_x
                 << ", \"source_pixels_per_pixel_y\": "
                 << sample.geometry.source_pixels_per_pixel_y
                 << ", \"success\": "
                 << bool_name(debug_sample_succeeded(sample))
                 << ", \"total_ms\": " << sample.profile.total_ms
                 << ", \"performance_probes\": "
                 << bool_name(sample.service.valid)
                 << ", \"ndi_probe_valid\": "
                 << bool_name(sample.capture_stages.ndi_valid)
                 << ", \"runtime_handoff_valid\": "
                 << bool_name(
                     sample.capture_stages.runtime_handoff_valid)
                 << ", \"ndi_receive_call_ms\": "
                 << sample.capture_stages.receive_call_ms
                 << ", \"ndi_metadata_ms\": "
                 << sample.capture_stages.metadata_ms
                 << ", \"ndi_geometry_ms\": "
                 << sample.capture_stages.geometry_ms
                 << ", \"ndi_pool_acquire_ms\": "
                 << sample.capture_stages.pool_acquire_ms
                 << ", \"ndi_color_convert_ms\": "
                 << sample.capture_stages.color_convert_ms
                 << ", \"ndi_performance_query_sampled\": "
                 << bool_name(
                     sample.capture_stages.performance_query_sampled)
                 << ", \"ndi_performance_query_ms\": "
                 << sample.capture_stages.performance_query_ms
                 << ", \"ndi_queue_depth_sampled\": "
                 << bool_name(sample.capture_stages.queue_depth_sampled)
                 << ", \"ndi_queue_query_ms\": "
                 << sample.capture_stages.queue_query_ms
                 << ", \"ndi_queued_video_frames\": "
                 << sample.capture_stages.queued_video_frames
                 << ", \"ndi_queued_audio_frames\": "
                 << sample.capture_stages.queued_audio_frames
                 << ", \"ndi_queued_metadata_frames\": "
                 << sample.capture_stages.queued_metadata_frames
                 << ", \"ndi_pool_publish_ms\": "
                 << sample.capture_stages.pool_publish_ms
                 << ", \"runtime_capture_grab_ms\": "
                 << sample.capture_stages.runtime_capture_grab_ms
                 << ", \"runtime_queue_publish_ms\": "
                 << sample.capture_stages.runtime_queue_publish_ms
                 << ", \"preview_attempted\": "
                 << bool_name(sample.service.preview_attempted)
                 << ", \"preview_published\": "
                 << bool_name(sample.service.preview_published)
                 << ", \"preview_ms\": " << sample.service.preview_ms
                 << ", \"snapshot_ms\": " << sample.service.snapshot_ms
                 << ", \"snapshot_lock_wait_ms\": "
                 << sample.service.snapshot_lock_wait_ms
                 << ", \"debug_ring_ms\": "
                 << sample.service.debug_ring_ms
                 << ", \"profile_window_ms\": "
                 << sample.service.profile_window_ms
                 << ", \"service_tail_ms\": "
                 << sample.service.service_tail_ms
                 << ", \"pipeline_service_ms\": "
                 << sample.service.pipeline_service_ms
                 << ", \"pipeline_complete_ms\": "
                 << sample.service.pipeline_complete_ms
                 << ", \"source_dropped_frames\": "
                 << sample.source_dropped_frames
                 << ", \"transport_dropped_frames\": "
                 << sample.transport_dropped_frames
                 << ", \"transport_invalid_packets\": "
                 << sample.transport_invalid_packets
                 << ", \"runtime_overwritten_frames\": "
                 << sample.runtime_overwritten_frames
                 << ", \"source_time_basis\": \""
                 << SourceTimeBasisName(sample.profile.source_time_basis)
                 << "\", \"source_clock_status\": \""
                 << SourceClockStatusName(sample.profile.source_clock_status)
                 << "\", \"source_timing_valid\": "
                 << bool_name(sample.profile.source_timing_valid)
                 << ", \"source_to_capture_ms\": "
                 << sample.profile.source_to_capture_ms
                 << ", \"source_to_control_ms\": "
                 << sample.profile.source_to_control_ms
                 << ", \"source_clock_uncertainty_ms\": "
                 << sample.profile.source_clock_uncertainty_ms
                 << ", \"source_clock_round_trip_ms\": "
                 << sample.profile.source_clock_round_trip_ms
                 << ", \"source_clock_rate\": "
                 << sample.profile.source_clock_rate
                 << ", \"source_clock_mapping_age_ms\": "
                 << sample.profile.source_clock_mapping_age_ms
                 << ", \"source_clock_sample_count\": "
                 << sample.profile.source_clock_sample_count
                 // 身份和绝对时刻可能超过2^53，JSON字符串避免读取器先经double舍入。
                 << ", \"source_clock_session_id\": \""
                 << sample.profile.source_clock_session_id << "\""
                 << ", \"source_sequence\": \""
                 << sample.frame_timing.source_sequence << "\""
                 << ", \"source_sequence_valid\": "
                 << bool_name(sample.frame_timing.source_sequence_valid)
                 << ", \"source_timecode\": \""
                 << sample.frame_timing.source_timecode << "\""
                 << ", \"source_timecode_valid\": "
                 << bool_name(sample.frame_timing.source_timecode_valid)
                 << ", \"source_timestamp\": \""
                 << sample.frame_timing.source_timestamp << "\""
                 << ", \"source_timestamp_valid\": "
                 << bool_name(sample.frame_timing.source_timestamp_valid)
                 << ", \"source_time_steady_ns\": \""
                 << sample.frame_timing.source_steady_ns << "\""
                 << ", \"source_time_steady_ns_valid\": "
                 << bool_name(sample.frame_timing.source_steady_valid)
                 << ", \"capture_steady_ns\": \""
                 << sample.frame_timing.capture_steady_ns << "\""
                 << ", \"capture_steady_ns_valid\": "
                 << bool_name(sample.frame_timing.capture_steady_valid)
                 << ", \"aim_observation_steady_ns\": \""
                 << sample.frame_timing.observation_steady_ns << "\""
                 << ", \"aim_observation_steady_ns_valid\": "
                 << bool_name(sample.frame_timing.observation_steady_valid)
                 << ", \"control_steady_ns\": \""
                 << sample.frame_timing.control_steady_ns << "\""
                 << ", \"control_steady_ns_valid\": "
                 << bool_name(sample.frame_timing.control_steady_valid)
                 << ", \"aim_observation_epoch\": \"" << sample.aim_observation_epoch << "\""
                 << ", \"aim_background_motion_status_x\": \""
                 << AimBackgroundMotionStatusName(sample.background_motion_x.status) << "\""
                 << ", \"aim_background_previous_sequence\": \""
                 << sample.background_motion_x.previous_sequence << "\""
                 << ", \"aim_background_sequence\": \""
                 << sample.background_motion_x.sequence << "\""
                 << ", \"aim_background_previous_captured_at_ns\": \""
                 << std::chrono::duration_cast<std::chrono::nanoseconds>(
                        sample.background_motion_x.previous_captured_at.time_since_epoch()).count() << "\""
                 << ", \"aim_background_captured_at_ns\": \""
                 << std::chrono::duration_cast<std::chrono::nanoseconds>(
                        sample.background_motion_x.captured_at.time_since_epoch()).count() << "\""
                 << ", \"aim_background_observation_epoch\": \""
                 << sample.background_motion_x.observation_epoch << "\""
                 << ", \"aim_background_dx_roi_pixels\": "
                 << sample.background_motion_x.dx_roi_pixels
                 << ", \"aim_background_min_response\": "
                 << sample.background_motion_x.min_response
                 << ", \"aim_background_disagreement_roi_pixels\": "
                 << sample.background_motion_x.disagreement_roi_pixels
                 << ", \"aim_background_usable_patch_count\": "
                 << sample.background_motion_x.usable_patch_count
                 << ", \"aim_background_motion_use_x\": \""
                 << AimBackgroundMotionUseName(sample.aim_control.background_motion_use_x) << "\""
                 << ", \"aim_observer_camera_motion_x_source_pixels\": "
                 << sample.aim_control.observer_camera_motion_x_source_pixels
                 << ", \"aim_observer_target_velocity_x_counts_per_second\": "
                 << sample.aim_control.observer_target_velocity_x_counts_per_second
                 << ", \"aim_history_adjusted_x_counts\": "
                 << sample.aim_control.history_adjusted_x_counts
                 << ", \"aim_filtered_integral_x_counts\": "
                 << sample.aim_control.filtered_integral_x_counts
                 << ", \"aim_pre_eligibility_filtered_x_counts\": "
                 << sample.aim_control.pre_eligibility_filtered_x_counts
                 << ", \"aim_target_motion_maintenance_x_counts\": "
                 << sample.aim_control.target_motion_maintenance_x_counts
                 << ", \"aim_error_derivative_x_source_pixels_per_second\": "
                 << sample.aim_control.error_derivative_x_source_pixels_per_second
                 << ", \"aim_filter_reset_x\": "
                 << (sample.aim_control.filter_reset_x ? "true" : "false")
                 << ", \"aim_opening_weight_x\": "
                 << sample.aim_control.opening_weight_x
                 << ", \"background_motion_ms\": " << sample.profile.background_motion_ms
                 << ", \"aim_input_motion_recorded\": " << bool_name(sample.aim_motion.recorded)
                 << ", \"aim_recoil_y_owned\": " << bool_name(sample.aim_motion.recoil_y_owned)
                 << ", \"aim_external_motion_enabled\": " << bool_name(sample.aim_motion.external_enabled)
                 << ", \"aim_external_motion_complete\": " << bool_name(sample.aim_motion.external_complete)
                 << ", \"aim_external_motion_revision\": \"" << sample.aim_motion.external_revision << "\""
                 << ", \"aim_external_motion_covered_from_ns\": \"" << sample.aim_motion.covered_from_ns << "\""
                 << ", \"aim_external_motion_covered_until_ns\": \"" << sample.aim_motion.covered_until_ns << "\""
                 << ", \"aim_external_motion_source_event_count\": \"" << sample.aim_motion.source_event_count << "\""
                 << ", \"aim_external_motion_source_first_event_id\": \"" << sample.aim_motion.source_first_event_id << "\""
                 << ", \"aim_external_motion_event_count\": " << sample.aim_motion.event_count
                 << ", \"aim_external_motion_events_truncated\": " << bool_name(sample.aim_motion.events_truncated)
                 << ", \"aim_external_motion_events\": " << aim_external_motion_events_json(sample.aim_motion) << "}"
                 << (index + 1 == samples_.size() ? '\n' : ',');
        }
        json << "  ]\n}\n";

        std::string publish_error;
        if (!publish_report_pair(
                config_.csv_path, csv.str(), config_.json_path, json.str(),
                publish_error)) {
            set_error(error, publish_error);
            set_error(last_error_, publish_error);
            return false;
        }
        active_ = false;
        error.clear();
        last_error_.clear();
        LOG_INFO("debug", "Debug 报告已发布: samples={}, success={}, failed={}",
                 summary_.sample_count, summary_.successful_samples,
                 summary_.failed_samples);
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("Debug 报告生成异常: ") +
                          exception.what());
        set_error(last_error_, error);
        return false;
    } catch (...) {
        set_error(error, "Debug 报告生成时发生未知异常");
        set_error(last_error_, error);
        return false;
    }
}

bool DebugReport::active() const noexcept {
    return active_;
}

const DebugReportSummary& DebugReport::summary() const noexcept {
    return summary_;
}

std::string DebugReport::last_error() const {
    return last_error_;
}
