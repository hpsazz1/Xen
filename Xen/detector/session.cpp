#define NOMINMAX

#include "detector/session.h"
#include "detector/model_file_snapshot_internal.h"
#include "detector/trt_cache_internal.h"

#include "log/log.h"
#include <onnxruntime_session_options_config_keys.h>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <filesystem>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <stdexcept>
#include <unordered_map>

#ifndef XEN_HAS_CUDA_RUNTIME
#define XEN_HAS_CUDA_RUNTIME 0
#endif
#ifndef XEN_HAS_DIRECTML_INTEROP
#define XEN_HAS_DIRECTML_INTEROP 0
#endif
#ifndef XEN_HAS_OPENVINO_PROVIDER
#define XEN_HAS_OPENVINO_PROVIDER 0
#endif
#if XEN_HAS_CUDA_RUNTIME
#include "detector/cuda_preprocess.h"
#include <cuda_runtime_api.h>
#endif

#if XEN_HAS_DIRECTML_INTEROP
#include "detector/dml_preprocess.h"
#include <dml_provider_factory.h>
#include <d3d12.h>
#include <wrl/client.h>
// DirectML 间接包含的 Windows 头会定义 ERROR 宏，导致后续日志宏中的
// LogLevel::ERROR 被预处理器改写。Provider 头读取完毕后立即清除此污染。
#ifdef ERROR
#undef ERROR
#endif
#endif

namespace detector::detail {
namespace {

// ORT Windows错误路径会使用CRT宽字符转换；仅在加载线程临时使用UTF-8，
// 避免非BMP路径的错误消息触发CRT终止。成功/失败均恢复调用方LC_CTYPE与模式。
class ScopedModelLoadLocale final {
public:
    ScopedModelLoadLocale() {
        previous_mode_ = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
        if (previous_mode_ == -1) throw std::runtime_error("无法设置模型加载线程字符环境");
        try {
            const auto* current = std::setlocale(LC_CTYPE, nullptr);
            if (!current) throw std::runtime_error("无法读取模型加载线程字符环境");
            previous_locale_ = current;
            if (!std::setlocale(LC_CTYPE, ".UTF8"))
                throw std::runtime_error("无法启用模型加载线程UTF-8字符环境");
        } catch (...) {
            _configthreadlocale(previous_mode_);
            throw;
        }
    }
    ~ScopedModelLoadLocale() {
        std::setlocale(LC_CTYPE, previous_locale_.c_str());
        _configthreadlocale(previous_mode_);
    }
    ScopedModelLoadLocale(const ScopedModelLoadLocale&) = delete;
    ScopedModelLoadLocale& operator=(const ScopedModelLoadLocale&) = delete;
private:
    int previous_mode_ = 0;
    std::string previous_locale_;
};

bool provider_available(const std::vector<std::string>& providers,
                        const char* name) {
    for (const auto& provider : providers) {
        if (provider == name) return true;
    }
    return false;
}

#if XEN_HAS_CUDA_RUNTIME
struct CudaHostMemoryDeleter {
    void operator()(unsigned char* pointer) const noexcept {
        if (!pointer) return;
        (void)cudaFreeHost(pointer);
    }
};

using CudaPinnedHostBuffer =
    std::unique_ptr<unsigned char, CudaHostMemoryDeleter>;
#endif

} // namespace

struct Session::Impl {
    // ORT C++ 对象本身是 RAII 包装器。这里使用 unique_ptr 允许 reset() 和失败后
    // 保持空状态，同时彻底移除手写 new/delete 与重复 load 时的泄漏风险。
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> session;
    std::string model_sha256;
    std::filesystem::path prepared_model_path;
    std::unique_ptr<detector::detail::ModelFileSnapshot> prepared_model_snapshot;
    std::unique_ptr<Ort::MemoryInfo> memory;
    Ort::SessionOptions opts;
    Ort::RunOptions run_opts;

    std::vector<Ort::AllocatedStringPtr> input_names_allocated;
    std::vector<Ort::AllocatedStringPtr> output_names_allocated;
    std::vector<const char*> input_names;
    std::vector<const char*> output_names;
    std::vector<int64_t> input_shape;
    std::vector<std::vector<int64_t>> output_shapes;
    std::vector<ONNXTensorElementDataType> output_types;
    ONNXTensorElementDataType input_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    std::unique_ptr<Ort::MemoryInfo> device_memory;
    std::unique_ptr<Ort::Allocator> device_allocator;
    Ort::Value device_input_value{nullptr};
    std::vector<Ort::Value> device_output_values;
#if XEN_HAS_CUDA_RUNTIME
    std::unique_ptr<Ort::MemoryInfo> pinned_output_memory;
    std::vector<CudaPinnedHostBuffer> pinned_output_buffers;
#endif
    std::vector<Ort::Value> output_values;
    std::unique_ptr<Ort::IoBinding> io_binding;
    int device_id = 0;
    bool use_cuda_graph = false;
    bool gpu_preprocess_requested = false;
    bool profiling_enabled = false;
    bool profiling_ended = false;
#if XEN_HAS_CUDA_RUNTIME
    std::unique_ptr<CudaPreprocessor> gpu_preprocessor;
    cudaStream_t compute_stream = nullptr;
    cudaEvent_t h2d_started = nullptr;
    cudaEvent_t h2d_finished = nullptr;
    cudaEvent_t preprocess_finished = nullptr;
    cudaEvent_t execution_finished = nullptr;
    cudaEvent_t d2h_finished = nullptr;
#endif
#if XEN_HAS_DIRECTML_INTEROP
    const OrtDmlApi* dml_api = nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> dml_command_queue;
    std::unique_ptr<DmlPreprocessor> dml_preprocessor;
    std::unique_ptr<Ort::MemoryInfo> dml_memory;
    Ort::Value dml_input_value{nullptr};
    std::vector<Ort::Value> dml_output_values;
    std::unique_ptr<Ort::IoBinding> dml_io_binding;
#endif
    std::string active_provider = "CPUExecutionProvider";

    ~Impl() noexcept {
        // Provider 持有 user_compute_stream 指针直到 Session 销毁。必须先释放
        // I/O Binding、设备张量和 Session，最后才能销毁 CUDA stream。
        clear_prepared_model();
        clear_execution_buffers();
        if (session && profiling_enabled && !profiling_ended) {
            try {
                Ort::AllocatorWithDefaultOptions allocator;
                auto abandoned = session->EndProfilingAllocated(allocator);
                if (abandoned && abandoned.get()[0] != '\0') {
                    std::error_code ignored;
                    std::filesystem::remove(
                        std::filesystem::u8path(abandoned.get()), ignored);
                }
            } catch (...) {
                // 析构阶段不能传播异常；未完成的诊断 trace 不具备证据效力。
            }
        }
        session.reset();
#if XEN_HAS_CUDA_RUNTIME
        cudaSetDevice(device_id);
        if (h2d_started) cudaEventDestroy(h2d_started);
        if (h2d_finished) cudaEventDestroy(h2d_finished);
        if (preprocess_finished) cudaEventDestroy(preprocess_finished);
        if (execution_finished) cudaEventDestroy(execution_finished);
        if (d2h_finished) cudaEventDestroy(d2h_finished);
        if (compute_stream) {
            cudaStreamDestroy(compute_stream);
            compute_stream = nullptr;
        }
#endif
    }

