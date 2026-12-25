#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "benchmark/benchmark_private.h"

#include "capture/capture.h"
#include "config/config.h"
#include "crash/crash.h"
#include "debug/debug.h"
#include "log/log.h"
#include "mouse/mouse.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kMaximumReportSamples = 100000;
constexpr auto kPollInterval = std::chrono::milliseconds(2);

std::atomic<bool> benchmark_stop_requested{false};
std::atomic<bool> benchmark_stop_epoch_prepared{false};
static_assert(
    decltype(benchmark_stop_requested)::is_always_lock_free,
    "控制台 handler 的 stop 标志必须始终无锁");

std::unique_ptr<Runtime> create_production_runtime(void*) {
    return std::make_unique<Runtime>();
}

bool start_production_runtime(
        void*,
        Runtime& runtime,
        const AppConfig& config) noexcept {
    return runtime.start(config);
}

} // namespace


namespace benchmark::detail {

void set_error(std::string& output, const std::string& value) noexcept {
    try {
        output = value;
    } catch (...) {
    }
}

void append_cleanup_error(
        std::string& error,
        std::string_view path,
        std::string_view detail) noexcept {
    try {
        if (!error.empty()) error += "; ";
        error += "CleanupError(path=" + std::string(path) + ", " +
            std::string(detail) + ')';
    } catch (...) {
    }
}

bool fail_if_benchmark_stop_requested(std::string& error) noexcept {
    if (!benchmark_stop_requested.load(std::memory_order_acquire)) {
        return false;
    }
    benchmark::detail::set_error(error, "基准被人工中止");
    return true;
}

} // namespace benchmark::detail

void request_benchmark_stop() noexcept {
    benchmark_stop_requested.store(true, std::memory_order_release);
}

void benchmark::detail::prepare_benchmark_console_control() noexcept {
    // CLI 必须在安装 handler 前建立本轮 epoch；这样安装后立即到达的
    // Ctrl+C 也不会被 runner 的重复运行初始化覆盖。
    benchmark_stop_requested.store(false, std::memory_order_release);
    benchmark_stop_epoch_prepared.store(true, std::memory_order_release);
}

bool benchmark::detail::handle_benchmark_console_control(
        std::uint32_t control_type) noexcept {
    if (control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT) {
        request_benchmark_stop();
        return true;
    }
    return false;
}

bool run_runtime_benchmark(
        const BenchmarkOptions& options,
        std::string& error) noexcept {
    benchmark::detail::BenchmarkRunAdapter adapter;
    adapter.setup_provider_profile = benchmark::detail::setup_production_provider_profile;
    adapter.create_runtime = create_production_runtime;
    adapter.start_runtime = start_production_runtime;
    return benchmark::detail::run_runtime_benchmark_with_adapter(
        options, adapter, error);
}

