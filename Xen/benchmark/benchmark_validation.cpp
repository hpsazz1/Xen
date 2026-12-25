#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "benchmark/benchmark_private.h"
#include "log/log.h"

#include <cmath>
#include <filesystem>
#include <string>

namespace benchmark::detail {

namespace {

RuntimeFrameGeometry snapshot_geometry(
        const RuntimeSnapshot& snapshot) noexcept {
    RuntimeFrameGeometry geometry;
    geometry.encoded_width = snapshot.encoded_width;
    geometry.encoded_height = snapshot.encoded_height;
    geometry.source_width = snapshot.source_width;
    geometry.source_height = snapshot.source_height;
    geometry.roi_width = snapshot.capture_roi_width;
    geometry.roi_height = snapshot.capture_roi_height;
    geometry.roi_x = snapshot.capture_roi_x;
    geometry.roi_y = snapshot.capture_roi_y;
    geometry.source_pixels_per_pixel_x =
        snapshot.source_pixels_per_pixel_x;
    geometry.source_pixels_per_pixel_y =
        snapshot.source_pixels_per_pixel_y;
    return geometry;
}

bool same_double(double first, double second) noexcept {
    return std::isfinite(first) && std::isfinite(second) &&
           std::abs(first - second) <= 1e-6;
}

bool generate_provider_profile(
        const DetectorConfig& runtime_config,
        const std::string& output_path,
        const char* expected_provider,
        std::string& error) noexcept {
    std::filesystem::path generated_path;
    try {
        const auto final_path = std::filesystem::u8path(output_path);
        if (output_path.empty() || std::filesystem::exists(final_path)) {
            set_error(error, "Provider profile 目标为空或已存在: " +
                              output_path);
            return false;
        }

        DetectorConfig profile_config = runtime_config;
        profile_config.enable_ort_profiling = true;
        profile_config.ort_profile_prefix = output_path + ".ort";
        profile_config.enable_output_fingerprint = false;
        Detector detector(profile_config);
        if (!detector.load()) {
            set_error(error, "Provider profiling Detector 加载失败");
            return false;
        }
        bool inference_succeeded = true;
        if (detector.backend_name() != expected_provider) {
            set_error(error, "Provider profiling 实际后端不符合请求");
            inference_succeeded = false;
        }

        // 两张内容不同的输入走同一个诊断 Session。这里不统计耗时，也不把
        // trace Session 复用于后续正式样本。
        for (int index = 0; inference_succeeded && index < 2; ++index) {
            const unsigned char value = index == 0 ? 0U : 255U;
            cv::Mat input(
                detector.input_height(), detector.input_width(), CV_8UC3,
                cv::Scalar(value, value, value));
            (void)detector.detect(input);
            const InferenceProfile profile = detector.profile();
            if (profile.status != DetectionStatus::SUCCESS) {
                set_error(error,
                    "Provider profiling 推理失败: status=" +
                    std::string(DetectionStatusName(profile.status)));
                inference_succeeded = false;
            }
        }

        std::string generated;
        const bool profiling_ended = detector.end_profiling(generated);
        detector.reset();
        if (!generated.empty()) {
            generated_path = std::filesystem::u8path(generated);
        }
        if (!inference_succeeded) {
            if (!generated_path.empty()) {
                std::error_code ignored;
                std::filesystem::remove(generated_path, ignored);
                generated_path.clear();
            }
            return false;
        }
        if (!profiling_ended) {
            set_error(error, "ORT EndProfiling 未返回证据文件");
            return false;
        }
        if (!std::filesystem::is_regular_file(generated_path)) {
            set_error(error, "ORT profile 文件不存在: " + generated);
            return false;
        }
        if (!MoveFileExW(
                generated_path.c_str(), final_path.c_str(),
                MOVEFILE_WRITE_THROUGH)) {
            set_error(error,
                "ORT profile 原子发布失败，Win32Error=" +
                std::to_string(GetLastError()));
            std::error_code ignored;
            std::filesystem::remove(generated_path, ignored);
            generated_path.clear();
            return false;
        }
        generated_path.clear();
        if (!std::filesystem::is_regular_file(final_path)) {
            set_error(error, "Provider profile 发布后不存在");
            std::error_code ignored;
            std::filesystem::remove(final_path, ignored);
            return false;
        }
        LOG_INFO("benchmark", "Provider profiling 已生成: {}",
                 output_path);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("生成 Provider profile 异常: ") +
                          exception.what());
    } catch (...) {
        set_error(error, "生成 Provider profile 时发生未知异常");
    }
    if (!generated_path.empty()) {
        std::error_code ignored;
        std::filesystem::remove(generated_path, ignored);
    }
    return false;
}

} // namespace

