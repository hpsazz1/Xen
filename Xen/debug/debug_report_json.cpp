#include "debug/debug_internal.h"
#include "debug/recoil_report.h"
#include "debug/auxiliary_report.h"

#include <chrono>
#include <filesystem>
#include <iomanip>
#include <sstream>

namespace xen::debug::detail {

std::string serialize_debug_json(
        const DebugReportConfig& config,
        const DebugReportSummary& summary,
        const RuntimeSnapshot& final_snapshot,
        const SessionStatistics& session_statistics,
        const std::vector<RuntimePipelineSample>& samples_) {
    std::ostringstream json;
    json << std::setprecision(9)
         << "{\n  \"schema\": 20,\n"
         << "  \"steady_clock_basis\": \"STD_CHRONO_STEADY_CLOCK_SESSION_LOCAL\",\n"
         << "  \"session_id\": \"" << json_escape(config.session_id)
         << "\",\n  \"model_path\": \""
         << json_escape(config.model_path) << "\",\n"
         << "  \"provider\": \"" << json_escape(config.provider)
         << "\",\n  \"capture_backend\": \""
         << json_escape(config.capture_backend)
         << "\",\n  \"mouse_backend\": \""
         << json_escape(config.mouse_backend) << "\",\n"
         << "  \"performance_probes_enabled\": "
         << bool_name(config.performance_probes_enabled) << ",\n"
         << "  \"sample_count\": " << summary.sample_count << ",\n"
         << "  \"successful_samples\": "
         << summary.successful_samples << ",\n"
         << "  \"failed_samples\": " << summary.failed_samples << ",\n"
         << "  \"report_samples_dropped\": "
         << summary.report_samples_dropped << ",\n"
         << "  \"runtime_samples_dropped\": "
         << summary.runtime_samples_dropped << ",\n";
    if (config.aim_config) {
        json << "  \"aim_config\": " << aim_config_json(*config.aim_config) << ",\n";
    }
    if (config.auto_stop_config) {
        json << "  \"auto_stop\": " << auto_stop_metadata_json(
            *config.auto_stop_config, final_snapshot.auto_stop) << ",\n";
    }
    json << "  \"auto_stop_execution\": " << auto_stop_execution_json(final_snapshot) << ",\n";
    if (config.recoil_config) json << "  \"recoil\": " << recoil_metadata_json(*config.recoil_config, final_snapshot) << ",\n";
    if (config.trigger_config) {
        json << "  \"trigger\": " << trigger_metadata_json(*config.trigger_config, final_snapshot) << ",\n";
    }
    session_statistics.write_json(json, final_snapshot);
    append_json_coverage(json, summary.coverage);
    append_json_queue_depth(json, summary.ndi_video_queue_depth);
    append_json_snapshot(json, final_snapshot);
    json << "  \"timing\": {\n";
    append_json_timing(json, "capture", summary.capture, false);
    append_json_timing(json, "queue", summary.queue, false);
    append_json_timing(json, "preprocess", summary.preprocess, false);
    append_json_timing(json, "inference", summary.inference, false);
    append_json_timing(json, "h2d", summary.h2d, false);
    append_json_timing(
        json, "d3d11_to_cuda", summary.d3d11_to_cuda, false);
    append_json_timing(
        json, "d3d11_to_directml",
        summary.d3d11_to_directml, false);
    append_json_timing(
        json, "gpu_preprocess", summary.gpu_preprocess, false);
    append_json_timing(json, "execution", summary.execution, false);
    append_json_timing(json, "d2h", summary.d2h, false);
    append_json_timing(json, "postprocess", summary.postprocess, false);
    append_json_timing(json, "aim", summary.aim, false);
    append_json_timing(json, "background_motion", summary.background_motion, false);
    append_json_timing(json, "mouse", summary.mouse, false);
    append_json_timing(json, "total", summary.total, false);
    append_json_timing(
        json, "source_to_capture", summary.source_to_capture, false);
    append_json_timing(
        json, "source_to_control", summary.source_to_control, false);
    append_json_timing(
        json, "source_clock_uncertainty",
        summary.source_clock_uncertainty, false);
    append_json_timing(
        json, "source_clock_round_trip",
        summary.source_clock_round_trip, false);
    append_json_timing(
        json, "source_clock_mapping_age",
        summary.source_clock_mapping_age, false);
    append_json_timing(
        json, "capture_to_control", summary.capture_to_control,
        false);
    append_json_timing(
        json, "control_to_mouse_backend_completion",
        summary.control_to_mouse_backend_completion, false);
    append_json_timing(
        json, "capture_to_mouse_backend_completion",
        summary.capture_to_mouse_backend_completion, false);
    append_json_timing(
        json, "source_to_mouse_backend_completion",
        summary.source_to_mouse_backend_completion, false);
    append_json_timing(
        json, "control_to_mouse_protocol_ack",
        summary.control_to_mouse_protocol_ack, false);
    append_json_timing(
        json, "capture_to_mouse_protocol_ack",
        summary.capture_to_mouse_protocol_ack, false);
    append_json_timing(
        json, "source_to_mouse_protocol_ack",
        summary.source_to_mouse_protocol_ack, false);
    append_json_timing(
        json, "control_to_mouse_physical_effect",
        summary.control_to_mouse_physical_effect, false);
    append_json_timing(
        json, "capture_to_mouse_physical_effect",
        summary.capture_to_mouse_physical_effect, false);
    append_json_timing(
        json, "source_to_mouse_physical_effect",
        summary.source_to_mouse_physical_effect, false);
    append_json_timing(
        json, "ndi_receive_call", summary.ndi_receive_call, false);
    append_json_timing(
        json, "ndi_metadata", summary.ndi_metadata, false);
    append_json_timing(
        json, "ndi_geometry", summary.ndi_geometry, false);
    append_json_timing(
        json, "ndi_pool_acquire", summary.ndi_pool_acquire, false);
    append_json_timing(
        json, "ndi_color_convert", summary.ndi_color_convert, false);
    append_json_timing(
        json, "ndi_performance_query",
        summary.ndi_performance_query, false);
    append_json_timing(
        json, "ndi_queue_query", summary.ndi_queue_query, false);
    append_json_timing(
        json, "ndi_pool_publish", summary.ndi_pool_publish, false);
    append_json_timing(
        json, "runtime_capture_grab",
        summary.runtime_capture_grab, false);
    append_json_timing(
        json, "runtime_queue_publish",
        summary.runtime_queue_publish, false);
    append_json_timing(
        json, "runtime_handoff", summary.runtime_handoff, false);
    append_json_timing(json, "preview", summary.preview, false);
    append_json_timing(json, "snapshot", summary.snapshot, false);
    append_json_timing(
        json, "snapshot_lock_wait", summary.snapshot_lock_wait, false);
    append_json_timing(
        json, "debug_ring", summary.debug_ring, false);
    append_json_timing(
        json, "profile_window", summary.profile_window, false);
    append_json_timing(
        json, "service_tail", summary.service_tail, false);
    append_json_timing(
        json, "pipeline_service", summary.pipeline_service, false);
    append_json_timing(
        json, "pipeline_complete", summary.pipeline_complete, true);
    json << "  },\n";
    if (!config.include_json_samples) {
        json << "  \"samples_omitted\": true,\n  \"samples_csv\": \""
             << json_escape(path_to_utf8(
                    std::filesystem::u8path(config.csv_path).filename())) << "\",\n";
    }
    json << "  \"samples\": [\n";
    for (std::size_t index = 0; config.include_json_samples && index < samples_.size(); ++index) {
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

    return json.str();
}

} // namespace xen::debug::detail