bool benchmark::detail::run_runtime_benchmark_with_adapter(
        const BenchmarkOptions& options,
        const BenchmarkRunAdapter& adapter,
        std::string& error) noexcept {
    const bool stop_epoch_prepared = benchmark_stop_epoch_prepared.exchange(
        false, std::memory_order_acq_rel);
    if (!stop_epoch_prepared) {
        // 非 CLI 调用在函数入口建立新 epoch；同进程重复 run 不继承旧 stop。
        benchmark_stop_requested.store(false, std::memory_order_release);
    }
    std::string csv_path;
    std::string json_path;
    std::string csv_staging_path;
    std::string json_staging_path;
    std::string provider_profile_path;
    std::string provider_staging_path;
    std::string staging_directory;
    std::string provider_staging_directory;
    bool report_outputs_owned = false;
    bool provider_staging_owned = false;
    bool provider_profile_owned = false;
    const auto cleanup = [&]() noexcept {
        if (!report_outputs_owned) return;
        benchmark::detail::remove_benchmark_outputs(csv_staging_path, json_staging_path,
            provider_profile_owned ? provider_profile_path : std::string{},
            provider_staging_owned ? provider_staging_path : std::string{},
            staging_directory,
            provider_staging_owned ? provider_staging_directory : std::string{}, error);
    };
    benchmark::detail::ReadyFileGuard ready_file(options.ready_file_path);
    try {
        if (!adapter.setup_provider_profile || !adapter.create_runtime ||
            !adapter.start_runtime) {
            benchmark::detail::set_error(error, "Benchmark Run adapter 不完整");
            return false;
        }
        if (!validate_benchmark_options(options, error)) return false;
        const auto model_path = std::filesystem::u8path(options.model_path);
        if (!std::filesystem::is_regular_file(model_path)) {
            benchmark::detail::set_error(error, "模型文件不存在: " + options.model_path);
            return false;
        }
        csv_path = options.report_prefix + ".csv";
        json_path = options.report_prefix + ".json";
        provider_profile_path = options.provider_profile_path;
        if (!options.ready_file_path.empty()) {
            const auto ready_path = std::filesystem::absolute(
                std::filesystem::u8path(options.ready_file_path))
                    .lexically_normal();
            const auto same_as_ready = [&](const std::string& path) {
                return !path.empty() &&
                    std::filesystem::absolute(std::filesystem::u8path(path))
                        .lexically_normal() == ready_path;
            };
            if (same_as_ready(csv_path) || same_as_ready(json_path) ||
                same_as_ready(provider_profile_path)) {
                benchmark::detail::set_error(error,
                    "ready-file 不得与正式报告或 Provider profile 共用路径");
                return false;
            }
            if (std::filesystem::exists(ready_path)) {
                benchmark::detail::set_error(error, "ready-file 目标已存在，拒绝覆盖: " +
                                  options.ready_file_path);
                return false;
            }
        }
        if (std::filesystem::exists(std::filesystem::u8path(csv_path)) ||
            std::filesystem::exists(std::filesystem::u8path(json_path)) ||
            (!provider_profile_path.empty() &&
             std::filesystem::exists(std::filesystem::u8path(provider_profile_path)))) {
            benchmark::detail::set_error(error, "报告目标已存在，拒绝覆盖: " +
                              options.report_prefix);
            return false;
        }
        const std::string staging_suffix = ".pending." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId())) + '-' +
            std::to_string(static_cast<unsigned long long>(
                GetTickCount64()));
        staging_directory = options.report_prefix + staging_suffix + "-reports";
        csv_staging_path = staging_directory + "/report.csv";
        json_staging_path = staging_directory + "/report.json";
        if (!provider_profile_path.empty()) {
            // profile 可与报告位于不同卷，临时文件必须邻近自己的最终目标。
            provider_staging_directory = provider_profile_path + staging_suffix + "-provider";
            provider_staging_path = provider_staging_directory + "/provider-profile.json";
        }

        AppConfig config;
        config.detector.model_path = options.model_path;
        if (!options.config_path.empty() &&
            !load_app_config(options.config_path, config, error)) {
            return false;
        }
        config.detector.model_path = options.model_path;
        config.detector.backend = options.backend;
        config.detector.openvino_device = options.openvino_device;
        config.detector.output_format = options.output_format;
        config.detector.enable_fp16 = options.enable_fp16;
        config.detector.enable_trt_cuda_graph = options.enable_cuda_graph;
        config.detector.enable_gpu_preprocess =
            options.enable_gpu_preprocess;
        config.capture.enable_d3d11_cuda_interop =
            options.enable_d3d11_cuda_interop;
        config.capture.enable_d3d11_directml_interop =
            options.enable_d3d11_directml_interop;
        config.detector.enable_output_fingerprint = false;
        config.detector.enable_ort_profiling = false;
        config.detector.ort_profile_prefix.clear();
        config.runtime.enable_performance_probes =
            options.enable_performance_probes;
        // 基准需要逐帧数据，仅覆盖本轮内存配置，不改写日常偏好。
        config.runtime.diagnostics_enabled = true;
        // 基准从不武装 SafetyGate，并强制使用禁用的 Win32 后端。即使配置文件
        // 原本允许 KMBOX/SendInput，也不会打开设备连接或发送物理输入。
        config.mouse.backend = MouseBackend::WIN32_SEND_INPUT;
        config.mouse.allow_send_input = false;
        if (!validate_app_config(config, error)) return false;

        Log::init(config.log);
        if (!Log::initialized()) {
            benchmark::detail::set_error(error, "Log 初始化失败");
            return false;
        }
        Log::register_module("benchmark", LogLevel::INFO);
        const auto staging_native = std::filesystem::u8path(staging_directory);
        if (!staging_native.parent_path().empty())
            std::filesystem::create_directories(staging_native.parent_path());
        // create_directory 的成功返回才授予本轮所有权，预检不存在不作清理授权。
        if (!std::filesystem::create_directory(staging_native)) {
            benchmark::detail::set_error(error, "本轮 staging 目录已存在，拒绝复用");
            Log::shutdown();
            return false;
        }
        report_outputs_owned = true;
        if (!provider_staging_directory.empty()) {
            const auto provider_native = std::filesystem::u8path(provider_staging_directory);
            if (!provider_native.parent_path().empty())
                std::filesystem::create_directories(provider_native.parent_path());
            if (!std::filesystem::create_directory(provider_native)) {
                benchmark::detail::set_error(error, "本轮 Provider staging 目录已存在，拒绝复用");
                cleanup();
                Log::shutdown();
                return false;
            }
            provider_staging_owned = true;
        }
        bool success = false;
        {
            CrashHandler crash_handler;
            const std::string crash_log_dir = config.log.log_dir.empty()
                ? "logs" : config.log.log_dir;
            if (!crash_handler.install(crash_log_dir)) {
                benchmark::detail::set_error(error, "崩溃诊断安装失败");
            } else {
                bool profile_ready = provider_profile_path.empty() ||
                    adapter.setup_provider_profile(
                        adapter.context, config.detector, provider_staging_path,
                        expected_provider_name(options.backend), error);
                if (profile_ready && !provider_profile_path.empty()) {
                    profile_ready = MoveFileExW(
                        std::filesystem::u8path(provider_staging_path).c_str(),
                        std::filesystem::u8path(provider_profile_path).c_str(),
                        MOVEFILE_WRITE_THROUGH) != FALSE;
                    provider_profile_owned = profile_ready;
                    if (!profile_ready) benchmark::detail::set_error(error,
                        "Provider profile 正式目标发布失败，Win32Error=" +
                        std::to_string(GetLastError()));
                }
                if (profile_ready) {
                if (benchmark_stop_requested.load(
                        std::memory_order_acquire)) {
                    benchmark::detail::set_error(error, "基准在 Runtime 启动前被人工中止");
                } else {
                auto runtime_instance =
                    adapter.create_runtime(adapter.context);
                if (benchmark_stop_requested.load(
                        std::memory_order_acquire)) {
                    benchmark::detail::set_error(error, "基准在 Runtime 启动前被人工中止");
                } else if (!runtime_instance) {
                    benchmark::detail::set_error(error, "创建 Runtime 失败");
                } else {
                Runtime& runtime = *runtime_instance;
                DebugReport report;
                if (adapter.before_runtime_start) {
                    adapter.before_runtime_start(adapter.context);
                }
                if (benchmark_stop_requested.load(
                        std::memory_order_acquire)) {
                    benchmark::detail::set_error(error, "基准在 Runtime 启动前被人工中止");
                } else if (!adapter.start_runtime(
                               adapter.context, runtime, config)) {
                    const RuntimeSnapshot snapshot = runtime.snapshot();
                    benchmark::detail::set_error(error, snapshot.last_error.empty()
                        ? "Runtime 启动失败" : snapshot.last_error);
                } else {
                    const auto runtime_started =
                        std::chrono::steady_clock::now();
                    RuntimeSnapshot running_snapshot = runtime.snapshot();
                    if (!benchmark::detail::validate_runtime_snapshot(
                            running_snapshot, options, false, error)) {
                        runtime.stop();
                    } else if (!ready_file.publish(
                                   running_snapshot, config, options, error)) {
                        runtime.stop();
                    } else {
                        DebugReportConfig report_config;
                        report_config.csv_path = csv_staging_path;
                        report_config.json_path = json_staging_path;
                        report_config.session_id =
                            std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
                        report_config.model_path = options.model_path;
                        report_config.provider = running_snapshot.provider;
                        report_config.capture_backend =
                            CaptureBackendName(config.capture.backend);
                        report_config.mouse_backend =
                            MouseBackendName(config.mouse.backend);
                        report_config.max_samples = kMaximumReportSamples;
                        report_config.performance_probes_enabled =
                            options.enable_performance_probes;
                        {
                            std::vector<RuntimePipelineSample> pending;
                            benchmark::detail::SamplePhaseTracker phase_tracker(
                                options.warmup_samples);
                            benchmark::detail::FormalSampleTracker formal_tracker(
                                kMaximumReportSamples);
                            bool measurement_started = false;
                            auto measurement_started_at = runtime_started;
                            bool gates_satisfied = false;
                            bool run_failed = false;

                            const auto consume_pending = [&]() noexcept {
                                try {
                                    for (std::size_t index = 0;
                                         index < pending.size(); ++index) {
                                        const auto& sample = pending[index];
                                        if (!validate_benchmark_geometry(
                                                sample.geometry,
                                                options.expected_geometry,
                                                error)) {
                                            return false;
                                        }
                                        if (!debug_sample_succeeded(sample)) {
                                            benchmark::detail::set_error(
                                                error,
                                                "Pipeline 样本失败: sequence=" +
                                                std::to_string(sample.sequence) +
                                                ", detection=" +
                                                DetectionStatusName(
                                                    sample.detection_status) +
                                                ", aim=" +
                                                AimStatusName(sample.aim_status));
                                            return false;
                                        }
                                        if (sample.mouse_sent) {
                                            benchmark::detail::set_error(error,
                                                "无界面基准出现 Mouse 发送记录");
                                            return false;
                                        }
                                        if (!benchmark::detail::validate_performance_probe_sample(
                                                sample, config.capture.backend,
                                                options.enable_performance_probes,
                                                error)) {
                                            return false;
                                        }
                                        const auto& detector_profile =
                                            sample.profile.detector;
                                        if (detector_profile.d3d11_cuda_interop !=
                                                options.enable_d3d11_cuda_interop) {
                                            benchmark::detail::set_error(error,
                                                "样本 D3D11/CUDA 互操作状态不符合请求");
                                            return false;
                                        }
                                        if (detector_profile.d3d11_directml_interop !=
                                                options.enable_d3d11_directml_interop) {
                                            benchmark::detail::set_error(error,
                                                "样本 D3D11/DirectML 互操作状态不符合请求");
                                            return false;
                                        }
                                        if (options.enable_d3d11_cuda_interop) {
                                            const std::uint64_t expected_copy =
                                                static_cast<std::uint64_t>(
                                                    sample.geometry.roi_width) *
                                                static_cast<std::uint64_t>(
                                                    sample.geometry.roi_height) * 4U;
                                            if (detector_profile.h2d_ms != 0.0 ||
                                                detector_profile.input_upload_bytes != 0 ||
                                                detector_profile.input_device_copy_bytes !=
                                                    expected_copy ||
                                                !detector_profile.gpu_preprocess ||
                                                !detector_profile.explicit_device_copy) {
                                                benchmark::detail::set_error(error,
                                                    "互操作样本违反零 host upload 或设备复制台账");
                                                return false;
                                            }
                                        }
                                        if (options.enable_d3d11_directml_interop &&
                                            (detector_profile.h2d_ms != 0.0 ||
                                             detector_profile.input_upload_bytes != 0 ||
                                             detector_profile.input_device_copy_bytes != 0 ||
                                             !detector_profile.gpu_preprocess ||
                                             detector_profile.explicit_device_copy)) {
                                            benchmark::detail::set_error(error,
                                                "DirectML 互操作样本违反零 host upload/零中间设备复制台账");
                                            return false;
                                        }
                                        benchmark::detail::
                                            SamplePhaseObservation observation;
                                        if (!phase_tracker.observe(
                                                sample, observation, error)) {
                                            return false;
                                        }
                                        if (observation.measurement_begins) {
                                            measurement_started = true;
                                            measurement_started_at =
                                                std::chrono::steady_clock::now();
                                        }
                                        if (observation.phase !=
                                                benchmark::detail::
                                                    CoveragePhase::FORMAL) {
                                            continue;
                                        }
                                        if (!formal_tracker.observe(
                                                sample, error)) {
                                            return false;
                                        }
                                    }
                                    return true;
                                } catch (...) {
                                    benchmark::detail::set_error(error,
                                              "消费 Runtime 样本时发生未知异常");
                                    return false;
                                }
                            };

                            while (!gates_satisfied && !run_failed) {
                                if (benchmark_stop_requested.load(
                                        std::memory_order_acquire)) {
                                    benchmark::detail::set_error(error, "基准被人工中止");
                                    run_failed = true;
                                    break;
                                }
                                if (!runtime.drain_pipeline_samples(pending)) {
                                    benchmark::detail::set_error(error,
                                              "读取 Runtime 诊断样本失败");
                                    run_failed = true;
                                    break;
                                }
                                if (!consume_pending()) {
                                    run_failed = true;
                                    break;
                                }
                                pending.clear();

                                running_snapshot = runtime.snapshot();
                                if (running_snapshot.state !=
                                        RuntimeState::RUNNING) {
                                    benchmark::detail::set_error(error, "Runtime 提前退出: state=" +
                                        std::string(RuntimeStateName(
                                            running_snapshot.state)));
                                    run_failed = true;
                                    break;
                                }
                                if (!benchmark::detail::validate_runtime_snapshot(
                                        running_snapshot, options,
                                        false, error)) {
                                    run_failed = true;
                                    break;
                                }

                                const auto now =
                                    std::chrono::steady_clock::now();
                                const auto runtime_seconds =
                                    std::chrono::duration_cast<
                                        std::chrono::seconds>(
                                            now - runtime_started).count();
                                if (runtime_seconds >= static_cast<long long>(
                                        options.maximum_seconds)) {
                                    benchmark::detail::set_error(error,
                                        "达到最大时限但未满足正式基准门槛");
                                    run_failed = true;
                                    break;
                                }
                                if (measurement_started) {
                                    const auto measurement_seconds =
                                        std::chrono::duration_cast<
                                            std::chrono::seconds>(
                                                now - measurement_started_at)
                                            .count();
                                    gates_satisfied =
                                        formal_tracker.gates_satisfied(
                                            options.minimum_samples,
                                            measurement_seconds >=
                                                static_cast<long long>(
                                                    options.minimum_seconds));
                                }
                                if (!gates_satisfied) {
                                    std::this_thread::sleep_for(kPollInterval);
                                }
                            }

                            runtime.stop();
                            if (!run_failed &&
                                benchmark::detail::fail_if_benchmark_stop_requested(error)) {
                                run_failed = true;
                            }
                            if (!run_failed) {
                                if (!runtime.drain_pipeline_samples(pending) ||
                                    !consume_pending()) {
                                    run_failed = true;
                                }
                                pending.clear();
                            }
                            const RuntimeSnapshot final_snapshot =
                                runtime.snapshot();
                            if (!run_failed && final_snapshot.state !=
                                    RuntimeState::STOPPED) {
                                benchmark::detail::set_error(error,
                                    "Runtime 停止后状态不是 STOPPED");
                                run_failed = true;
                            }
                            if (!run_failed &&
                                !benchmark::detail::validate_runtime_snapshot(
                                    final_snapshot, options, true, error)) {
                                run_failed = true;
                            }
                            if (!run_failed &&
                                formal_tracker.summary().formal_sample_count <
                                    options.minimum_samples) {
                                benchmark::detail::set_error(error,
                                    "正式成功样本未达到门槛");
                                run_failed = true;
                            }
                            if (!run_failed && !phase_tracker.finish(
                                    final_snapshot, error)) {
                                run_failed = true;
                            }
                            if (!run_failed &&
                                benchmark::detail::fail_if_benchmark_stop_requested(error)) {
                                run_failed = true;
                            }
                            if (!run_failed &&
                                !report.start(report_config, error)) {
                                run_failed = true;
                            }
                            if (!run_failed) {
                                for (const auto retained_span :
                                     formal_tracker.retained_sample_spans()) {
                                    if (!retained_span.empty()) {
                                        report.ingest(retained_span);
                                    }
                                }
                                // DebugReport 已复制尾窗；在构造 CSV/JSON 前释放
                                // tracker 库存，避免序列化阶段继续持有双份样本。
                                formal_tracker.release_retained_storage();
                            }
                            const auto& formal_summary =
                                formal_tracker.summary();
                            if (!run_failed &&
                                benchmark::detail::finalize_report(
                                    report, final_snapshot,
                                    phase_tracker.coverage(),
                                    formal_summary,
                                    phase_tracker.formal_successful(),
                                    options.enable_performance_probes,
                                    config.capture.backend, error)) {
                                const auto& summary = report.summary();
                                const std::uint64_t formal_samples =
                                    formal_summary.formal_sample_count;
                                const std::size_t retained_samples =
                                    formal_summary.retained_sample_count;
                                const auto omitted_samples =
                                    formal_summary.omitted_sample_count;
                                bool metadata_valid = true;
                                if (omitted_samples > 0) {
                                    metadata_valid =
                                        benchmark::detail::rewrite_report_samples_dropped(
                                            csv_staging_path,
                                            benchmark::detail::
                                                ReportFileFormat::CSV,
                                            omitted_samples, error) &&
                                        benchmark::detail::rewrite_report_samples_dropped(
                                            json_staging_path,
                                            benchmark::detail::
                                                ReportFileFormat::JSON,
                                            omitted_samples, error);
                                } else {
                                    std::uint64_t csv_omitted = 0;
                                    std::uint64_t json_omitted = 0;
                                    metadata_valid =
                                        benchmark::detail::read_report_samples_dropped(
                                            csv_staging_path,
                                            benchmark::detail::
                                                ReportFileFormat::CSV,
                                            csv_omitted, error) &&
                                        benchmark::detail::read_report_samples_dropped(
                                            json_staging_path,
                                            benchmark::detail::
                                                ReportFileFormat::JSON,
                                            json_omitted, error) &&
                                        csv_omitted == 0 &&
                                        json_omitted == 0;
                                }
                                if (!metadata_valid && error.empty()) {
                                    benchmark::detail::set_error(error,
                                        "CSV/JSON staging 省略计数不一致");
                                }
                                if (metadata_valid &&
                                    benchmark::detail::
                                        publish_benchmark_reports(
                                        csv_staging_path,
                                        json_staging_path,
                                        csv_path, json_path, error)) {
                                    success = true;
                                    LOG_INFO(
                                        "benchmark",
                                        "正式基准完成: startup={}, warmup={}, formal_samples={}, "
                                        "retained_samples={}, omitted_samples={}, "
                                        "retained_total_p50={:.3f}ms, "
                                        "retained_total_p95={:.3f}ms, "
                                        "retained_total_p99={:.3f}ms",
                                        phase_tracker.startup_successful(),
                                        phase_tracker.warmup_successful(),
                                        formal_samples,
                                        retained_samples,
                                        omitted_samples,
                                        summary.total.p50_ms,
                                        summary.total.p95_ms,
                                        summary.total.p99_ms);
                                }
                            }
                        }
                    }
                }
                }
                }
                }
                crash_handler.uninstall();
            }
        }
        // CSV/JSON 的发布函数只回滚实际发布的文件；外层不删除正式目标。
        // 成功时保留已发布 profile，清理本次中间文件和空目录。
        if (success) provider_profile_owned = false;
        cleanup();
        if (success && !error.empty()) success = false;
        Log::shutdown();
        if (success) error.clear();
        return success;
    } catch (const std::exception& exception) {
        benchmark::detail::set_error(error, std::string("执行 Runtime 基准异常: ") +
                          exception.what());
        cleanup();
        Log::shutdown();
        return false;
    } catch (...) {
        benchmark::detail::set_error(error, "执行 Runtime 基准时发生未知异常");
        cleanup();
        Log::shutdown();
        return false;
    }
}