    void clear_prepared_model() noexcept {
        prepared_model_snapshot.reset();
        prepared_model_path.clear();
    }

    void clear_execution_buffers() noexcept {
        // I/O Binding 先释放对设备 OrtValue 的引用；设备 Tensor 必须在其分配器
        // 和 Session 仍存活时销毁，避免重复 load 或失败回滚形成悬空 allocator。
        io_binding.reset();
        output_values.clear();
#if XEN_HAS_CUDA_RUNTIME
        pinned_output_buffers.clear();
        pinned_output_memory.reset();
#endif
        device_output_values.clear();
#if XEN_HAS_DIRECTML_INTEROP
        // Binding 先释放 OrtValue 引用，随后释放外部 allocation wrapper，最后
        // 才归还 DML queue；该顺序与 OrtDmlApi 的资源寿命契约一致。
        dml_io_binding.reset();
        dml_output_values.clear();
        dml_input_value = Ort::Value{nullptr};
        dml_preprocessor.reset();
        dml_memory.reset();
#endif
        output_shapes.clear();
        output_types.clear();
#if XEN_HAS_CUDA_RUNTIME
        gpu_preprocessor.reset();
#endif
        device_input_value = Ort::Value{nullptr};
        device_allocator.reset();
        device_memory.reset();
    }
};

Session::Session() : impl_(std::make_unique<Impl>()) {}
Session::~Session() = default;
Session::Session(Session&&) = default;
Session& Session::operator=(Session&&) = default;

bool Session::init_env(const DetectorConfig& cfg) {
    try {
        const auto level = cfg.enable_graph_opt
            ? ORT_LOGGING_LEVEL_WARNING
            : ORT_LOGGING_LEVEL_ERROR;
        impl_->env = std::make_unique<Ort::Env>(level, "detector");
        impl_->env->DisableTelemetryEvents();
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("detector", "ORT 环境初始化失败: {}", e.what());
        impl_->env.reset();
        return false;
    } catch (...) {
        LOG_ERROR("detector", "ORT 环境初始化失败: 未知异常");
        impl_->env.reset();
        return false;
    }
}

bool Session::prepare_model(const std::string& path) {
    if (!impl_->env || path.empty()) return false;
    try {
        impl_->clear_prepared_model();
        impl_->model_sha256.clear();
        const auto model_path =
            std::filesystem::absolute(std::filesystem::u8path(path));
        if (!std::filesystem::is_regular_file(model_path)) {
            LOG_ERROR("detector", "模型文件不存在: {}", path);
            return false;
        }
        auto snapshot = std::make_unique<ModelFileSnapshot>(model_path);
        impl_->model_sha256 = snapshot->sha256();
        impl_->prepared_model_path = model_path;
        impl_->prepared_model_snapshot = std::move(snapshot);
        LOG_INFO("detector", "模型 SHA-256 前缀: {}",
                 detector::detail::sha256_prefix(impl_->model_sha256));
        return true;
    } catch (const std::exception& e) {
        impl_->clear_prepared_model();
        impl_->model_sha256.clear();
        LOG_ERROR("detector", "模型快照准备失败: {}", e.what());
        return false;
    } catch (...) {
        impl_->clear_prepared_model();
        impl_->model_sha256.clear();
        LOG_ERROR("detector", "模型快照准备失败: 未知异常");
        return false;
    }
}

bool Session::setup_options(const DetectorConfig& cfg) {
    if (!impl_->env || cfg.device_id < 0) return false;

    try {
        auto& options = impl_->opts;
        if (cfg.intra_threads > 0) options.SetIntraOpNumThreads(cfg.intra_threads);
        // inter_threads 仅为旧配置源码兼容保留。当前执行模式固定为顺序，
        // 设置 inter-op 线程池没有调度收益，反而会让线程清单与实际行为不符。
        options.SetGraphOptimizationLevel(
            cfg.enable_graph_opt ? ORT_ENABLE_ALL : ORT_DISABLE_ALL);
        if (cfg.enable_ort_profiling) {
            const auto requested_prefix = std::filesystem::absolute(
                std::filesystem::u8path(cfg.ort_profile_prefix));
            const auto parent = requested_prefix.parent_path();
            std::error_code directory_error;
            if (!parent.empty()) {
                std::filesystem::create_directories(
                    parent, directory_error);
            }
            if (directory_error ||
                (!parent.empty() &&
                 !std::filesystem::is_directory(parent))) {
                LOG_ERROR("detector", "ORT profiling 目录创建失败: {}",
                          cfg.ort_profile_prefix);
                return false;
            }
            options.EnableProfiling(requested_prefix.c_str());
            impl_->profiling_enabled = true;
            impl_->profiling_ended = false;
        }

        const auto providers = Ort::GetAvailableProviders();
        const bool has_cuda = provider_available(
            providers, "CUDAExecutionProvider");
        const bool has_tensorrt = provider_available(
            providers, "TensorrtExecutionProvider");
        const bool has_directml = provider_available(
            providers, "DmlExecutionProvider");
        const bool has_openvino = provider_available(
            providers, "OpenVINOExecutionProvider");
        impl_->gpu_preprocess_requested = cfg.enable_gpu_preprocess;

        if (cfg.backend == BackendType::TENSORRT && has_tensorrt &&
            cfg.enable_trt_cuda_graph) {
#if XEN_HAS_CUDA_RUNTIME
            impl_->device_id = cfg.device_id;
            const cudaError_t set_device_result = cudaSetDevice(cfg.device_id);
            if (set_device_result != cudaSuccess) {
                LOG_ERROR("detector", "CUDA 设备选择失败: {}",
                          cudaGetErrorString(set_device_result));
                return false;
            }
            const cudaError_t stream_result = cudaStreamCreateWithFlags(
                &impl_->compute_stream, cudaStreamNonBlocking);
            if (stream_result != cudaSuccess) {
                LOG_ERROR("detector", "CUDA stream 创建失败: {}",
                          cudaGetErrorString(stream_result));
                impl_->compute_stream = nullptr;
                return false;
            }
            cudaEvent_t* events[] = {
                &impl_->h2d_started,
                &impl_->h2d_finished,
                &impl_->preprocess_finished,
                &impl_->execution_finished,
                &impl_->d2h_finished,
            };
            for (cudaEvent_t* event : events) {
                const cudaError_t event_result = cudaEventCreate(event);
                if (event_result != cudaSuccess) {
                    LOG_ERROR("detector", "CUDA timing event 创建失败: {}",
                              cudaGetErrorString(event_result));
                    return false;
                }
            }
#else
            LOG_ERROR("detector", "当前构建未链接 CUDA Runtime，无法启用 CUDA Graph");
            return false;
#endif
        }

        const auto append_cuda = [&]() {
            OrtCUDAProviderOptionsV2* raw_options = nullptr;
            Ort::ThrowOnError(
                Ort::GetApi().CreateCUDAProviderOptions(&raw_options));
            const auto release = [](OrtCUDAProviderOptionsV2* value) {
                if (value) Ort::GetApi().ReleaseCUDAProviderOptions(value);
            };
            std::unique_ptr<OrtCUDAProviderOptionsV2, decltype(release)>
                cuda_options(raw_options, release);

            const std::string device_id = std::to_string(cfg.device_id);
            const char* keys[] = {"device_id"};
            const char* values[] = {device_id.c_str()};
            Ort::ThrowOnError(Ort::GetApi().UpdateCUDAProviderOptions(
                cuda_options.get(), keys, values, 1));
#if XEN_HAS_CUDA_RUNTIME
            if (impl_->compute_stream) {
                Ort::ThrowOnError(
                    Ort::GetApi().UpdateCUDAProviderOptionsWithValue(
                        cuda_options.get(), "user_compute_stream",
                        impl_->compute_stream));
            }
#endif
            options.AppendExecutionProvider_CUDA_V2(*cuda_options);
        };

        if (cfg.backend == BackendType::TENSORRT) {
            if (has_tensorrt) {
                OrtTensorRTProviderOptionsV2* raw_options = nullptr;
                Ort::ThrowOnError(
                    Ort::GetApi().CreateTensorRTProviderOptions(&raw_options));
                const auto release = [](OrtTensorRTProviderOptionsV2* value) {
                    if (value) Ort::GetApi().ReleaseTensorRTProviderOptions(value);
                };
                std::unique_ptr<OrtTensorRTProviderOptionsV2, decltype(release)>
                    tensorrt_options(raw_options, release);

                std::string cache_path;
                if (cfg.enable_trt_engine_cache ||
                    cfg.enable_trt_timing_cache) {
                    const auto requested_path =
                        std::filesystem::u8path(cfg.trt_cache_path);
                    std::error_code error;
                    std::filesystem::create_directories(
                        requested_path, error);
                    if (error ||
                        !std::filesystem::is_directory(requested_path)) {
                        LOG_ERROR("detector", "TensorRT 缓存目录创建失败: {}",
                                  cfg.trt_cache_path);
                        return false;
                    }
                    // Provider V2 接口接收窄字符串。absolute() 同时固定相对路径
                    // 的解析位置，避免运行期间工作目录变化后读写不同缓存目录。
                    cache_path = std::filesystem::absolute(
                        requested_path).string();
                }

                std::string engine_cache_prefix;
                if (cfg.enable_trt_engine_cache) {
                    if (impl_->model_sha256.empty() && !cfg.model_path.empty()) {
                        if (!prepare_model(cfg.model_path)) {
                            return false;
                        }
                    }
                    engine_cache_prefix =
                        detector::detail::trt_engine_cache_prefix_from_sha256(
                            impl_->model_sha256);
                    if (engine_cache_prefix.empty()) {
                        LOG_ERROR("detector",
                                  "TensorRT 引擎缓存已启用，但模型 SHA-256 不可用或格式非法");
                        impl_->clear_prepared_model();
                        return false;
                    }
                }

                const std::string device_id = std::to_string(cfg.device_id);
                std::vector<const char*> keys = {
                    "device_id",
                    "trt_fp16_enable",
                    "trt_engine_cache_enable",
                    "trt_engine_cache_path",
                    "trt_timing_cache_enable",
                    "trt_timing_cache_path",
                    "trt_cuda_graph_enable",
                };
                std::vector<const char*> values = {
                    device_id.c_str(),
                    cfg.enable_fp16 ? "1" : "0",
                    cfg.enable_trt_engine_cache ? "1" : "0",
                    cache_path.c_str(),
                    cfg.enable_trt_timing_cache ? "1" : "0",
                    cache_path.c_str(),
                    cfg.enable_trt_cuda_graph ? "1" : "0",
                };
                if (cfg.enable_trt_engine_cache) {
                    keys.push_back("trt_engine_cache_prefix");
                    values.push_back(engine_cache_prefix.c_str());
                }
                Ort::ThrowOnError(Ort::GetApi().UpdateTensorRTProviderOptions(
                    tensorrt_options.get(), keys.data(), values.data(),
                    keys.size()));
#if XEN_HAS_CUDA_RUNTIME
                if (impl_->compute_stream) {
                    Ort::ThrowOnError(
                        Ort::GetApi().UpdateTensorRTProviderOptionsWithValue(
                            tensorrt_options.get(), "user_compute_stream",
                            impl_->compute_stream));
                }
#endif
                options.AppendExecutionProvider_TensorRT_V2(*tensorrt_options);
                impl_->active_provider = "TensorrtExecutionProvider";
                impl_->device_id = cfg.device_id;
                impl_->use_cuda_graph = cfg.enable_trt_cuda_graph;
                if (!cache_path.empty()) {
                    LOG_INFO("detector", "TensorRT 缓存目录: {}, 引擎缓存前缀: {}",
                             cache_path,
                             engine_cache_prefix.empty() ? "未启用" : engine_cache_prefix);
                }
                LOG_INFO("detector", "TensorRT CUDA Graph: {}",
                         cfg.enable_trt_cuda_graph ? "启用" : "关闭");
            }

            // TensorRT 官方建议继续注册 CUDA，让 TRT 不支持的节点落到 CUDA，
            // 最后才由 ORT 内置 CPU Provider 兜底。
            if (has_cuda) {
                append_cuda();
                if (!has_tensorrt) {
                    impl_->active_provider = "CUDAExecutionProvider";
                    LOG_WARN("detector", "TensorRT EP 不可用，降级到 CUDA EP");
                }
            } else if (!has_tensorrt) {
                impl_->active_provider = "CPUExecutionProvider";
                LOG_WARN("detector", "TensorRT/CUDA EP 均不可用，降级到 CPU EP");
            }
            return true;
        }

        if (cfg.backend == BackendType::CUDA) {
            if (has_cuda) {
                append_cuda();
                impl_->active_provider = "CUDAExecutionProvider";
            } else {
                impl_->active_provider = "CPUExecutionProvider";
                LOG_WARN("detector", "CUDA EP 不可用，降级到 CPU EP");
            }
            return true;
        }

        if (cfg.backend == BackendType::DIRECTML) {
            // DirectML 不支持 memory pattern 和并行执行；缺少任一设置都会在
            // 创建 Session 时失败或产生不受支持的运行方式。
            options.DisableMemPattern();
            options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            // “已追加 DML Provider”不代表所有节点都由 DML 执行。显式禁用
            // CPU EP 后备，任何不受支持节点都会让 Session 创建失败，避免把
            // 混合执行误报为严格 DirectML 推理。
            options.AddConfigEntry(
                kOrtSessionOptionsDisableCPUEPFallback, "1");
#if XEN_HAS_DIRECTML_INTEROP
            if (has_directml) {
                const OrtDmlApi* dml_api = nullptr;
                Ort::ThrowOnError(Ort::GetApi().GetExecutionProviderApi(
                    "DML", ORT_API_VERSION,
                    reinterpret_cast<const void**>(&dml_api)));
                if (!dml_api) {
                    LOG_ERROR("detector", "ORT 未返回 DirectML Provider API");
                    return false;
                }
                Ort::ThrowOnError(
                    dml_api->SessionOptionsAppendExecutionProvider_DML(
                        options, cfg.device_id));
                ID3D12CommandQueue* command_queue = nullptr;
                Ort::ThrowOnError(dml_api->GetDMLCommandQueue(
                    options, &command_queue));
                if (!command_queue) {
                    LOG_ERROR("detector", "ORT 未返回 DirectML command queue");
                    return false;
                }
                // GetDMLCommandQueue 返回借用指针。ComPtr 立即 AddRef，确保预处理
                // 命令与 SessionOptions/Session 的内部工厂寿命不发生隐式耦合。
                impl_->dml_api = dml_api;
                impl_->dml_command_queue = command_queue;
                impl_->device_id = cfg.device_id;
                impl_->active_provider = "DmlExecutionProvider";
            } else {
                LOG_ERROR("detector", "DirectML EP 不可用，拒绝静默降级到 CPU EP");
                return false;
            }
#else
            (void)has_directml;
            LOG_ERROR("detector", "当前 ORT SDK 不含 DirectML 工厂，无法执行 DML 推理");
            return false;
#endif
            return true;
        }

        if (cfg.backend == BackendType::OPENVINO) {
            // OpenVINO 自身会针对目标硬件完成图优化；官方建议禁用 ORT 高层
            // 图优化，避免先改写图后限制 OpenVINO 的融合空间。
            options.SetGraphOptimizationLevel(ORT_DISABLE_ALL);
            // OpenVINO 的 subgraph partition 不等于全图执行。严格关闭 ORT CPU
            // EP 后备，任何未被 OpenVINO 接管的节点都让 Session 创建失败。
            options.AddConfigEntry(
                kOrtSessionOptionsDisableCPUEPFallback, "1");
#if XEN_HAS_OPENVINO_PROVIDER
            if (!has_openvino) {
                LOG_ERROR(
                    "detector",
                    "OpenVINO EP 不可用，拒绝静默降级到 ORT CPU EP");
                return false;
            }

            const std::string base_device =
                OpenVinoDeviceName(cfg.openvino_device);
            if (base_device == "UNKNOWN") {
                LOG_ERROR("detector", "OpenVINO 设备类型非法");
                return false;
            }
            std::string device_type = base_device;
            if (cfg.openvino_device == OpenVinoDevice::GPU &&
                cfg.device_id > 0) {
                device_type += "." + std::to_string(cfg.device_id);
            }

            // 项目是单 Session、单推理消费者的低延迟链路。通过当前 V2
            // load_config 接口固定 LATENCY，CPU/GPU 再限制为单 stream，避免
            // 使用已弃用的 precision/num_streams 顶层选项。NPU 插件没有
            // 稳定的 NUM_STREAMS 契约，因此不向它注入未经验证的设备属性。
            const std::string load_config =
                std::string("{\"") + base_device +
                (cfg.openvino_device == OpenVinoDevice::NPU
                    ? "\":{\"PERFORMANCE_HINT\":\"LATENCY\"}}"
                    : "\":{\"PERFORMANCE_HINT\":\"LATENCY\","
                      "\"NUM_STREAMS\":\"1\"}}");
            const std::unordered_map<std::string, std::string>
                openvino_options{
                    {"device_type", device_type},
                    {"load_config", load_config},
                };
            options.AppendExecutionProvider_OpenVINO_V2(
                openvino_options);
            impl_->active_provider = "OpenVINOExecutionProvider";
            impl_->device_id = cfg.device_id;
            LOG_INFO("detector", "OpenVINO 目标设备: {}", device_type);
#else
            (void)has_openvino;
            LOG_ERROR(
                "detector",
                "当前 ORT SDK 不含 OpenVINO Provider，无法执行 OpenVINO 推理");
            return false;
#endif
            return true;
        }

        impl_->active_provider = "CPUExecutionProvider";
        return true;
    } catch (const std::exception& e) {
        impl_->clear_prepared_model();
        LOG_ERROR("detector", "ORT EP 配置失败: {}", e.what());
        return false;
    } catch (...) {
        impl_->clear_prepared_model();
        LOG_ERROR("detector", "ORT EP 配置失败: 未知异常");
        return false;
    }
}

const std::string& Session::model_sha256() const noexcept {
    return impl_->model_sha256;
}

bool Session::load(const std::string& path) {
    if (!impl_->env || path.empty()) return false;

    auto staged_snapshot = std::move(impl_->prepared_model_snapshot);
    const auto staged_path = std::move(impl_->prepared_model_path);
    impl_->clear_prepared_model();

    try {
        impl_->clear_execution_buffers();
        impl_->session.reset();
        impl_->model_sha256.clear();
        const auto model_path = std::filesystem::absolute(std::filesystem::u8path(path));
        std::unique_ptr<ModelFileSnapshot> model;
        if (staged_snapshot && staged_path == model_path) {
            model = std::move(staged_snapshot);
        } else {
            staged_snapshot.reset();
            if (!std::filesystem::is_regular_file(model_path)) {
                LOG_ERROR("detector", "模型文件不存在: {}", path);
                return false;
            }
            model = std::make_unique<ModelFileSnapshot>(model_path);
        }

        {
            const auto directory = xen::filesystem_detail::path_utf8(model_path.parent_path());
            impl_->opts.AddConfigEntry(
                kOrtSessionOptionsModelExternalInitializersFileFolderPath, directory.c_str());
            const ScopedModelLoadLocale locale;
            impl_->session = std::make_unique<Ort::Session>(
                *impl_->env, model->data(), model->size(), impl_->opts);
            impl_->model_sha256 = model->sha256();
        }

        const size_t input_count = impl_->session->GetInputCount();
        const size_t output_count = impl_->session->GetOutputCount();
        if (input_count != 1 || output_count == 0) {
            LOG_ERROR("detector", "仅支持单输入且至少单输出模型，实际 inputs={}, outputs={}",
                      input_count, output_count);
            impl_->clear_execution_buffers();
            impl_->session.reset();
            return false;
        }

        Ort::AllocatorWithDefaultOptions allocator;
        impl_->input_names_allocated.clear();
        impl_->input_names.clear();
        impl_->output_names_allocated.clear();
        impl_->output_names.clear();
        impl_->input_names_allocated.reserve(input_count);
        impl_->input_names.reserve(input_count);
        impl_->output_names_allocated.reserve(output_count);
        impl_->output_names.reserve(output_count);

        for (size_t i = 0; i < input_count; ++i) {
            impl_->input_names_allocated.push_back(
                impl_->session->GetInputNameAllocated(i, allocator));
            impl_->input_names.push_back(
                impl_->input_names_allocated.back().get());
        }
        for (size_t i = 0; i < output_count; ++i) {
            impl_->output_names_allocated.push_back(
                impl_->session->GetOutputNameAllocated(i, allocator));
            impl_->output_names.push_back(
                impl_->output_names_allocated.back().get());
        }

        // Tensor 信息是 TypeInfo 的借用视图；owner 必须覆盖 shape/type 复制。
        const auto input_type_info = impl_->session->GetInputTypeInfo(0);
        const auto tensor_info = input_type_info.GetTensorTypeAndShapeInfo();
        impl_->input_shape = tensor_info.GetShape();
        impl_->input_type = tensor_info.GetElementType();

        impl_->output_values.clear();
        impl_->device_output_values.clear();
        impl_->output_shapes.clear();
        impl_->output_types.clear();
        impl_->output_shapes.reserve(output_count);
        impl_->output_types.reserve(output_count);
        for (size_t i = 0; i < output_count; ++i) {
            const auto output_type_info = impl_->session->GetOutputTypeInfo(i);
            const auto output_info = output_type_info.GetTensorTypeAndShapeInfo();
            impl_->output_shapes.push_back(output_info.GetShape());
            impl_->output_types.push_back(output_info.GetElementType());
        }

#if XEN_HAS_DIRECTML_INTEROP
        if (impl_->active_provider == "DmlExecutionProvider" &&
            impl_->dml_api && impl_->dml_command_queue) {
            const bool static_input = impl_->input_type ==
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
                impl_->input_shape.size() == 4 &&
                impl_->input_shape[0] == 1 &&
                impl_->input_shape[1] == 3 &&
                impl_->input_shape[2] > 0 && impl_->input_shape[3] > 0 &&
                impl_->input_shape[2] <=
                    static_cast<int64_t>(std::numeric_limits<int>::max()) &&
                impl_->input_shape[3] <=
                    static_cast<int64_t>(std::numeric_limits<int>::max());
            const bool static_outputs = std::all_of(
                impl_->output_shapes.begin(), impl_->output_shapes.end(),
                [](const std::vector<int64_t>& shape) {
                    return !shape.empty() &&
                        std::all_of(shape.begin(), shape.end(),
                            [](int64_t dimension) { return dimension > 0; });
                });
            if (static_input && static_outputs) {
                auto preprocessor = std::make_unique<DmlPreprocessor>();
                if (preprocessor->init(
                        impl_->dml_api, impl_->dml_command_queue.Get(),
                        impl_->device_id,
                        static_cast<int>(impl_->input_shape[3]),
                        static_cast<int>(impl_->input_shape[2]))) {
                    impl_->dml_memory = std::make_unique<Ort::MemoryInfo>(
                        "DML", OrtDeviceAllocator, impl_->device_id,
                        OrtMemTypeDefault);
                    impl_->dml_input_value = Ort::Value::CreateTensor(
                        *impl_->dml_memory, preprocessor->dml_allocation(),
                        preprocessor->tensor_bytes(),
                        impl_->input_shape.data(), impl_->input_shape.size(),
                        impl_->input_type);
                    impl_->dml_output_values.reserve(output_count);
                    for (size_t i = 0; i < output_count; ++i) {
                        impl_->dml_output_values.push_back(
                            Ort::Value::CreateTensor(
                                allocator, impl_->output_shapes[i].data(),
                                impl_->output_shapes[i].size(),
                                impl_->output_types[i]));
                    }
                    impl_->dml_io_binding =
                        std::make_unique<Ort::IoBinding>(*impl_->session);
                    impl_->dml_io_binding->BindInput(
                        impl_->input_names[0], impl_->dml_input_value);
                    for (size_t i = 0; i < output_count; ++i) {
                        impl_->dml_io_binding->BindOutput(
                            impl_->output_names[i],
                            impl_->dml_output_values[i]);
                    }
                    impl_->dml_preprocessor = std::move(preprocessor);
                    LOG_INFO(
                        "detector",
                        "DirectML D3D11 输入工作区已启用: tensor={} bytes",
                        impl_->dml_preprocessor->tensor_bytes());
                } else {
                    LOG_WARN(
                        "detector",
                        "DirectML D3D11 输入工作区初始化失败，保留 CPU 输入路径: {}",
                        preprocessor->last_error());
                }
            } else {
                LOG_WARN(
                    "detector",
                    "DirectML D3D11 输入仅支持静态 [1,3,H,W] float32 和静态输出");
            }
        }
#endif

        if (impl_->use_cuda_graph) {
            // CUDA Graph 只重放设备侧工作。输入必须在每帧捕获外显式复制到稳定
            // 的 CUDA 缓冲区，输出也必须从固定设备地址复制回 CPU；只固定 CPU
            // OrtValue 会导致重放首次输入，产生“耗时很低但结果恒定”的错误。
            const bool static_input = !impl_->input_shape.empty() &&
                std::all_of(impl_->input_shape.begin(), impl_->input_shape.end(),
                            [](int64_t dimension) { return dimension > 0; });
            if (!static_input) {
                LOG_ERROR("detector", "TensorRT CUDA Graph 要求静态输入形状");
                impl_->clear_execution_buffers();
                impl_->session.reset();
                return false;
            }

#if XEN_HAS_CUDA_RUNTIME
            const cudaError_t set_device_result =
                cudaSetDevice(impl_->device_id);
            if (set_device_result != cudaSuccess) {
                LOG_ERROR("detector", "CUDA 设备选择失败: {}",
                          cudaGetErrorString(set_device_result));
                impl_->clear_execution_buffers();
                impl_->session.reset();
                return false;
            }
#else
            LOG_ERROR("detector", "当前构建未链接 CUDA Runtime，无法启用 CUDA Graph");
            impl_->clear_execution_buffers();
            impl_->session.reset();
            return false;
#endif

            impl_->device_memory = std::make_unique<Ort::MemoryInfo>(
                "Cuda", OrtDeviceAllocator, impl_->device_id,
                OrtMemTypeDefault);
            impl_->device_allocator = std::make_unique<Ort::Allocator>(
                *impl_->session, *impl_->device_memory);
            impl_->device_input_value = Ort::Value::CreateTensor(
                *impl_->device_allocator,
                impl_->input_shape.data(), impl_->input_shape.size(),
                impl_->input_type);

#if XEN_HAS_CUDA_RUNTIME
            const bool gpu_preprocess_shape_supported =
                impl_->input_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
                impl_->input_shape.size() == 4 &&
                impl_->input_shape[0] == 1 &&
                impl_->input_shape[1] == 3 &&
                impl_->input_shape[2] <=
                    static_cast<int64_t>(std::numeric_limits<int>::max()) &&
                impl_->input_shape[3] <=
                    static_cast<int64_t>(std::numeric_limits<int>::max());
            if (impl_->gpu_preprocess_requested &&
                gpu_preprocess_shape_supported) {
                auto preprocessor = std::make_unique<CudaPreprocessor>();
                if (!preprocessor->init(
                        impl_->device_id,
                        static_cast<int>(impl_->input_shape[3]),
                        static_cast<int>(impl_->input_shape[2]))) {
                    LOG_WARN(
                        "detector",
                        "CUDA 前处理工作区初始化失败，回退 CPU 前处理: {}",
                        cudaGetErrorString(preprocessor->last_error()));
                } else {
                    impl_->gpu_preprocessor = std::move(preprocessor);
                    LOG_INFO(
                        "detector",
                        "CUDA 前处理已启用: pinned/device staging={} bytes",
                        impl_->gpu_preprocessor->upload_bytes());
                }
            } else if (impl_->gpu_preprocess_requested) {
                LOG_WARN(
                    "detector",
                    "CUDA 前处理仅支持静态 [1,3,H,W] float32 输入，回退 CPU 前处理");
            }
#endif

            impl_->output_values.reserve(output_count);
            impl_->device_output_values.reserve(output_count);
#if XEN_HAS_CUDA_RUNTIME
            impl_->pinned_output_memory = std::make_unique<Ort::MemoryInfo>(
                Ort::MemoryInfo::CreateCpu(
                    OrtDeviceAllocator, OrtMemTypeDefault));
            impl_->pinned_output_buffers.reserve(output_count);
#endif
            for (size_t i = 0; i < output_count; ++i) {
                const auto& output_shape = impl_->output_shapes[i];
                const bool static_shape = !output_shape.empty() &&
                    std::all_of(output_shape.begin(), output_shape.end(),
                                [](int64_t dimension) { return dimension > 0; });
                if (!static_shape) {
                    LOG_ERROR("detector",
                              "TensorRT CUDA Graph 要求静态输出形状，输出索引={}", i);
                    impl_->clear_execution_buffers();
                    impl_->session.reset();
                    return false;
                }
                Ort::Value device_output = Ort::Value::CreateTensor(
                    *impl_->device_allocator,
                    output_shape.data(), output_shape.size(),
                    impl_->output_types[i]);
#if XEN_HAS_CUDA_RUNTIME
                const size_t output_bytes =
                    device_output.GetTensorSizeInBytes();
                void* raw_output = nullptr;
                const cudaError_t allocation_result = cudaMallocHost(
                    &raw_output, output_bytes);
                if (allocation_result != cudaSuccess) {
                    LOG_ERROR(
                        "detector",
                        "CUDA page-locked 输出缓冲分配失败: output={}, bytes={}, error={}",
                        i, output_bytes,
                        cudaGetErrorString(allocation_result));
                    impl_->clear_execution_buffers();
                    impl_->session.reset();
                    return false;
                }
                CudaPinnedHostBuffer pinned_output(
                    static_cast<unsigned char*>(raw_output),
                    CudaHostMemoryDeleter{});
                Ort::Value host_output = Ort::Value::CreateTensor(
                    *impl_->pinned_output_memory,
                    pinned_output.get(), output_bytes,
                    output_shape.data(), output_shape.size(),
                    impl_->output_types[i]);
                // OrtValue 只借用 host backing；owner 在它之后入栈、在它之后释放，
                // 保证跨帧复用期间地址稳定且只由 cudaFreeHost 回收。
                impl_->output_values.push_back(std::move(host_output));
                impl_->pinned_output_buffers.push_back(
                    std::move(pinned_output));
#else
                impl_->output_values.push_back(Ort::Value::CreateTensor(
                    allocator, output_shape.data(), output_shape.size(),
                    impl_->output_types[i]));
#endif
                impl_->device_output_values.push_back(
                    std::move(device_output));
            }

            impl_->io_binding = std::make_unique<Ort::IoBinding>(*impl_->session);
            impl_->io_binding->BindInput(
                impl_->input_names[0], impl_->device_input_value);
            for (size_t i = 0; i < output_count; ++i) {
                impl_->io_binding->BindOutput(
                    impl_->output_names[i], impl_->device_output_values[i]);
            }
        }
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("detector", "模型加载失败: {}", e.what());
        impl_->clear_execution_buffers();
        impl_->session.reset();
        return false;
    } catch (...) {
        LOG_ERROR("detector", "模型加载失败: 未知异常");
        impl_->clear_execution_buffers();
        impl_->session.reset();
        return false;
    }
}

const std::vector<Ort::Value>* Session::run_cuda_graph(
        const void* host_input,
        size_t host_input_bytes,
        CudaGraphInput input_source,
        void* d3d11_texture,
        int d3d11_width,
        int d3d11_height,
        std::mutex* d3d11_synchronization,
        SessionRunProfile& profile) {
#if XEN_HAS_CUDA_RUNTIME
    const bool gpu_preprocessed =
        input_source != CudaGraphInput::HOST_FLOAT;
    const bool d3d11_interop =
        input_source == CudaGraphInput::D3D11_BGRA8;
    profile.explicit_device_copy = true;
    profile.gpu_preprocess = gpu_preprocessed;
    profile.d3d11_cuda_interop = d3d11_interop;

    const cudaError_t set_device_result = cudaSetDevice(impl_->device_id);
    if (set_device_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA 设备选择失败: {}",
                  cudaGetErrorString(set_device_result));
        return nullptr;
    }
    if (!impl_->compute_stream) {
        LOG_DEBUG("detector", "TensorRT CUDA Graph 缺少 user compute stream");
        return nullptr;
    }

