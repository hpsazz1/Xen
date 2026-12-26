#include "detector/session_internal.h"

#include <clocale>
#include <exception>
#include <stdexcept>
#include <unordered_map>

namespace detector::detail {
namespace {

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

} // namespace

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


} // namespace detector::detail
