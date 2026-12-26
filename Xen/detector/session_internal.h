#ifndef XEN_DETECTOR_SESSION_INTERNAL_H
#define XEN_DETECTOR_SESSION_INTERNAL_H

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "detector/session.h"
#include "detector/model_file_snapshot_internal.h"
#include "detector/trt_cache_internal.h"

#include "log/log.h"
#include <onnxruntime_session_options_config_keys.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>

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
#ifdef ERROR
#undef ERROR
#endif
#endif

namespace detector::detail {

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


} // namespace detector::detail

#endif // XEN_DETECTOR_SESSION_INTERNAL_H