    struct PendingWorkGuard {
        cudaStream_t stream = nullptr;
        bool work_queued = false;

        ~PendingWorkGuard() noexcept {
            // pinned staging 只有在 H2D 完成后才能由下一帧覆写。若 event 记录、
            // Provider Run 或后续复制中途失败，返回前收敛已经入队的工作。
            if (work_queued && stream) {
                (void)cudaStreamSynchronize(stream);
            }
        }

        void dismiss() noexcept {
            work_queued = false;
        }
    } pending_work{impl_->compute_stream};

    const cudaError_t h2d_event_result = cudaEventRecord(
        impl_->h2d_started, impl_->compute_stream);
    if (h2d_event_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA H2D timing event 记录失败: {}",
                  cudaGetErrorString(h2d_event_result));
        return nullptr;
    }

    if (input_source == CudaGraphInput::STAGED_BGR) {
        if (!impl_->gpu_preprocessor ||
            !impl_->gpu_preprocessor->enqueue_upload(impl_->compute_stream)) {
            const cudaError_t error = impl_->gpu_preprocessor
                ? impl_->gpu_preprocessor->last_error()
                : cudaErrorInvalidValue;
            LOG_DEBUG("detector", "CUDA uint8 输入复制入队失败: {}",
                      cudaGetErrorString(error));
            return nullptr;
        }
        profile.input_upload_bytes = static_cast<std::uint64_t>(
            impl_->gpu_preprocessor->upload_bytes());
        pending_work.work_queued = true;
    } else if (input_source == CudaGraphInput::D3D11_BGRA8) {
        if (!impl_->gpu_preprocessor ||
            !d3d11_synchronization ||
            !impl_->gpu_preprocessor->enqueue_d3d11_bgra(
                d3d11_texture, d3d11_width, d3d11_height,
                *d3d11_synchronization,
                impl_->compute_stream)) {
            const cudaError_t error = impl_->gpu_preprocessor
                ? impl_->gpu_preprocessor->last_error()
                : cudaErrorInvalidValue;
            LOG_DEBUG("detector", "D3D11/CUDA 输入映射失败: {}",
                      cudaGetErrorString(error));
            return nullptr;
        }
        profile.input_device_copy_bytes = static_cast<std::uint64_t>(
            impl_->gpu_preprocessor->d3d11_copy_bytes());
        pending_work.work_queued = true;
    } else {
        if (!host_input || host_input_bytes == 0) return nullptr;
        const cudaError_t input_copy_result = cudaMemcpyAsync(
            impl_->device_input_value.GetTensorMutableRawData(),
            host_input, host_input_bytes,
            cudaMemcpyHostToDevice, impl_->compute_stream);
        if (input_copy_result != cudaSuccess) {
            LOG_DEBUG("detector", "CUDA float 输入复制入队失败: {}",
                      cudaGetErrorString(input_copy_result));
            return nullptr;
        }
        profile.input_upload_bytes = static_cast<std::uint64_t>(
            host_input_bytes);
        pending_work.work_queued = true;
    }

    const cudaError_t h2d_finished_result = cudaEventRecord(
        impl_->h2d_finished, impl_->compute_stream);
    if (h2d_finished_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA H2D 完成 event 记录失败: {}",
                  cudaGetErrorString(h2d_finished_result));
        return nullptr;
    }

    cudaEvent_t execution_started = impl_->h2d_finished;
    if (gpu_preprocessed) {
        const bool convert_enqueued = d3d11_interop
            ? impl_->gpu_preprocessor->enqueue_convert_bgra(
                  static_cast<float*>(
                      impl_->device_input_value.GetTensorMutableRawData()),
                  impl_->compute_stream)
            : impl_->gpu_preprocessor->enqueue_convert(
                  static_cast<float*>(
                      impl_->device_input_value.GetTensorMutableRawData()),
                  impl_->compute_stream);
        if (!convert_enqueued) {
            LOG_DEBUG("detector", "CUDA 前处理 kernel 入队失败: {}",
                      cudaGetErrorString(
                          impl_->gpu_preprocessor->last_error()));
            return nullptr;
        }
        const cudaError_t preprocess_event_result = cudaEventRecord(
            impl_->preprocess_finished, impl_->compute_stream);
        if (preprocess_event_result != cudaSuccess) {
            LOG_DEBUG("detector", "CUDA 前处理 timing event 记录失败: {}",
                      cudaGetErrorString(preprocess_event_result));
            return nullptr;
        }
        execution_started = impl_->preprocess_finished;
    }

    impl_->session->Run(impl_->run_opts, *impl_->io_binding);
    const cudaError_t execution_event_result = cudaEventRecord(
        impl_->execution_finished, impl_->compute_stream);
    if (execution_event_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA Graph timing event 记录失败: {}",
                  cudaGetErrorString(execution_event_result));
        return nullptr;
    }

    for (size_t i = 0; i < impl_->output_values.size(); ++i) {
        const cudaError_t output_copy_result = cudaMemcpyAsync(
            impl_->output_values[i].GetTensorMutableRawData(),
            impl_->device_output_values[i].GetTensorRawData(),
            impl_->output_values[i].GetTensorSizeInBytes(),
            cudaMemcpyDeviceToHost, impl_->compute_stream);
        if (output_copy_result != cudaSuccess) {
            LOG_DEBUG("detector", "CUDA 输出复制入队失败: {}",
                      cudaGetErrorString(output_copy_result));
            return nullptr;
        }
    }
    const cudaError_t d2h_event_result = cudaEventRecord(
        impl_->d2h_finished, impl_->compute_stream);
    if (d2h_event_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA D2H timing event 记录失败: {}",
                  cudaGetErrorString(d2h_event_result));
        return nullptr;
    }
    // H2D、GPU 前处理、Graph 执行和 D2H 位于同一 stream，只在 CPU 即将
    // 读取输出前同步一次。复用 event 记录真实设备完成时间，不引入阶段间同步。
    const cudaError_t output_sync_result =
        cudaEventSynchronize(impl_->d2h_finished);
    if (output_sync_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA 输出复制失败: {}",
                  cudaGetErrorString(output_sync_result));
        return nullptr;
    }
    pending_work.dismiss();

    float h2d_ms = 0.0f;
    float gpu_preprocess_ms = 0.0f;
    float execution_ms = 0.0f;
    float d2h_ms = 0.0f;
    const cudaError_t h2d_timing_result = cudaEventElapsedTime(
        &h2d_ms, impl_->h2d_started, impl_->h2d_finished);
    const cudaError_t preprocess_timing_result = gpu_preprocessed
        ? cudaEventElapsedTime(
              &gpu_preprocess_ms,
              impl_->h2d_finished, impl_->preprocess_finished)
        : cudaSuccess;
    const cudaError_t execution_timing_result = cudaEventElapsedTime(
        &execution_ms, execution_started, impl_->execution_finished);
    const cudaError_t d2h_timing_result = cudaEventElapsedTime(
        &d2h_ms, impl_->execution_finished, impl_->d2h_finished);
    if (h2d_timing_result != cudaSuccess ||
        preprocess_timing_result != cudaSuccess ||
        execution_timing_result != cudaSuccess ||
        d2h_timing_result != cudaSuccess) {
        LOG_DEBUG("detector", "CUDA 分阶段耗时读取失败");
        return nullptr;
    }
    if (d3d11_interop) {
        profile.d3d11_to_cuda_ms = static_cast<double>(h2d_ms);
    } else {
        profile.h2d_ms = static_cast<double>(h2d_ms);
    }
    profile.gpu_preprocess_ms = static_cast<double>(gpu_preprocess_ms);
    profile.execution_ms = static_cast<double>(execution_ms);
    profile.d2h_ms = static_cast<double>(d2h_ms);
    return &impl_->output_values;
