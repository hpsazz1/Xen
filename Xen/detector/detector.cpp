#include "detector/detector_internal.h"
#include "log/log.h"

#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using detector::detail::ModelTask;
using detector::detail::RequestedOutput;
} // namespace

const char* BackendName(BackendType backend) noexcept {
    switch (backend) {
        case BackendType::CUDA: return "CUDAExecutionProvider";
        case BackendType::TENSORRT: return "TensorrtExecutionProvider";
        case BackendType::DIRECTML: return "DmlExecutionProvider";
        case BackendType::OPENVINO: return "OpenVINOExecutionProvider";
        case BackendType::CPU: return "CPUExecutionProvider";
    }
    return "CPUExecutionProvider";
}

const char* OpenVinoDeviceName(OpenVinoDevice device) noexcept {
    switch (device) {
        case OpenVinoDevice::GPU: return "GPU";
        case OpenVinoDevice::CPU: return "CPU";
        case OpenVinoDevice::NPU: return "NPU";
    }
    return "UNKNOWN";
}

Detector::Detector(const DetectorConfig& config)
    : impl_(std::make_unique<Impl>()), config_(config) {}

Detector::~Detector() = default;

bool Detector::load() {
    try {
        auto candidate = std::make_unique<Impl>();
        if (!candidate->load(config_)) return false;
        impl_ = std::move(candidate);
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR("detector", "Detector::load() 失败: {}", e.what());
        return false;
    } catch (...) {
        LOG_ERROR("detector", "Detector::load() 失败: 未知异常");
        return false;
    }
}

bool Detector::loaded() const noexcept {
    return impl_ && impl_->loaded;
}

std::string Detector::model_sha256() const {
    return loaded() ? impl_->session.model_sha256() : std::string{};
}

std::string Detector::model_metadata(const char* key) const {
    return loaded() ? impl_->session.metadata_value(key) : std::string{};
}

void Detector::reset() {
    impl_ = std::make_unique<Impl>();
}

