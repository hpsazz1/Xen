#include "debug/debug_internal.h"
#include "runtime/statistics_internal.h"

#include <algorithm>
#include <numeric>
#include <vector>

namespace xen::debug::detail {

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

} // namespace xen::debug::detail