#else
    (void)host_input;
    (void)host_input_bytes;
    (void)input_source;
    (void)d3d11_texture;
    (void)d3d11_width;
    (void)d3d11_height;
    (void)d3d11_synchronization;
    (void)profile;
    return nullptr;
#endif
}

const std::vector<Ort::Value>* Session::run(
        Ort::Value& input, SessionRunProfile& profile) {
    using clock = std::chrono::steady_clock;
    using milliseconds = std::chrono::duration<double, std::milli>;

    profile = {};
    if (!impl_->session) return nullptr;
    try {
        if (impl_->use_cuda_graph) {
            return run_cuda_graph(
                input.GetTensorRawData(), input.GetTensorSizeInBytes(),
                CudaGraphInput::HOST_FLOAT, nullptr, 0, 0, nullptr, profile);
        }

        const auto execution_started = clock::now();
        impl_->output_values = impl_->session->Run(
            impl_->run_opts,
            impl_->input_names.data(), &input, 1,
            impl_->output_names.data(), impl_->output_names.size());
        const auto execution_finished = clock::now();
        profile.execution_ms = std::chrono::duration_cast<milliseconds>(
            execution_finished - execution_started).count();
        return &impl_->output_values;
    } catch (const std::exception& e) {
        // run() 只负责把异常转成空结果；热路径不打印 INFO 及以上日志。
        LOG_DEBUG("detector", "ORT 推理失败: {}", e.what());
        return nullptr;
    } catch (...) {
        LOG_DEBUG("detector", "ORT 推理失败: 未知异常");
        return nullptr;
    }
}