std::vector<Detection> Detector::detect(const cv::Mat& bgr_image) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (bgr_image.empty() || bgr_image.type() != CV_8UC3) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run(
            bgr_image, config_, RequestedOutput::BOXES, current_profile);
        impl_->set_profile(current_profile);
        if (impl_->model_task == ModelTask::POSE) {
            return std::move(result.pose.detections);
        }
        if (impl_->model_task == ModelTask::OBB) {
            return std::move(result.obb.detections);
        }
        return std::move(result.segmentation.detections);
    } catch (const std::exception& e) {
        // detect() 是推理热路径，只允许编译期可移除的 DEBUG/TRACE。
        LOG_DEBUG("detector", "Detector::detect() 失败: {}", e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::detect() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

SegmentationResult Detector::segment(const cv::Mat& bgr_image) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!segmentation_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    if (bgr_image.empty() || bgr_image.type() != CV_8UC3) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run(
            bgr_image, config_, RequestedOutput::SEGMENTATION,
            current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.segmentation);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::segment() 失败: {}", e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::segment() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

std::vector<Detection> Detector::detect_d3d11(
        const D3D11TextureFrame& frame) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    const bool directml_frame =
        impl_->active_provider == "DmlExecutionProvider";
    if (!frame.resource || !frame.synchronization ||
        (directml_frame &&
         (!frame.shared_fence || frame.fence_value == 0)) ||
        frame.width <= 0 || frame.height <= 0 ||
        frame.width != input_width() || frame.height != input_height()) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }
    if (!d3d11_interop_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run_d3d11(
            frame, config_, RequestedOutput::BOXES, current_profile);
        impl_->set_profile(current_profile);
        if (impl_->model_task == ModelTask::POSE) {
            return std::move(result.pose.detections);
        }
        if (impl_->model_task == ModelTask::OBB) {
            return std::move(result.obb.detections);
        }
        return std::move(result.segmentation.detections);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::detect_d3d11() 失败: {}",
                  e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::detect_d3d11() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

SegmentationResult Detector::segment_d3d11(
        const D3D11TextureFrame& frame) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!segmentation_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    const bool directml_frame =
        impl_->active_provider == "DmlExecutionProvider";
    if (!frame.resource || !frame.synchronization ||
        (directml_frame &&
         (!frame.shared_fence || frame.fence_value == 0)) ||
        frame.width <= 0 || frame.height <= 0 ||
        frame.width != input_width() || frame.height != input_height()) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }
    if (!d3d11_interop_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run_d3d11(
            frame, config_, RequestedOutput::SEGMENTATION,
            current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.segmentation);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::segment_d3d11() 失败: {}",
                  e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG(
            "detector", "Detector::segment_d3d11() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

bool Detector::segmentation_supported() const noexcept {
    return loaded() && impl_->model_task == ModelTask::SEGMENT;
}

PoseResult Detector::pose(const cv::Mat& bgr_image) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!pose_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    if (bgr_image.empty() || bgr_image.type() != CV_8UC3) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run(
            bgr_image, config_, RequestedOutput::POSE, current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.pose);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::pose() 失败: {}", e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::pose() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

PoseResult Detector::pose_d3d11(const D3D11TextureFrame& frame) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!pose_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    const bool directml_frame =
        impl_->active_provider == "DmlExecutionProvider";
    if (!frame.resource || !frame.synchronization ||
        (directml_frame &&
         (!frame.shared_fence || frame.fence_value == 0)) ||
        frame.width <= 0 || frame.height <= 0 ||
        frame.width != input_width() || frame.height != input_height()) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }
    if (!d3d11_interop_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run_d3d11(
            frame, config_, RequestedOutput::POSE, current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.pose);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::pose_d3d11() 失败: {}",
                  e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::pose_d3d11() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

bool Detector::pose_supported() const noexcept {
    return loaded() && impl_->model_task == ModelTask::POSE;
}

ObbResult Detector::obb(const cv::Mat& bgr_image) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!obb_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    if (bgr_image.empty() || bgr_image.type() != CV_8UC3) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run(
            bgr_image, config_, RequestedOutput::OBB, current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.obb);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::obb() 失败: {}", e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::obb() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

ObbResult Detector::obb_d3d11(const D3D11TextureFrame& frame) {
    InferenceProfile current_profile;
    if (!loaded()) {
        current_profile.status = DetectionStatus::NOT_LOADED;
        if (impl_) impl_->set_profile(current_profile);
        return {};
    }
    if (!obb_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_TASK;
        impl_->set_profile(current_profile);
        return {};
    }
    const bool directml_frame =
        impl_->active_provider == "DmlExecutionProvider";
    if (!frame.resource || !frame.synchronization ||
        (directml_frame &&
         (!frame.shared_fence || frame.fence_value == 0)) ||
        frame.width <= 0 || frame.height <= 0 ||
        frame.width != input_width() || frame.height != input_height()) {
        current_profile.status = DetectionStatus::INVALID_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }
    if (!d3d11_interop_supported()) {
        current_profile.status = DetectionStatus::UNSUPPORTED_INPUT;
        impl_->set_profile(current_profile);
        return {};
    }

    try {
        auto result = impl_->run_d3d11(
            frame, config_, RequestedOutput::OBB, current_profile);
        impl_->set_profile(current_profile);
        return std::move(result.obb);
    } catch (const std::exception& e) {
        LOG_DEBUG("detector", "Detector::obb_d3d11() 失败: {}",
                  e.what());
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    } catch (...) {
        LOG_DEBUG("detector", "Detector::obb_d3d11() 失败: 未知异常");
        current_profile.status = DetectionStatus::INFERENCE_FAILED;
        impl_->set_profile(current_profile);
        return {};
    }
}

bool Detector::obb_supported() const noexcept {
    return loaded() && impl_->model_task == ModelTask::OBB;
}

bool Detector::d3d11_interop_supported() const noexcept {
    return loaded() && impl_->session.d3d11_interop_enabled();
}

bool Detector::prepare_d3d11(
        const D3D11TextureFrame& frame) noexcept {
    if (!d3d11_interop_supported() || !frame.resource ||
        !frame.synchronization ||
        frame.width != input_width() || frame.height != input_height()) {
        return false;
    }
    try {
        return impl_->session.prepare_d3d11_preprocessed(
            frame.resource.get(), frame.width, frame.height,
            *frame.synchronization, frame.shared_fence.get());
    } catch (...) {
        return false;
    }
}

std::vector<std::vector<Detection>> Detector::detect_batch(
        const std::vector<cv::Mat>& bgr_images) {
    std::vector<std::vector<Detection>> results;
    results.reserve(bgr_images.size());
    for (const auto& image : bgr_images) {
        results.push_back(detect(image));
    }
    return results;
}

std::unique_ptr<Detector> Detector::clone() const {
    auto clone = std::make_unique<Detector>(config_);
    return clone->load() ? std::move(clone) : nullptr;
}

InferenceProfile Detector::profile() const noexcept {
    return impl_ ? impl_->profile() : InferenceProfile{};
}

bool Detector::end_profiling(std::string& profile_path) noexcept {
    profile_path.clear();
    return loaded() && impl_->session.end_profiling(profile_path);
}

std::string Detector::backend_name() const {
    return loaded() ? impl_->active_provider : BackendName(config_.backend);
}

int Detector::input_width() const noexcept {
    return impl_ ? static_cast<int>(impl_->width) : 0;
}

int Detector::input_height() const noexcept {
    return impl_ ? static_cast<int>(impl_->height) : 0;
}

std::vector<std::string> Detector::available_providers() {
    try {
        return Ort::GetAvailableProviders();
    } catch (...) {
        return {};
    }
}
