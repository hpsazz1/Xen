#include "detector/session_internal.h"

#include <exception>

namespace detector::detail {

Session::Session() : impl_(std::make_unique<Impl>()) {}
Session::~Session() = default;
Session::Session(Session&&) = default;
Session& Session::operator=(Session&&) = default;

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