bool Session::gpu_preprocess_enabled() const noexcept {
#if XEN_HAS_CUDA_RUNTIME
    return impl_ && impl_->use_cuda_graph && impl_->gpu_preprocessor &&
           impl_->gpu_preprocessor->ready();
#else
    return false;
#endif
}

bool Session::stage_gpu_input(const cv::Mat& bgr_image) noexcept {
#if XEN_HAS_CUDA_RUNTIME
    return gpu_preprocess_enabled() &&
           impl_->gpu_preprocessor->stage(bgr_image);
#else
    (void)bgr_image;
    return false;
#endif
}

const std::vector<Ort::Value>* Session::run_gpu_preprocessed(
        SessionRunProfile& profile) {
    profile = {};
    if (!impl_->session || !gpu_preprocess_enabled()) return nullptr;
    try {
        return run_cuda_graph(
            nullptr, 0, CudaGraphInput::STAGED_BGR,
            nullptr, 0, 0, nullptr, profile);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "ORT GPU 前处理推理失败: {}", e.what());
        return nullptr;
    } catch (...) {
        LOG_DEBUG("detector", "ORT GPU 前处理推理失败: 未知异常");
        return nullptr;
    }
}

bool Session::d3d11_interop_enabled() const noexcept {
#if XEN_HAS_DIRECTML_INTEROP
    if (impl_ && impl_->active_provider == "DmlExecutionProvider") {
        return impl_->session && impl_->dml_preprocessor &&
               impl_->dml_io_binding && impl_->dml_input_value;
    }
#endif
    // D3D11 纹理入口严格复用 TensorRT CUDA Graph 的固定设备 I/O 和
    // GPU 前处理工作区；普通 CUDA EP/CPU 路径不允许隐式回退。
    return gpu_preprocess_enabled() && impl_ &&
           impl_->active_provider == "TensorrtExecutionProvider";
}