bool validate_performance_probe_sample(
        const RuntimePipelineSample& sample,
        CaptureBackend capture_backend,
        bool probes_enabled,
        std::string& error) noexcept {
    const auto& capture = sample.capture_stages;
    const auto& service = sample.service;
    if (service.valid != probes_enabled ||
        capture.runtime_handoff_valid != probes_enabled ||
        (capture_backend == CaptureBackend::NDI &&
         capture.ndi_valid != probes_enabled)) {
        set_error(error, "样本性能探针有效位不符合请求");
        return false;
    }
    if (!probes_enabled) return true;

    const auto finite_nonnegative = [](double value) noexcept {
        return std::isfinite(value) && value >= 0.0;
    };
    const double service_values[] = {
        service.preview_ms,
        service.snapshot_ms,
        service.snapshot_lock_wait_ms,
        service.debug_ring_ms,
        service.profile_window_ms,
        service.service_tail_ms,
        service.pipeline_service_ms,
        service.pipeline_complete_ms,
        capture.runtime_capture_grab_ms,
        capture.runtime_queue_publish_ms,
    };
    for (const double value : service_values) {
        if (!finite_nonnegative(value)) {
            set_error(error, "样本 Runtime 收尾探针出现非法耗时");
            return false;
        }
    }
    if (service.snapshot_ms + 1e-6 < service.snapshot_lock_wait_ms ||
        service.snapshot_ms + 1e-6 < service.debug_ring_ms ||
        service.snapshot_ms + 1e-6 < service.profile_window_ms ||
        service.service_tail_ms + 1e-6 < service.preview_ms ||
        service.service_tail_ms + 1e-6 < service.snapshot_ms ||
        std::abs(service.pipeline_complete_ms -
                 (sample.profile.total_ms + service.service_tail_ms)) > 0.01 ||
        std::abs(service.pipeline_service_ms -
                 (service.pipeline_complete_ms - sample.profile.queue_ms)) >
            0.01) {
        set_error(error, "样本 Runtime 收尾探针边界或包含关系不成立");
        return false;
    }
    if (capture_backend == CaptureBackend::NDI) {
        const double ndi_values[] = {
            capture.receive_call_ms,
            capture.metadata_ms,
            capture.geometry_ms,
            capture.pool_acquire_ms,
            capture.color_convert_ms,
            capture.pool_publish_ms,
        };
        for (const double value : ndi_values) {
            if (!finite_nonnegative(value)) {
                set_error(error, "样本 NDI 分段探针出现非法耗时");
                return false;
            }
        }
        if ((capture.performance_query_sampled &&
             !finite_nonnegative(capture.performance_query_ms)) ||
            (capture.queue_depth_sampled &&
             (!finite_nonnegative(capture.queue_query_ms) ||
              capture.queued_video_frames < 0 ||
              capture.queued_audio_frames < 0 ||
              capture.queued_metadata_frames < 0))) {
            set_error(error, "样本 NDI 低频查询探针出现非法结果");
            return false;
        }
    }
    return true;
}

bool validate_runtime_snapshot(
        const RuntimeSnapshot& snapshot,
        const BenchmarkOptions& options,
        bool require_frame,
        std::string& error) noexcept {
    const char* expected_provider = expected_provider_name(options.backend);
    if (snapshot.provider != expected_provider) {
        set_error(error, "实际 Provider 不符合请求: expected=" +
            std::string(expected_provider) + ", actual=" + snapshot.provider);
        return false;
    }
    if (snapshot.d3d11_cuda_interop !=
        options.enable_d3d11_cuda_interop) {
        set_error(error, "Runtime D3D11/CUDA 互操作状态不符合请求");
        return false;
    }
    if (snapshot.d3d11_directml_interop !=
        options.enable_d3d11_directml_interop) {
        set_error(error, "Runtime D3D11/DirectML 互操作状态不符合请求");
        return false;
    }
    if (snapshot.failed_frames != 0) {
        set_error(error, "Runtime 已记录失败帧: " +
            std::to_string(snapshot.failed_frames));
        return false;
    }
    if (snapshot.debug_samples_dropped != 0) {
        set_error(error, "Runtime 诊断环已丢弃样本: " +
            std::to_string(snapshot.debug_samples_dropped));
        return false;
    }
    if (snapshot.output_allowed_by_config || snapshot.output_armed ||
        snapshot.mouse_commands != 0) {
        set_error(error, "无界面基准的物理输入隔离被破坏");
        return false;
    }
    if (!snapshot.last_error.empty()) {
        set_error(error, "Runtime 报告错误: " + snapshot.last_error);
        return false;
    }
    if (require_frame && snapshot.processed_frames == 0) {
        set_error(error, "Runtime 未处理任何帧");
        return false;
    }
    if (snapshot.processed_frames != 0 &&
        !validate_benchmark_geometry(
            snapshot_geometry(snapshot), options.expected_geometry, error)) {
        return false;
    }
    return true;
}

bool setup_production_provider_profile(
        void*,
        const DetectorConfig& runtime_config,
        const std::string& output_path,
        const char* expected_provider,
        std::string& error) noexcept {
    return generate_provider_profile(
        runtime_config, output_path, expected_provider, error);
}

} // namespace benchmark::detail
