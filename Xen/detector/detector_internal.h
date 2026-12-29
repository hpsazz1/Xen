#ifndef XEN_DETECTOR_DETECTOR_INTERNAL_H
#define XEN_DETECTOR_DETECTOR_INTERNAL_H

#include "detector/detector.h"
#include "detector/postprocess.h"
#include "detector/preprocess.h"
#include "detector/session.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace detector::detail {

enum class ModelTask {
    DETECT,
    SEGMENT,
    POSE,
    OBB,
};

enum class RequestedOutput {
    BOXES,
    SEGMENTATION,
    POSE,
    OBB,
};

struct TaskRunResult {
    SegmentationResult segmentation;
    PoseResult pose;
    ObbResult obb;
};

} // namespace detector::detail

struct Detector::Impl {
    detector::detail::Session session;
    bool loaded = false;
    int64_t channels = 3;
    int64_t height = 0;
    int64_t width = 0;
    std::string active_provider = "CPUExecutionProvider";
    detector::detail::ModelTask model_task = detector::detail::ModelTask::DETECT;
    size_t prediction_output_index = 0;
    size_t prototype_output_index = 0;
    std::optional<bool> metadata_end_to_end;
    bool metadata_graph_nms = false;
    int metadata_class_count = 0;
    std::optional<OutputFormat> resolved_output_format;
    std::optional<detector::detail::SegmentationContract>
        resolved_segmentation_contract;
    std::optional<detector::detail::PoseContract>
        resolved_pose_contract;
    std::optional<detector::detail::ObbContract>
        resolved_obb_contract;
    bool static_output_shapes = false;
    std::vector<std::vector<int64_t>> cached_output_shapes;
    int64_t pose_keypoint_count = 0;
    int64_t pose_keypoint_dimensions = 0;
    std::array<int64_t, 4> input_shape{1, 3, 0, 0};
    size_t input_element_count = 0;
    cv::Mat input_blob;
    cv::Mat prepared_bgr;
    cv::Mat resize_buffer;
    cv::Mat padding_buffer;
    std::vector<Detection> candidate_detections;
    std::vector<detector::detail::SegmentationCandidate>
        segmentation_candidates;
    std::vector<detector::detail::SegmentationCandidate>
        selected_segmentations;
    std::vector<detector::detail::PoseCandidate> pose_candidates;
    std::vector<detector::detail::PoseCandidate> selected_poses;
    std::vector<detector::detail::ObbCandidate> obb_candidates;
    std::vector<detector::detail::ObbCandidate> selected_obbs;
    std::vector<float> mask_logits;
    std::vector<std::uint8_t> mask_input;
    std::vector<unsigned char> nms_suppressed;
    mutable std::mutex profile_mutex;
    InferenceProfile last_profile;

    void set_profile(const InferenceProfile& profile) noexcept;
    InferenceProfile profile() const noexcept;
    bool load(const DetectorConfig& config);
    detector::detail::TaskRunResult finish_run(
        const std::vector<Ort::Value>* outputs,
        const detector::detail::SessionRunProfile& session_profile,
        const detector::detail::LetterBoxInfo& letterbox_info,
        const DetectorConfig& config,
        std::chrono::steady_clock::time_point started,
        std::chrono::steady_clock::time_point preprocessed,
        std::chrono::steady_clock::time_point inferred,
        detector::detail::RequestedOutput requested_output,
        InferenceProfile& profile);
    detector::detail::TaskRunResult run(
        const cv::Mat& bgr_image,
        const DetectorConfig& config,
        detector::detail::RequestedOutput requested_output,
        InferenceProfile& profile);
    detector::detail::TaskRunResult run_d3d11(
        const D3D11TextureFrame& frame,
        const DetectorConfig& config,
        detector::detail::RequestedOutput requested_output,
        InferenceProfile& profile);
};

#endif // XEN_DETECTOR_DETECTOR_INTERNAL_H