bool Session::prepare_d3d11_preprocessed(
        void* d3d11_texture,
        int width,
        int height,
        std::mutex& synchronization,
        void* shared_fence_handle) noexcept {
#if XEN_HAS_DIRECTML_INTEROP
    if (impl_ && impl_->active_provider == "DmlExecutionProvider") {
        (void)synchronization;
        return d3d11_interop_enabled() && d3d11_texture &&
               shared_fence_handle && width > 0 && height > 0 &&
               impl_->input_shape.size() == 4 &&
               width == impl_->input_shape[3] &&
               height == impl_->input_shape[2] &&
               impl_->dml_preprocessor->prepare(
                   d3d11_texture, shared_fence_handle);
    }
#endif
#if XEN_HAS_CUDA_RUNTIME
    (void)shared_fence_handle;
    return d3d11_interop_enabled() && d3d11_texture &&
           width > 0 && height > 0 &&
           impl_->gpu_preprocessor->register_d3d11_bgra(
               d3d11_texture, width, height, synchronization);
#else
    (void)d3d11_texture;
    (void)width;
    (void)height;
    (void)synchronization;
    (void)shared_fence_handle;
    return false;
#endif
}

const std::vector<Ort::Value>* Session::run_d3d11_preprocessed(
        void* d3d11_texture,
        int width,
        int height,
        std::mutex& synchronization,
        void* shared_fence_handle,
        std::uint64_t fence_value,
        SessionRunProfile& profile) {
    profile = {};
    if (!impl_->session || !d3d11_interop_enabled() ||
        !d3d11_texture || width <= 0 || height <= 0) {
        return nullptr;
    }
    try {
#if XEN_HAS_DIRECTML_INTEROP
        if (impl_->active_provider == "DmlExecutionProvider") {
            if (!shared_fence_handle || fence_value == 0 ||
                !impl_->dml_preprocessor->enqueue(
                    d3d11_texture, shared_fence_handle, fence_value,
                    synchronization)) {
                LOG_DEBUG(
                    "detector", "D3D11/DirectML 输入提交失败: {}",
                    impl_->dml_preprocessor
                        ? impl_->dml_preprocessor->last_error()
                        : std::string("预处理器不可用"));
                return nullptr;
            }
            try {
                const auto execution_started =
                    std::chrono::steady_clock::now();
                impl_->session->Run(
                    impl_->run_opts, *impl_->dml_io_binding);
                const auto execution_finished =
                    std::chrono::steady_clock::now();
                double d3d11_to_directml_ms = 0.0;
                if (!impl_->dml_preprocessor->complete_timing(
                        d3d11_to_directml_ms)) {
                    LOG_DEBUG(
                        "detector", "D3D11/DirectML GPU 时间读取失败: {}",
                        impl_->dml_preprocessor->last_error());
                    return nullptr;
                }
                profile.gpu_preprocess = true;
                profile.d3d11_directml_interop = true;
                profile.d3d11_to_directml_ms =
                    d3d11_to_directml_ms;
                profile.execution_ms =
                    std::chrono::duration<double, std::milli>(
                        execution_finished - execution_started).count();
                return &impl_->dml_output_values;
            } catch (...) {
                impl_->dml_preprocessor->abandon_pending();
                throw;
            }
        }
#else
        (void)shared_fence_handle;
        (void)fence_value;
#endif
        return run_cuda_graph(
            nullptr, 0, CudaGraphInput::D3D11_BGRA8,
            d3d11_texture, width, height, &synchronization, profile);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "ORT D3D11/CUDA 互操作推理失败: {}",
                  e.what());
        return nullptr;
    } catch (...) {
        LOG_DEBUG("detector", "ORT D3D11/CUDA 互操作推理失败: 未知异常");
        return nullptr;
    }
}

size_t Session::num_inputs() const {
    return impl_->input_names.size();
}

std::vector<int64_t> Session::input_shape() const {
    return impl_->input_shape;
}

ONNXTensorElementDataType Session::input_type() const {
    return impl_->input_type;
}

size_t Session::num_outputs() const {
    return impl_->output_names.size();
}

std::vector<int64_t> Session::output_shape(size_t index) const {
    return index < impl_->output_shapes.size()
        ? impl_->output_shapes[index]
        : std::vector<int64_t>{};
}

ONNXTensorElementDataType Session::output_type(size_t index) const {
    return index < impl_->output_types.size()
        ? impl_->output_types[index]
        : ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
}

const std::vector<const char*>& Session::output_names() const {
    return impl_->output_names;
}

Ort::MemoryInfo* Session::memory_info() {
    if (!impl_->memory) {
        try {
            impl_->memory = std::make_unique<Ort::MemoryInfo>(
                Ort::MemoryInfo::CreateCpu(
                    OrtArenaAllocator, OrtMemTypeDefault));
        } catch (...) {
            return nullptr;
        }
    }
    return impl_->memory.get();
}

std::string Session::metadata_value(const char* key) const {
    if (!impl_->session || !key || *key == '\0') return {};
    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto metadata = impl_->session->GetModelMetadata();
        auto value = metadata.LookupCustomMetadataMapAllocated(key, allocator);
        return value ? std::string(value.get()) : std::string{};
    } catch (...) {
        return {};
    }
}

bool Session::end_profiling(std::string& profile_path) noexcept {
    profile_path.clear();
    if (!impl_ || !impl_->session || !impl_->profiling_enabled ||
        impl_->profiling_ended) {
        return false;
    }
    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto generated = impl_->session->EndProfilingAllocated(allocator);
        if (!generated || generated.get()[0] == '\0') return false;
        profile_path = generated.get();
        impl_->profiling_ended = true;
        return true;
    } catch (const std::exception& exception) {
        LOG_ERROR("detector", "结束 ORT profiling 失败: {}",
                  exception.what());
        return false;
    } catch (...) {
        LOG_ERROR("detector", "结束 ORT profiling 失败: 未知异常");
        return false;
    }
}

const std::string& Session::active_provider() const noexcept {
    return impl_->active_provider;
}

} // namespace detector::detail
