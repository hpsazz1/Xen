#include "debug/debug.h"

#include "log/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <windows.h>

namespace {

int failures = 0;

std::string utf8_path(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

bool directory_contains_only(
        const std::filesystem::path& directory,
        std::span<const std::filesystem::path> expected) {
    if (!std::filesystem::is_directory(directory)) return false;
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (std::find(expected.begin(), expected.end(), entry.path()) == expected.end()) {
            return false;
        }
        ++count;
    }
    return count == expected.size();
}

struct Win32HandleCloser {
    void operator()(void* handle) const noexcept {
        if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};

using ScopedWin32Handle = std::unique_ptr<void, Win32HandleCloser>;

constexpr std::string_view kDebugPairTestRootPrefix =
    "xen-debug-pair-test-";
constexpr std::string_view kDebugPairTestOwnerFile =
    ".xen-debug-pair-test-owner";

struct OwnedDebugPairTestRoot {
    std::filesystem::path temporary_base;
    std::filesystem::path path;
    std::filesystem::path owner_path;
    std::string guid;
    std::string owner_value;
};

std::string make_test_run_guid() {
    std::string guid = "00000000-0000-4000-8000-000000000000";
    constexpr char hexadecimal[] = "0123456789abcdef";
    std::random_device random;
    for (char& character : guid) {
        if (character == '0') {
            character = hexadecimal[random() & 0x0fU];
        }
    }
    guid[14] = '4';
    guid[19] = hexadecimal[8U + (random() & 0x03U)];
    return guid;
}

bool query_non_reparse_path(const std::filesystem::path& path,
                            std::string& error,
                            DWORD* attributes = nullptr) {
    const DWORD value = GetFileAttributesW(path.c_str());
    if (value == INVALID_FILE_ATTRIBUTES) {
        error = "无法读取临时测试路径属性，Win32Error=" +
            std::to_string(GetLastError()) + ", path=" + path.string();
        return false;
    }
    if ((value & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        error = "临时测试路径包含 reparse point，拒绝清理: " +
            path.string();
        return false;
    }
    if (attributes) *attributes = value;
    return true;
}

bool validate_existing_path_chain(const std::filesystem::path& path,
                                  std::string& error) {
    auto current = std::filesystem::absolute(path).lexically_normal();
    for (;;) {
        if (!query_non_reparse_path(current, error)) return false;
        const auto parent = current.parent_path();
        if (parent.empty() || parent == current) return true;
        current = parent;
    }
}

bool owner_sentinel_matches(const OwnedDebugPairTestRoot& root,
                            std::string& error) {
    DWORD attributes = 0;
    if (!query_non_reparse_path(root.owner_path, error, &attributes) ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        if (error.empty()) error = "临时测试 owner sentinel 不是文件";
        return false;
    }
    std::ifstream input(root.owner_path, std::ios::binary);
    const std::string actual(
        (std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    if (!input.is_open() || actual != root.owner_value) {
        error = "临时测试 owner sentinel 不属于本轮";
        return false;
    }
    return true;
}

bool create_owned_debug_pair_test_root(
        OwnedDebugPairTestRoot& root,
        std::string& error) {
    root = {};
    root.temporary_base = std::filesystem::absolute(
        std::filesystem::temp_directory_path()).lexically_normal();
    if (root.temporary_base.filename().empty()) {
        root.temporary_base = root.temporary_base.parent_path();
    }
    if (!validate_existing_path_chain(root.temporary_base, error)) {
        return false;
    }
    root.guid = make_test_run_guid();
    root.path = root.temporary_base /
        (std::string(kDebugPairTestRootPrefix) + root.guid);
    std::error_code create_error;
    if (!std::filesystem::create_directory(root.path, create_error)) {
        error = create_error
            ? "创建本轮 GUID 临时测试根失败: " + create_error.message()
            : "本轮 GUID 临时测试根已存在，拒绝复用";
        return false;
    }
    root.owner_path = root.path / std::string(kDebugPairTestOwnerFile);
    root.owner_value = "xen-debug-pair-test-owner:" + root.guid;
    std::ofstream owner(root.owner_path, std::ios::binary);
    owner << root.owner_value;
    owner.close();
    if (!owner) {
        error = "写入本轮临时测试 owner sentinel 失败";
        return false;
    }
    return owner_sentinel_matches(root, error);
}

bool cleanup_owned_debug_pair_test_root(
        const OwnedDebugPairTestRoot& root,
        std::string& error) {
    const auto normalized_root =
        std::filesystem::absolute(root.path).lexically_normal();
    const auto expected_leaf =
        std::string(kDebugPairTestRootPrefix) + root.guid;
    if (normalized_root.parent_path() != root.temporary_base ||
        normalized_root.filename() != expected_leaf ||
        root.owner_path != normalized_root /
            std::string(kDebugPairTestOwnerFile)) {
        error = "临时测试根不是本轮 temp base 的 GUID direct child";
        return false;
    }
    DWORD root_attributes = 0;
    if (!validate_existing_path_chain(normalized_root, error) ||
        !query_non_reparse_path(
            normalized_root, error, &root_attributes) ||
        (root_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        !owner_sentinel_matches(root, error)) {
        if (error.empty()) error = "本轮临时测试根不是目录";
        return false;
    }

    try {
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(normalized_root)) {
            if (!query_non_reparse_path(entry.path(), error)) return false;
        }
    } catch (const std::filesystem::filesystem_error& exception) {
        error = "枚举本轮临时测试根失败: " +
            std::string(exception.what());
        return false;
    }

    std::error_code remove_error;
    std::filesystem::remove_all(normalized_root, remove_error);
    std::error_code exists_error;
    const bool still_exists =
        std::filesystem::exists(normalized_root, exists_error);
    if (remove_error || exists_error || still_exists) {
        error = "清理本轮临时测试根失败: remove=" +
            remove_error.message() + ", exists=" +
            exists_error.message();
        return false;
    }
    return true;
}

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

RuntimePipelineSample make_sample(
        std::uint64_t sequence,
        double total_ms,
        bool success) {
    RuntimePipelineSample sample;
    sample.sequence = sequence;
    sample.geometry.encoded_width = 320;
    sample.geometry.encoded_height = 320;
    sample.geometry.source_width = 2560;
    sample.geometry.source_height = 1440;
    sample.geometry.roi_x = 1120.0;
    sample.geometry.roi_y = 560.0;
    sample.geometry.roi_width = 320;
    sample.geometry.roi_height = 320;
    sample.geometry.source_pixels_per_pixel_x = 1.0;
    sample.geometry.source_pixels_per_pixel_y = 1.0;
    sample.profile.capture_ms = 0.2;
    sample.profile.queue_ms = 0.3;
    sample.profile.detector.preprocess_ms = 0.4;
    sample.profile.detector.inference_ms = 0.5;
    sample.profile.detector.h2d_ms = 0.1;
    sample.profile.detector.d3d11_to_cuda_ms = 0.02;
    sample.profile.detector.d3d11_to_directml_ms = 0.03;
    sample.profile.detector.gpu_preprocess_ms = 0.05;
    sample.profile.detector.explicit_device_copy = true;
    sample.profile.detector.gpu_preprocess = true;
    sample.profile.detector.d3d11_cuda_interop = true;
    sample.profile.detector.input_upload_bytes = 0;
    sample.profile.detector.input_device_copy_bytes = 409600;
    sample.profile.detector.execution_ms = 0.2;
    sample.profile.detector.d2h_ms = 0.1;
    sample.profile.detector.postprocess_ms = 0.3;
    sample.profile.aim.total_ms = 0.6;
    sample.profile.mouse_ms = 0.7;
    sample.profile.total_ms = total_ms;
    sample.profile.source_time_basis = SourceTimeBasis::NDI_SDK_SUBMISSION;
    sample.profile.source_clock_status = SourceClockStatus::VALID;
    sample.profile.source_timing_valid = true;
    sample.profile.source_to_capture_ms = 2.4;
    sample.profile.source_to_control_ms = 3.5;
    sample.profile.source_clock_uncertainty_ms = 0.2;
    sample.profile.source_clock_round_trip_ms = 0.3;
    sample.profile.source_clock_rate = 1.000001;
    sample.profile.source_clock_mapping_age_ms = 25.0;
    sample.profile.source_clock_sample_count = 8;
    sample.profile.source_clock_session_id = 99;
    sample.profile.control_timing_valid = true;
    sample.profile.mouse_backend_completion_timing_valid = success;
    sample.profile.mouse_protocol_ack_timing_valid = success;
    sample.profile.mouse_physical_effect_timing_valid = false;
    sample.profile.capture_to_control_ms = 1.1;
    sample.profile.control_to_mouse_backend_completion_ms = 0.8;
    sample.profile.capture_to_mouse_backend_completion_ms = 1.9;
    sample.profile.source_to_mouse_backend_completion_ms = 4.3;
    sample.profile.control_to_mouse_protocol_ack_ms = 0.7;
    sample.profile.capture_to_mouse_protocol_ack_ms = 1.8;
    sample.profile.source_to_mouse_protocol_ack_ms = 4.2;
    sample.capture_stages.ndi_valid = true;
    sample.capture_stages.runtime_handoff_valid = true;
    sample.capture_stages.receive_call_ms = 0.11;
    sample.capture_stages.metadata_ms = 0.01;
    sample.capture_stages.geometry_ms = 0.02;
    sample.capture_stages.pool_acquire_ms = 0.01;
    sample.capture_stages.color_convert_ms = 0.03;
    sample.capture_stages.performance_query_sampled = true;
    sample.capture_stages.performance_query_ms = 0.004;
    sample.capture_stages.queue_depth_sampled = true;
    sample.capture_stages.queue_query_ms = 0.005;
    sample.capture_stages.queued_video_frames = 2;
    sample.capture_stages.pool_publish_ms = 0.01;
    sample.capture_stages.runtime_capture_grab_ms = 0.02;
    sample.capture_stages.runtime_queue_publish_ms = 0.01;
    sample.service.valid = true;
    sample.service.preview_attempted = true;
    sample.service.preview_ms = 0.01;
    sample.service.snapshot_ms = 0.10;
    sample.service.snapshot_lock_wait_ms = 0.01;
    sample.service.debug_ring_ms = 0.02;
    sample.service.profile_window_ms = 0.03;
    sample.service.service_tail_ms = 0.20;
    sample.service.pipeline_complete_ms = total_ms + 0.20;
    sample.service.pipeline_service_ms =
        sample.service.pipeline_complete_ms - sample.profile.queue_ms;
    sample.source_dropped_frames = sequence;
    sample.runtime_overwritten_frames = sequence - 1;
    sample.detection_status = success
        ? DetectionStatus::SUCCESS : DetectionStatus::INFERENCE_FAILED;
    sample.aim_status = success ? AimStatus::SUCCESS : AimStatus::NOT_RUN;
    sample.mouse_status = success ? MouseStatus::READY : MouseStatus::CLOSED;
    sample.mouse_sent = success;
    sample.aim_lock_active = success;
    if (success) {
        sample.aim_control_center_x = 160.0f;
        sample.aim_control_center_y = 160.0f;
        sample.aim_acquisition_range_radius = 144.0f;
        sample.aim_active_range_radius = 72.0f;
        sample.aim_has_target = true;
        sample.aim_has_command = true;
        sample.aim_range_locked = true;
        sample.aim_range_allows_control = true;
        sample.aim_base_point_inside_box = true;
        sample.aim_prediction_point_outside_box = true;
        sample.aim_command_toward_target = true;
        sample.aim_target.track_id = 7;
        sample.aim_target.state = TrackState::CONFIRMED;
        sample.aim_target.x1 = 150.0f;
        sample.aim_target.y1 = 100.0f;
        sample.aim_target.x2 = 230.0f;
        sample.aim_target.y2 = 220.0f;
        sample.aim_target.matched_observation_valid = true;
        sample.aim_target.matched_observation_x1 = 148.0f;
        sample.aim_target.matched_observation_y1 = 98.0f;
        sample.aim_target.matched_observation_x2 = 232.0f;
        sample.aim_target.matched_observation_y2 = 222.0f;
        sample.aim_target.matched_observation_head_only = false;
        sample.aim_target.matched_observation_aim_from_head = true;
        sample.aim_target.base_aim_x = 200.0f;
        sample.aim_target.base_aim_y = 140.0f;
        sample.aim_target.delay_compensated_aim_x = 210.0f;
        sample.aim_target.delay_compensated_aim_y = 140.0f;
        sample.aim_target.aim_x = 240.0f;
        sample.aim_target.aim_y = 140.0f;
        sample.aim_target.velocity_x = 250.0f;
        sample.aim_target.lead_x = 40.0f;
        sample.aim_target.delay_compensation_x = 10.0f;
        sample.aim_target.delay_compensation_ms_x = 8.0f;
        sample.aim_target.delay_compensation_ms_y = 8.0f;
        sample.aim_target.delay_compensation_ms = 8.0f;
        sample.aim_target.observation_age_ms = 20.0f;
        sample.aim_target.confidence = 0.9f;
        sample.aim_target.lead_active = true;
        sample.aim_control.evaluated = true;
        sample.aim_control.controller_dt_ms = 4.167f;
        sample.aim_control.proportional_x_counts = 2.5f;
        sample.aim_control.feedforward_x_counts = 0.75f;
        sample.aim_control.desired_before_reverse_x_counts = -3.25f;
        sample.aim_control.desired_x_counts = 0.0f;
        sample.aim_control.pending_absolute_x_counts = 6.0f;
        sample.aim_control.modelled_response_x_counts = 2.25f;
        sample.aim_control.observer_phase_command_x_counts = 3.0f;
        sample.aim_control.observer_consistency_weight_x = 0.81f;
        sample.aim_control.pending_positive_x = true;
        sample.aim_control.reverse_output_direction_x = 1.0f;
        sample.aim_control.reverse_candidate_x = true;
        sample.aim_control.reverse_previous_direction_pending_x = true;
        sample.aim_control.reverse_evidence_ratio_seconds_x = 0.0002f;
        sample.aim_control.reverse_position_peak_error_x = 18.0f;
        sample.aim_control.reverse_translation_seconds_x = 0.016f;
        sample.aim_control.reverse_translation_raw_left_x_roi_pixels = -1.5f;
        sample.aim_control.reverse_translation_raw_right_x_roi_pixels = -0.5f;
        sample.aim_control.reverse_translation_raw_common_x_roi_pixels = -0.5f;
        sample.aim_control.reverse_translation_control_evidence_x = -0.65f;
        sample.aim_control.reverse_translation_gap_seconds_x = 0.008f;
        sample.aim_control.reverse_translation_fresh_evidence_x = false;
        sample.aim_control.reverse_translation_reset_reason_x =
            AimReverseTranslationResetReason::WEAK_BUDGET_EXHAUSTED;
        sample.aim_control.reverse_required_evidence_ratio_seconds_x =
            0.00042f;
        sample.aim_control.reverse_probe_direction_x = -1.0f;
        sample.aim_control.reverse_probe_age_ms_x = 8.334f;
        sample.aim_control.reverse_gate_blocked_x = true;
        sample.aim_control.reverse_translation_ready_x = true;
        sample.aim_control.reverse_position_improvement_reset_x = true;
        sample.aim_control.reverse_probe_active_x = true;
        sample.aim_control.reverse_probe_limited_x = true;
        sample.aim_command.sequence = sequence;
        sample.aim_command.dx_counts = 20;
        sample.aim_command.dy_counts = -10;
        sample.aim_landmark.status = aim_landmark::Status::VALID;
        sample.aim_landmark.semantic_kind =
            aim_landmark::SemanticKind::HEAD_BOX_CENTER;
        sample.aim_landmark.sequence = sequence;
        sample.aim_landmark.track_id = 7;
        sample.aim_landmark.candidate_count = 1;
        sample.aim_landmark.valid = true;
        sample.aim_landmark.fresh = true;
        sample.aim_landmark.x = 190.0f;
        sample.aim_landmark.y = 112.0f;
        sample.aim_landmark.x1 = 180.0f;
        sample.aim_landmark.y1 = 102.0f;
        sample.aim_landmark.x2 = 200.0f;
        sample.aim_landmark.y2 = 122.0f;
        sample.aim_landmark.confidence = 0.871f;
        sample.aim_landmark.class_id = 1;
    }
    sample.person_detection_count = 1;
    sample.head_detection_count = 2;
    sample.max_person_confidence = 0.864f;
    sample.max_head_confidence = 0.871f;
    sample.detection_count_by_class[0] = 1;
    sample.detection_count_by_class[1] = 2;
    sample.max_confidence_by_class[0] = 0.864f;
    sample.max_confidence_by_class[1] = 0.871f;
    sample.detection_sample_count = 2;
    sample.detection_samples[0] = {0, 10.0f, 20.0f, 30.0f, 60.0f, 0.864f};
    sample.detection_samples[1] = {1, 180.0f, 100.0f, 200.0f, 120.0f, 0.871f};
    return sample;
}

void test_report_summary_and_atomic_files() {
    const auto root = std::filesystem::temp_directory_path() /
                      "xen_debug_report_test";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    DebugReport report;
    DebugReportConfig config;
    config.csv_path = utf8_path((root / "nested" / "runtime.csv"));
    config.json_path = utf8_path((root / "nested" / "runtime.json"));
    config.session_id = "test-session";
    config.model_path = "models/test.onnx";
    config.provider = "CPUExecutionProvider";
    config.capture_backend = "UDP_MJPEG";
    config.mouse_backend = "kmbox_net";
    config.max_samples = 3;
    config.performance_probes_enabled = true;
    std::string error;
    expect(report.start(config, error), "Debug 报告合法配置应成功启动");
    if (!report.active()) return;

    const std::vector<RuntimePipelineSample> samples{
        make_sample(1, 1.0, true),
        make_sample(2, 100.0, false),
        make_sample(3, 3.0, true),
        make_sample(4, 5.0, true)};
    report.ingest(samples);
    RuntimeSnapshot final_snapshot;
    final_snapshot.debug_samples_dropped = 7;
    final_snapshot.provider = "CPUExecutionProvider";
    final_snapshot.source_context_error = "缺少认证环境变量 \"XEN_SOURCE_CONTEXT_TOKEN\"";
    final_snapshot.active_model_path = "models/test.onnx";
    final_snapshot.detector_generation = 3;
    final_snapshot.captured_frames = 5;
    final_snapshot.processed_frames = 4;
    final_snapshot.failed_frames = 1;
    final_snapshot.source_dropped_frames = 2;
    final_snapshot.duplication_recoveries = 6;
    final_snapshot.transport_dropped_frames = 3;
    final_snapshot.transport_invalid_packets = 4;
    final_snapshot.overwritten_frames = 1;
    final_snapshot.mouse_commands = 0;
    final_snapshot.output_allowed_by_config = false;
    final_snapshot.output_armed = false;
    final_snapshot.preview_enabled = true;
    final_snapshot.preview_sampled_frames = 123;
    final_snapshot.preview_dropped_frames = 4;
    final_snapshot.encoded_width = 320;
    final_snapshot.encoded_height = 320;
    final_snapshot.source_width = 2560;
    final_snapshot.source_height = 1440;
    final_snapshot.capture_roi_x = 1120.0;
    final_snapshot.capture_roi_y = 560.0;
    final_snapshot.capture_roi_width = 320;
    final_snapshot.capture_roi_height = 320;
    final_snapshot.source_pixels_per_pixel_x = 1.0;
    final_snapshot.source_pixels_per_pixel_y = 1.0;
    final_snapshot.aim_dispatch_rejections.total = 2;
    final_snapshot.aim_dispatch_rejections.entry_deadline_expired = 1;
    final_snapshot.aim_dispatch_rejections.compute_deadline_expired = 1;
    final_snapshot.aim_dispatch_rejections.first = {1,
        AimDispatchRejection::ENTRY_DEADLINE_EXPIRED, 0.0, 120.0, true};
    final_snapshot.aim_dispatch_rejections.last = {5,
        AimDispatchRejection::COMPUTE_DEADLINE_EXPIRED,
        std::numeric_limits<double>::infinity(), 101.0, false};
    DebugCoverageSummary coverage;
    coverage.available = true;
    coverage.warmup_start_overwritten_frames = 1;
    coverage.warmup_end_overwritten_frames = 2;
    coverage.formal_end_overwritten_frames = 4;
    coverage.startup = {1, 1, 1, 1, 1, 0, true};
    coverage.warmup = {1, 2, 2, 1, 1, 0, true};
    coverage.formal = {3, 3, 5, 2, 1, 1, true};
    expect(report.finalize(final_snapshot, error, &coverage),
           "Debug 报告应原子发布 CSV 和 JSON: " + error);
    const auto& summary = report.summary();
    expect(summary.sample_count == 3 && summary.successful_samples == 2 &&
               summary.failed_samples == 1 &&
               summary.report_samples_dropped == 1 &&
               summary.runtime_samples_dropped == 7,
           "报告必须区分保留样本、失败样本和两级丢弃统计");
    expect(summary.total.sample_count == 2 &&
               summary.total.mean_ms == 4.0 &&
               summary.total.p50_ms == 4.0 &&
               summary.total.max_ms == 5.0 &&
               summary.total.p95_ms > 4.8 &&
               summary.total.p95_ms < 5.0,
           "失败样本不得进入成功耗时的均值和分位数");
    expect(summary.pipeline_complete.sample_count == 2 &&
               summary.source_to_capture.sample_count == 2 &&
               summary.source_to_control.p50_ms == 3.5 &&
               summary.source_clock_uncertainty.p50_ms == 0.2 &&
               summary.capture_to_control.sample_count == 2 &&
               summary.control_to_mouse_backend_completion.sample_count == 2 &&
               summary.capture_to_mouse_backend_completion.p50_ms == 1.9 &&
               summary.control_to_mouse_protocol_ack.sample_count == 2 &&
               summary.control_to_mouse_physical_effect.sample_count == 0 &&
               summary.ndi_receive_call.sample_count == 2 &&
               summary.ndi_video_queue_depth.sample_count == 2 &&
               summary.ndi_video_queue_depth.mean_frames == 2.0 &&
               summary.coverage.available &&
               summary.coverage.formal.sample_count == 3,
           "探针分段、NDI 队列深度和覆盖阶段必须独立汇总");

    std::ifstream csv(root / "nested" / "runtime.csv");
    std::ifstream json(root / "nested" / "runtime.json");
    const std::string csv_text(
        (std::istreambuf_iterator<char>(csv)),
        std::istreambuf_iterator<char>());
    const std::string json_text(
        (std::istreambuf_iterator<char>(json)),
        std::istreambuf_iterator<char>());
    expect(json_text.find(
               "\"source_context_error\": \"缺少认证环境变量 \\\"XEN_SOURCE_CONTEXT_TOKEN\\\"\"") !=
               std::string::npos,
           "JSON 最终快照必须保留独立桥接告警并转义引号");
    expect(csv_text.find(
               "# final_source_context_error,\"缺少认证环境变量 \"\"XEN_SOURCE_CONTEXT_TOKEN\"\"\"") !=
               std::string::npos,
           "CSV 最终快照必须保留独立桥接告警并双写引号");
    expect(json_text.find("\"aim_dispatch_rejections\": {\"schema\": 1") != std::string::npos &&
               json_text.find("\"entry_deadline_expired\": 1") != std::string::npos &&
               json_text.find("\"compute_deadline_expired\": 1") != std::string::npos &&
               json_text.find("\"first\": {\"sequence\": \"1\"") != std::string::npos &&
               json_text.find("\"reason\": \"ENTRY_DEADLINE_EXPIRED\"") != std::string::npos &&
               json_text.find("\"observation_age_ms\": 120") != std::string::npos &&
               json_text.find("\"wait_ms\": null") != std::string::npos &&
               csv_text.find("# final_aim_dispatch_rejections,") != std::string::npos,
           "输出拒绝独立累计并保留已离开尾窗的首次事件，不由处理成功数覆盖");
    const std::size_t sample_header_start =
        csv_text.find("sequence,capture_ms");
    const std::size_t sample_header_end =
        csv_text.find('\n', sample_header_start);
    const std::size_t sample_row_end =
        csv_text.find('\n', sample_header_end + 1);
    const std::string sample_header = csv_text.substr(
        sample_header_start, sample_header_end - sample_header_start);
    const std::string sample_row = csv_text.substr(
        sample_header_end + 1, sample_row_end - sample_header_end - 1);
    expect(std::count(sample_header.begin(), sample_header.end(), ',') ==
               std::count(sample_row.begin(), sample_row.end(), ','),
           "schema 20 CSV 样本头与数据行必须保持完全相同的列数");
    expect(sample_header.find("detection_count_by_class,max_confidence_by_class,detections,") !=
               std::string::npos &&
               sample_row.find("\"0:0.864") != std::string::npos &&
               sample_row.find(";1:0.870") != std::string::npos &&
               sample_row.find(":10:20:30:60") != std::string::npos,
           "CSV 必须输出逐帧检测框（类别:置信度:x1:y1:x2:y2）供离线核对误识别");
    expect(csv_text.find("Xen Runtime Debug Report v20") !=
                   std::string::npos &&
               csv_text.find("sequence,capture_ms") != std::string::npos &&
               csv_text.find("d3d11_to_cuda_ms") != std::string::npos &&
               csv_text.find("d3d11_to_directml_ms") != std::string::npos &&
               csv_text.find("gpu_preprocess_ms") != std::string::npos &&
               csv_text.find("INFERENCE_FAILED") != std::string::npos &&
               csv_text.find("# final_source_width,2560") !=
                   std::string::npos &&
               csv_text.find("# final_roi_x,1120") != std::string::npos &&
               csv_text.find("# final_duplication_recoveries,6") !=
                   std::string::npos &&
               csv_text.find("# final_preview_enabled,true") !=
                   std::string::npos &&
                csv_text.find("person_detection_count,head_detection_count") !=
                    std::string::npos &&
                 csv_text.find("aim_base_x,aim_base_y,aim_delay_compensated_x") !=
                     std::string::npos &&
                 csv_text.find("aim_matched_observation_valid") !=
                     std::string::npos &&
                 csv_text.find("aim_matched_observation_x1") !=
                     std::string::npos &&
                 csv_text.find("aim_matched_observation_aim_from_head") !=
                     std::string::npos &&
                 csv_text.find(
                     "aim_landmark_status,aim_landmark_semantic_kind") !=
                     std::string::npos &&
                 csv_text.find(
                     "VALID,HEAD_BOX_CENTER,4,7,1,true,true,false,false") !=
                     std::string::npos &&
                csv_text.find("mouse_sent,aim_lock_active") !=
                    std::string::npos &&
                csv_text.find("aim_control_evaluated,aim_controller_dt_ms") !=
                    std::string::npos &&
                csv_text.find("aim_reverse_gate_blocked_x") !=
                    std::string::npos &&
                csv_text.find("aim_modelled_response_x_counts") !=
                    std::string::npos &&
                csv_text.find("aim_reverse_probe_age_ms_x") !=
                    std::string::npos &&
                csv_text.find("aim_reverse_translation_ready_x") !=
                    std::string::npos &&
                csv_text.find(
                    "aim_reverse_translation_raw_left_x_roi_pixels") !=
                    std::string::npos &&
                csv_text.find(
                    "aim_reverse_translation_reset_reason_x") !=
                    std::string::npos &&
                csv_text.find("WEAK_BUDGET_EXHAUSTED") !=
                    std::string::npos &&
                csv_text.find("aim_reverse_position_peak_error_x") !=
                    std::string::npos &&
                csv_text.find(
                    "aim_reverse_position_improvement_reset_x") !=
                    std::string::npos &&
               csv_text.find("ndi_receive_call_ms") != std::string::npos &&
               csv_text.find("pipeline_complete_ms") != std::string::npos &&
               csv_text.find("capture_to_mouse_backend_completion_ms") !=
                   std::string::npos &&
               csv_text.find("mouse_physical_effect_timing_valid") !=
                   std::string::npos &&
               csv_text.find("source_clock_uncertainty_ms") !=
                   std::string::npos &&
               csv_text.find("NDI_SDK_SUBMISSION,VALID,true") !=
                   std::string::npos &&
               csv_text.find("# coverage_phase,formal,3") !=
                   std::string::npos &&
               csv_text.find(",1,2,") != std::string::npos &&
               csv_text.find("\"1;2;0;0;") != std::string::npos,
           "CSV 必须包含 schema、分类置信度、失败状态、预览状态和最终几何");
    expect(json_text.find("\"schema\": 20") != std::string::npos &&
               json_text.find("\"timing\"") != std::string::npos &&
               json_text.find("\"explicit_device_copy\": true") !=
                   std::string::npos &&
               json_text.find("\"gpu_preprocess\"") != std::string::npos &&
               json_text.find("\"d3d11_cuda_interop\": true") !=
                   std::string::npos &&
               json_text.find("\"d3d11_directml_interop\": false") !=
                   std::string::npos &&
               json_text.find("\"input_device_copy_bytes\": 409600") !=
                   std::string::npos &&
                json_text.find("\"runtime_samples_dropped\": 7") !=
                    std::string::npos &&
                json_text.find("\"aim_controller_dt_ms\": 4.") !=
                    std::string::npos &&
                json_text.find("\"aim_lock_active\": true") !=
                    std::string::npos &&
                json_text.find("\"aim_reverse_candidate_x\": true") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_modelled_response_x_counts\": 2.25") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_observer_consistency_weight_x\": 0.81") !=
                    std::string::npos &&
                json_text.find("\"aim_reverse_gate_blocked_x\": true") !=
                    std::string::npos &&
                json_text.find("\"aim_reverse_probe_active_x\": true") !=
                    std::string::npos &&
                json_text.find("\"aim_reverse_probe_age_ms_x\": 8.") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_translation_ready_x\": true") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_translation_raw_left_x_roi_pixels\": -1.5") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_translation_gap_seconds_x\": 0.008") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_translation_fresh_evidence_x\": false") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_translation_reset_reason_x\": \"WEAK_BUDGET_EXHAUSTED\"") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_position_peak_error_x\": 18") !=
                    std::string::npos &&
                json_text.find(
                    "\"aim_reverse_position_improvement_reset_x\": true") !=
                    std::string::npos &&
               json_text.find("\"final_snapshot\"") != std::string::npos &&
               json_text.find("\"output_armed\": false") !=
                   std::string::npos &&
               json_text.find("\"source_width\": 2560") !=
                   std::string::npos &&
               json_text.find("\"duplication_recoveries\": 6") !=
                   std::string::npos &&
               json_text.find("\"failed_frames\": 1") !=
                   std::string::npos &&
               json_text.find("\"preview_enabled\": true") !=
                   std::string::npos &&
               json_text.find("\"preview_sampled_frames\": 123") !=
                   std::string::npos &&
                json_text.find("\"person_detection_count\": 1") !=
                    std::string::npos &&
                 json_text.find("\"aim_track_id\": 7") !=
                     std::string::npos &&
                 json_text.find("\"aim_matched_observation_valid\"") !=
                     std::string::npos &&
                 json_text.find("\"aim_matched_observation_box\"") !=
                     std::string::npos &&
                 json_text.find("\"aim_matched_observation_aim_from_head\"") !=
                     std::string::npos &&
                 json_text.find("\"aim_landmark_status\": \"VALID\"") !=
                     std::string::npos &&
                 json_text.find(
                     "\"aim_landmark_semantic_kind\": \"HEAD_BOX_CENTER\"") !=
                     std::string::npos &&
                 json_text.find("\"aim_landmark_control_eligible\": false") !=
                     std::string::npos &&
                 json_text.find("\"aim_lead_active\": true") !=
                     std::string::npos &&
                 json_text.find(
                     "\"aim_base_point_inside_box\": true") !=
                     std::string::npos &&
                 json_text.find(
                     "\"aim_prediction_point_outside_box\": true") !=
                     std::string::npos &&
               json_text.find("\"aim_observation_age_ms\": 20") !=
                    std::string::npos &&
               json_text.find("\"aim_delay_compensation_ms_x\": 8") !=
                    std::string::npos &&
               json_text.find("\"aim_delay_compensation_ms_y\": 8") !=
                    std::string::npos &&
               json_text.find(
                   "\"capture_to_mouse_backend_completion_ms\": 1.9") !=
                   std::string::npos &&
               json_text.find(
                   "\"mouse_protocol_ack_timing_valid\": true") !=
                   std::string::npos &&
               json_text.find(
                   "\"mouse_physical_effect_timing_valid\": false") !=
                   std::string::npos &&
               json_text.find("\"source_clock_status\": \"VALID\"") !=
                   std::string::npos &&
               json_text.find("\"source_clock_session_id\": \"99\"") !=
                   std::string::npos &&
                json_text.find("\"aim_active_range_radius\": 72") !=
                    std::string::npos &&
               json_text.find("\"max_head_confidence\":") !=
                   std::string::npos &&
               json_text.find("\"detection_count_by_class\": [1, 2, 0") !=
                   std::string::npos &&
               json_text.find("\"detections\": [{\"class_id\": 0, \"confidence\": 0.864") !=
                   std::string::npos &&
               json_text.find("\"performance_probes_enabled\": true") !=
                   std::string::npos &&
               json_text.find("\"ndi_video_queue_depth\"") !=
                   std::string::npos &&
               json_text.find("\"coverage\"") != std::string::npos &&
               json_text.find(
                   "\"trailing_runtime_overwritten_frames\": 1") !=
                   std::string::npos &&
               json_text.find("\"pipeline_complete_ms\"") !=
                   std::string::npos,
           "JSON 必须包含分类置信度、分段统计、Runtime 丢弃数和最终快照");
    bool has_temp = false;
    if (std::filesystem::exists(root / "nested")) {
        for (const auto& entry : std::filesystem::directory_iterator(
                 root / "nested")) {
            if (entry.path().string().find(".tmp.") != std::string::npos) {
                has_temp = true;
            }
        }
    }
    expect(!has_temp, "成功发布后不得遗留临时报告文件");
    std::filesystem::remove_all(root, ignored);
}

void test_percentiles_preserve_interpolation_and_success_filter() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error), "分位数回归应创建独占临时根: " + error);
    if (owned.path.empty() || !std::filesystem::exists(owned.owner_path)) return;
    DebugReport report;
    const std::vector<std::vector<double>> cases{{}, {7}, {30, 10, 20, 20}};
    for (const auto& values : cases) {
        DebugReportConfig config;
        config.csv_path = utf8_path((owned.path / "percentile.csv"));
        config.json_path = utf8_path((owned.path / "percentile.json"));
        config.session_id = "percentile-interpolation";
        expect(report.start(config, error), "分位数回归必须打开报告: " + error);
        if (!report.active()) continue;
        std::vector<RuntimePipelineSample> samples;
        for (const auto value : values) {
            auto sample = make_sample(samples.size() + 1, value, true);
            sample.capture_stages.ndi_valid = true;
            sample.capture_stages.queue_depth_sampled = true;
            sample.capture_stages.queued_video_frames = static_cast<int>(value);
            samples.push_back(sample);
        }
        samples.push_back(make_sample(samples.size() + 1, 1000, false));
        report.ingest(samples);
        expect(report.finalize({}, error), "分位数回归必须封口: " + error);
        const auto& summary = report.summary();
        const double p50 = values.empty() ? 0.0 : values.size() == 1 ? 7.0 : 20.0;
        const double p95 = values.empty() ? 0.0 : values.size() == 1 ? 7.0 : 28.5;
        const double p99 = values.empty() ? 0.0 : values.size() == 1 ? 7.0 : 29.7;
        expect(summary.successful_samples == values.size() && summary.failed_samples == 1 &&
                   summary.total.sample_count == values.size() && summary.total.p50_ms == p50 &&
                   std::abs(summary.total.p95_ms - p95) < 1e-9 &&
                   std::abs(summary.total.p99_ms - p99) < 1e-9 &&
                   summary.ndi_video_queue_depth.sample_count == values.size() &&
                   summary.ndi_video_queue_depth.p50_frames == p50 &&
                   std::abs(summary.ndi_video_queue_depth.p95_frames - p95) < 1e-9 &&
                   std::abs(summary.ndi_video_queue_depth.p99_frames - p99) < 1e-9,
               "耗时与队深单次排序均须保留空集、单元素、乱序重复值的线性插值并排除失败");
    }
    expect(cleanup_owned_debug_pair_test_root(owned, error), "分位数回归只清理独占目录: " + error);
}

void test_report_pair_publish_failure_preserves_previous_pair(bool unicode_paths) {
    OwnedDebugPairTestRoot owned_root;
    std::string ownership_error;
    const bool root_created = create_owned_debug_pair_test_root(
        owned_root, ownership_error);
    expect(root_created,
           "必须创建带 owner sentinel 的本轮 GUID 临时测试根: " +
               ownership_error);
    if (!root_created) return;
    const auto root = owned_root.path / std::filesystem::u8path(
        unicode_paths ? "中文 报告目录" : "ascii reports");
    const auto cleanup_root = [&]() {
        std::string cleanup_error;
        const bool cleaned = cleanup_owned_debug_pair_test_root(
            owned_root, cleanup_error);
        expect(cleaned,
               "只能清理本轮 owner sentinel 未变且无 reparse 的临时根: " +
                   cleanup_error);
    };

    const auto csv_path = root / std::filesystem::u8path(
        unicode_paths ? "运行 报告.csv" : "runtime.csv");
    const auto json_path = root / std::filesystem::u8path(
        unicode_paths ? "运行 报告.json" : "runtime.json");
    DebugReportConfig config;
    config.csv_path = utf8_path(csv_path);
    config.json_path = utf8_path(json_path);
    config.session_id = "old-session";
    config.max_samples = 1;
    std::string error;
    {
        DebugReport previous_report;
        expect(previous_report.start(config, error),
               "旧 report pair 应通过 DebugReport 公有 seam 启动: " + error);
        if (!previous_report.active()) {
            cleanup_root();
            return;
        }
        const RuntimePipelineSample sample = make_sample(1, 1.0, true);
        previous_report.ingest(
            std::span<const RuntimePipelineSample>(&sample, 1));
        RuntimeSnapshot final_snapshot;
        expect(previous_report.finalize(final_snapshot, error),
               "旧 report pair 应通过 DebugReport 公有 seam 发布: " + error);
    }
    std::ifstream previous_csv_stream(csv_path, std::ios::binary);
    std::ifstream previous_json_stream(json_path, std::ios::binary);
    const std::string previous_csv(
        (std::istreambuf_iterator<char>(previous_csv_stream)),
        std::istreambuf_iterator<char>());
    const std::string previous_json(
        (std::istreambuf_iterator<char>(previous_json_stream)),
        std::istreambuf_iterator<char>());
    previous_csv_stream.close();
    previous_json_stream.close();
    expect(previous_csv.find("# session_id,\"old-session\"") !=
                   std::string::npos &&
               previous_json.find("\"session_id\": \"old-session\"") !=
                   std::string::npos,
           "公有 seam 必须预置可识别的完整旧 report pair");

    ScopedWin32Handle json_reader(CreateFileW(
        json_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    expect(json_reader.get() != INVALID_HANDLE_VALUE,
           "测试必须成功锁定旧 JSON 才能注入第二次发布失败");
    if (json_reader.get() == INVALID_HANDLE_VALUE) {
        cleanup_root();
        return;
    }

    DebugReport report;
    config.session_id = "new-session";
    config.max_samples = 3;
    expect(report.start(config, error),
           "Debug report pair 测试应成功启动: " + error);
    if (report.active()) {
        std::vector<RuntimePipelineSample> samples;
        for (std::uint64_t sequence = 1; sequence <= 8; ++sequence) {
            samples.push_back(make_sample(sequence, static_cast<double>(sequence), true));
        }
        report.ingest(samples);
        RuntimeSnapshot final_snapshot;
        const bool finalized = report.finalize(final_snapshot, error);
        expect(!finalized && !error.empty() && report.active(),
               "锁定 JSON 必须让第二次报告发布显式失败");
    }
    json_reader.reset();

    std::ifstream csv(csv_path, std::ios::binary);
    std::ifstream json(json_path, std::ios::binary);
    const std::string csv_text(
        (std::istreambuf_iterator<char>(csv)),
        std::istreambuf_iterator<char>());
    const std::string json_text(
        (std::istreambuf_iterator<char>(json)),
        std::istreambuf_iterator<char>());
    expect(csv_text == previous_csv && json_text == previous_json,
           "第二次发布失败后消费者必须仍读到完整旧 report pair");
    csv.close();
    json.close();

    const auto directory_has_only_pair = [&]() {
        std::size_t target_file_count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(root)) {

            if (entry.path() != csv_path && entry.path() != json_path) {
                return false;
            }
            ++target_file_count;
        }
        const std::array expected_root{owned_root.owner_path, root};
        return target_file_count == 2 &&
            directory_contains_only(owned_root.path, expected_root);
    };
    expect(directory_has_only_pair(),
           "report pair 发布失败后目录只能保留旧 CSV/JSON 目标");

    // 失败finalize若为导出重排了环存储，继续ingest必须仍覆盖最旧项。
    // 8条/容量3先回绕到非零头，再补9、10；重试应只保留8、9、10。
    const std::array<RuntimePipelineSample, 2> continued{
        make_sample(9, 9.0, false), make_sample(10, 10.0, true)};
    report.ingest(continued);
    RuntimeSnapshot retry_snapshot;
    retry_snapshot.debug_samples_dropped = 23;
    expect(report.finalize(retry_snapshot, error),
           "解除第二次发布故障后应提交新 report pair: " + error);
    std::ifstream committed_csv_stream(csv_path, std::ios::binary);
    std::ifstream committed_json_stream(json_path, std::ios::binary);
    const std::string committed_csv(
        (std::istreambuf_iterator<char>(committed_csv_stream)),
        std::istreambuf_iterator<char>());
    const std::string committed_json(
        (std::istreambuf_iterator<char>(committed_json_stream)),
        std::istreambuf_iterator<char>());
    expect(committed_json.find("\"ingested_samples\":10") != std::string::npos &&
               committed_json.find("\"successful_samples\":9") != std::string::npos &&
               committed_json.find("\"failed_samples\":1") != std::string::npos,
           "发布失败重试与继续摄入不能把已聚合样本重复计入");
    expect(committed_csv.find("# session_id,\"new-session\"") !=
                   std::string::npos &&
               committed_json.find("\"session_id\": \"new-session\"") !=
                   std::string::npos,
           "故障解除后的提交必须让 CSV/JSON 同时属于新 session");
    const auto& retry_summary = report.summary();
    expect(retry_summary.sample_count == 3 && retry_summary.successful_samples == 2 &&
               retry_summary.failed_samples == 1 && retry_summary.total.mean_ms == 9.0 &&
               retry_summary.report_samples_dropped == 7 && retry_summary.runtime_samples_dropped == 23,
           "发布失败后继续采集必须保留新尾部并累计容量丢弃，不串入旧槽位");
    std::vector<std::uint64_t> csv_sequences;
    std::istringstream rows(committed_csv);
    std::string line;
    bool samples_started = false;
    while (std::getline(rows, line)) {
        if (line.starts_with("sequence,capture_ms")) samples_started = true;
        else if (samples_started && !line.empty() && line[0] != '#') {
            csv_sequences.push_back(std::stoull(line.substr(0, line.find(','))));
        }
    }
    std::vector<std::uint64_t> json_sequences;
    const auto samples_begin = committed_json.find("\"samples\": [");
    auto position = samples_begin == std::string::npos ? std::string::npos :
        committed_json.find("{\"sequence\":", samples_begin);
    while (position != std::string::npos) {
        constexpr std::size_t key_length = std::string_view("{\"sequence\":").size();
        json_sequences.push_back(std::stoull(committed_json.substr(position + key_length)));
        position = committed_json.find("{\"sequence\":", position + 1);
    }
    const std::vector<std::uint64_t> expected_sequences{8, 9, 10};
    expect(csv_sequences == expected_sequences && json_sequences == expected_sequences,
           "失败finalize后追加并重试的CSV/JSON必须按8、9、10顺序导出");
    committed_csv_stream.close();
    committed_json_stream.close();
    expect(directory_has_only_pair(),
           "已有 pair 成功提交后不得遗留临时或回滚文件");
    cleanup_root();
}

void test_utf8_new_report_failure_cleanup_and_retry() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    const bool created = create_owned_debug_pair_test_root(owned, error);
    expect(created, "中文新报告失败回归创建独占目录: " + error);
    if (!created) return;
    const auto root = owned.path / std::filesystem::u8path("中文 新报告");
    const auto csv = root / std::filesystem::u8path("运行 明细.csv");
    const auto json = root / std::filesystem::u8path("运行 摘要.json");
    // JSON 目标被目录占用，让 CSV 已写入后的第二步真正失败。
    std::filesystem::create_directories(json);
    DebugReportConfig config;
    config.csv_path = utf8_path(csv);
    config.json_path = utf8_path(json);
    config.include_json_samples = false;
    config.session_id = "utf8-new-pair";
    DebugReport report;
    expect(report.start(config, error), "中文新报告启动: " + error);
    const auto sample = make_sample(1, 1.0, true);
    report.ingest(std::span(&sample, 1));
    expect(!report.finalize({}, error) && report.active() && !error.empty(),
           "中文 JSON 发布失败须保留可重试的报告状态");
    const std::array expected_root{owned.owner_path, root};
    const std::array expected_failed{json};
    expect(directory_contains_only(owned.path, expected_root) &&
               directory_contains_only(root, expected_failed) &&
               std::filesystem::is_empty(json),
           "新报告失败必须删除本次 CSV、临时文件，不误删阻挡目录或产生乱码目录");
    std::filesystem::remove(json);
    expect(report.finalize({}, error) && !report.active(),
           "解除中文路径失败后应允许原报告重试: " + error);
    std::ifstream input(json, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    input.close();
    expect(content.find("\"samples_csv\": \"运行 明细.csv\"") != std::string::npos,
           "精简 JSON 中的 CSV 文件名必须保持 UTF-8");
    const std::array expected_success{csv, json};
    expect(directory_contains_only(owned.path, expected_root) &&
               directory_contains_only(root, expected_success),
           "新报告重试后只保留正确中文路径下的 CSV/JSON");
    expect(cleanup_owned_debug_pair_test_root(owned, error),
           "中文新报告失败回归只清理独占目录: " + error);
}

void test_report_keeps_last_samples_across_batches_and_restarts() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error),
           "尾部窗口回归应创建本轮独占临时根: " + error);
    if (owned.path.empty() || !std::filesystem::exists(owned.owner_path)) return;

    DebugReport report;
    // 容量3分别在未满、整轮和非整轮回绕后导出；同一对象连续start
    // 能抓住遗留头指针/丢弃计数。容量1额外覆盖每次输入都覆盖同一槽位。
    constexpr std::array<std::pair<std::size_t, std::size_t>, 6> cases{{
        {3, 8}, {3, 9}, {3, 10}, {3, 11}, {3, 2}, {1, 7}}};
    const auto scalar = [](const std::string& row, const std::string& name) {
        const auto key = "\"" + name + "\":";
        const auto position = row.find(key);
        if (position == std::string::npos) return std::string{};
        const auto begin = row.find_first_not_of(" \t", position + key.size());
        if (begin == std::string::npos) return std::string{};
        const auto delimiter = row.find_first_of(",}", begin);
        const auto end = row.find_last_not_of(" \t\r", delimiter - 1);
        return row.substr(begin, end - begin + 1);
    };
    const auto split = [](const std::string& row) {
        std::vector<std::string> cells;
        std::istringstream input(row);
        std::string cell;
        while (std::getline(input, cell, ',')) {
            if (!cell.empty() && cell.back() == '\r') cell.pop_back();
            cells.push_back(cell);
        }
        return cells;
    };
    for (std::size_t run = 0; run < cases.size(); ++run) {
        const auto [capacity, count] = cases[run];
        DebugReportConfig config;
        config.csv_path = utf8_path((owned.path / "window.csv"));
        config.json_path = utf8_path((owned.path / "window.json"));
        config.session_id = "window-" + std::to_string(run);
        config.max_samples = capacity;
        expect(report.start(config, error), "同一报告应重新开始独立尾部窗口: " + error);
        if (!report.active()) continue;
        std::vector<RuntimePipelineSample> input;
        for (std::size_t index = 0; index < count; ++index) {
            const auto sequence = static_cast<std::uint64_t>(100 * (run + 1) + index + 1);
            auto sample = make_sample(sequence, static_cast<double>(index + 1), index % 3 != 1);
            sample.frame_timing.source_timestamp = 9007199254740993LL + sequence;
            sample.frame_timing.source_timestamp_valid = true;
            sample.aim_control.execution_proportional_x_counts = static_cast<float>(sequence) + 0.125f;
            input.push_back(sample);
        }
        // 批长含大于容量和非整除容量；空批不能改变头指针或丢弃计数。
        constexpr std::array<std::size_t, 4> batch_sizes{2, 4, 1, 4};
        std::size_t offset = 0;
        std::size_t batch = 0;
        while (offset < input.size()) {
            const auto size = (std::min)(batch_sizes[batch++ % batch_sizes.size()], input.size() - offset);
            report.ingest(std::span<const RuntimePipelineSample>(input.data() + offset, size));
            report.ingest(std::span<const RuntimePipelineSample>{});
            offset += size;
        }
        RuntimeSnapshot snapshot;
        snapshot.debug_samples_dropped = 17 + run;
        expect(report.finalize(snapshot, error), "尾部窗口必须通过公有接口导出: " + error);
        const auto retained = (std::min)(capacity, count);
        const auto first = count - retained;
        std::uint64_t successes = 0;
        double total = 0.0;
        for (std::size_t index = first; index < count; ++index) {
            if (index % 3 != 1) {
                ++successes;
                total += static_cast<double>(index + 1);
            }
        }
        const auto& summary = report.summary();
        expect(summary.sample_count == retained && summary.successful_samples == successes &&
                   summary.failed_samples == retained - successes &&
                   summary.report_samples_dropped == count - retained &&
                   summary.runtime_samples_dropped == snapshot.debug_samples_dropped &&
                   summary.total.sample_count == successes &&
                   summary.total.mean_ms == (successes ? total / static_cast<double>(successes) : 0.0),
               "回绕及重启后汇总只能消费最后N条，成功耗时和两类丢弃不得串会话");

        std::ifstream csv(std::filesystem::u8path(config.csv_path)), json(std::filesystem::u8path(config.json_path));
        const std::string json_text(
            (std::istreambuf_iterator<char>(json)), std::istreambuf_iterator<char>());
        std::vector<std::string> header;
        std::vector<std::vector<std::string>> rows;
        std::string line;
        while (std::getline(csv, line)) {
            if (line.starts_with("sequence,capture_ms")) header = split(line);
            else if (!header.empty() && !line.empty() && line[0] != '#') rows.push_back(split(line));
        }
        std::vector<std::string> json_rows;
        const auto samples_begin = json_text.find("\"samples\": [");
        auto begin = samples_begin == std::string::npos ? std::string::npos :
            json_text.find("{\"sequence\":", samples_begin);
        while (begin != std::string::npos) {
            const auto next = json_text.find("{\"sequence\":", begin + 1);
            json_rows.push_back(json_text.substr(begin, next - begin));
            begin = next;
        }
        expect(rows.size() == retained && json_rows.size() == retained,
               "CSV/JSON回绕导出均须恰好最后N条，不能输出旧槽位或重复样本");
        for (std::size_t index = 0; index < retained && index < rows.size() && index < json_rows.size(); ++index) {
            const auto& sample = input[first + index];
            std::ostringstream proportional;
            proportional << sample.aim_control.execution_proportional_x_counts;
            const std::array<std::pair<std::string, std::string>, 3> fields{{
                {"sequence", std::to_string(sample.sequence)},
                {"source_timestamp", std::to_string(sample.frame_timing.source_timestamp)},
                {"aim_execution_proportional_x_counts", proportional.str()}}};
            for (const auto& [name, expected] : fields) {
                const auto found = std::find(header.begin(), header.end(), name);
                const auto column = static_cast<std::size_t>(found - header.begin());
                const auto expected_json = name == "source_timestamp" ? "\"" + expected + "\"" : expected;
                expect(found != header.end() && column < rows[index].size() &&
                           rows[index][column] == expected && scalar(json_rows[index], name) == expected_json,
                       "CSV/JSON尾部必须按输入先后导出且字段绑定同一帧，run=" +
                           std::to_string(run) + "，sequence=" + std::to_string(sample.sequence) + "，field=" + name);
            }
        }
    }
    expect(cleanup_owned_debug_pair_test_root(owned, error),
           "尾部窗口回归只清理本轮独占临时根: " + error);
}

void test_report_rejects_invalid_capacity() {
    DebugReport report;
    DebugReportConfig config;
    config.max_samples = 0;
    std::string error;
    expect(!report.start(config, error) && !error.empty() &&
               !report.active(),
           "零容量 Debug 报告必须拒绝启动");
}

void test_aim_lock_active_marker_lifecycle(bool unicode_paths) {
    OwnedDebugPairTestRoot owned;
    std::string ownership_error;
    const bool created = create_owned_debug_pair_test_root(owned, ownership_error);
    expect(created, "marker 回归创建独占目录: " + ownership_error);
    if (!created) return;
    const auto root = owned.path / std::filesystem::u8path(
        unicode_paths ? "中文 标记目录" : "ascii markers");

    DebugReportConfig config;
    config.csv_path = utf8_path(root / std::filesystem::u8path(
        unicode_paths ? "运行 报告.csv" : "runtime.csv"));
    config.json_path = utf8_path(root / std::filesystem::u8path(
        unicode_paths ? "运行 报告.json" : "runtime.json"));
    config.session_id = "aim-lock-session";
    config.max_samples = 4;
    const auto marker = std::filesystem::u8path(
        config.json_path + ".aim-lock-active");
    std::string error;

    {
        DebugReport report;
        expect(report.start(config, error),
               "Aim-lock marker 测试报告应正常启动: " + error);
        if (!report.active()) return;

        RuntimePipelineSample inactive = make_sample(1, 1.0, false);
        inactive.aim_lock_active = false;
        report.ingest(std::span<const RuntimePipelineSample>(&inactive, 1));
        expect(!std::filesystem::exists(marker),
               "未激活 aim-lock 时不得发布 marker");

        RuntimePipelineSample active = make_sample(2, 1.0, true);
        active.aim_lock_active = true;
        report.ingest(std::span<const RuntimePipelineSample>(&active, 1));
        expect(std::filesystem::exists(marker),
               "首次观察到 aim-lock active 时必须发布 marker");
        std::ifstream marker_stream(marker);
        const std::string marker_text(
            (std::istreambuf_iterator<char>(marker_stream)),
            std::istreambuf_iterator<char>());
        marker_stream.close();
        expect(marker_text.find("\"schema\": 2") != std::string::npos &&
                   marker_text.find(
                       "\"session_id\": \"aim-lock-session\"") !=
                       std::string::npos &&
                   marker_text.find(
                       "\"gate\": \"AIM_LOCK_ACTIVE\"") !=
                       std::string::npos &&
                   marker_text.find("\"activation_epoch\": 1") !=
                       std::string::npos &&
                   marker_text.find("\"sequence\": 2") !=
                       std::string::npos,
               "aim-lock marker 必须公开 session、activation epoch 和 sequence");

        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        active.sequence = 3;
        report.ingest(std::span<const RuntimePipelineSample>(&active, 1));
        expect(std::filesystem::exists(marker),
               "aim-lock 连续激活期间必须保留 marker");
        std::ifstream heartbeat_stream(marker);
        const std::string heartbeat_text(
            (std::istreambuf_iterator<char>(heartbeat_stream)),
            std::istreambuf_iterator<char>());
        heartbeat_stream.close();
        expect(heartbeat_text.find("\"activation_epoch\": 1") !=
                       std::string::npos &&
                   heartbeat_text.find("\"sequence\": 3") !=
                       std::string::npos,
               "连续 aim-lock 必须刷新同一 activation epoch 的 heartbeat");

        inactive.sequence = 4;
        report.ingest(std::span<const RuntimePipelineSample>(&inactive, 1));
        expect(!std::filesystem::exists(marker),
               "观察到 aim-lock inactive 时必须移除 marker");

        active.sequence = 5;
        report.ingest(std::span<const RuntimePipelineSample>(&active, 1));
        expect(std::filesystem::exists(marker),
               "aim-lock 再次激活时必须重新发布 marker");
        std::ifstream reactivated_stream(marker);
        const std::string reactivated_text(
            (std::istreambuf_iterator<char>(reactivated_stream)),
            std::istreambuf_iterator<char>());
        reactivated_stream.close();
        expect(reactivated_text.find("\"activation_epoch\": 2") !=
                       std::string::npos &&
                   reactivated_text.find("\"sequence\": 5") !=
                       std::string::npos,
               "false 到 true 必须进入新的 activation epoch");
        RuntimeSnapshot final_snapshot;
        expect(report.finalize(final_snapshot, error),
               "Aim-lock marker 测试报告应正常发布: " + error);
        expect(!std::filesystem::exists(marker),
               "DebugReport finalize 必须移除 aim-lock marker");
    }

    {
        DebugReport report;
        expect(report.start(config, error),
               "析构清理测试报告应正常启动: " + error);
        RuntimePipelineSample active = make_sample(6, 1.0, true);
        active.aim_lock_active = true;
        report.ingest(std::span<const RuntimePipelineSample>(&active, 1));
        expect(std::filesystem::exists(marker),
               "析构清理前必须存在 aim-lock marker");
    }
    expect(!std::filesystem::exists(marker),
           "DebugReport 析构必须移除 aim-lock marker");

    const auto blocked_parent = root / "blocked-parent";
    {
        std::ofstream blocker(blocked_parent);
        blocker << "not-a-directory";
    }
    DebugReportConfig blocked_config = config;
    blocked_config.csv_path =
        utf8_path(blocked_parent / "runtime.csv");
    blocked_config.json_path =
        utf8_path(blocked_parent / "runtime.json");
    const auto blocked_marker = std::filesystem::u8path(
        blocked_config.json_path + ".aim-lock-active");
    {
        DebugReport report;
        expect(report.start(blocked_config, error),
               "marker 路径不可写不应阻止 DebugReport 启动: " + error);
        RuntimePipelineSample active = make_sample(7, 1.0, true);
        active.aim_lock_active = true;
        report.ingest(std::span<const RuntimePipelineSample>(&active, 1));
        std::error_code marker_error;
        expect(report.active() &&
                   !std::filesystem::exists(blocked_marker, marker_error),
               "marker I/O 失败必须保持缺席且不得终止 DebugReport");
    }

    const std::array expected_root{owned.owner_path, root};
    const std::array expected_files{std::filesystem::u8path(config.csv_path),
        std::filesystem::u8path(config.json_path), blocked_parent};
    expect(directory_contains_only(owned.path, expected_root) &&
               directory_contains_only(root, expected_files),
           "marker 停止和析构清理不得留下临时文件或乱码目录");
    expect(cleanup_owned_debug_pair_test_root(owned, ownership_error),
           "marker 回归只清理独占目录: " + ownership_error);
}

void test_disabled_probes_are_not_reported_as_zero_cost_samples() {
    const auto root = std::filesystem::temp_directory_path() /
                      "xen_debug_report_probe_off_test";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    DebugReport report;
    DebugReportConfig config;
    config.csv_path = utf8_path((root / "runtime.csv"));
    config.json_path = utf8_path((root / "runtime.json"));
    config.session_id = "probe-off";
    config.max_samples = 1;
    config.performance_probes_enabled = false;
    std::string error;
    expect(report.start(config, error),
           "关闭性能探针时报告仍应正常启动: " + error);
    if (!report.active()) return;

    RuntimePipelineSample sample = make_sample(1, 1.0, true);
    sample.capture_stages = {};
    sample.service = {};
    report.ingest(std::span<const RuntimePipelineSample>(&sample, 1));
    RuntimeSnapshot final_snapshot;
    expect(report.finalize(final_snapshot, error),
           "关闭性能探针时报告仍应正常发布: " + error);
    const auto& summary = report.summary();
    expect(summary.total.sample_count == 1 &&
               summary.pipeline_complete.sample_count == 0 &&
               summary.runtime_handoff.sample_count == 0 &&
               summary.ndi_receive_call.sample_count == 0 &&
               summary.ndi_video_queue_depth.sample_count == 0,
           "关闭探针的默认零值不得进入任何新增分段汇总");

    std::ifstream json(root / "runtime.json");
    const std::string json_text(
        (std::istreambuf_iterator<char>(json)),
        std::istreambuf_iterator<char>());
    expect(json_text.find("\"performance_probes_enabled\": false") !=
               std::string::npos &&
               json_text.find(
                   "\"pipeline_complete\": {\"sample_count\": 0") !=
                   std::string::npos,
           "关闭探针的 JSON 必须显式区分未测量与零耗时");
    std::filesystem::remove_all(root, ignored);
}

void test_report_preserves_same_frame_source_timing_fields() {
    OwnedDebugPairTestRoot owned_root;
    std::string error;
    const bool root_created = create_owned_debug_pair_test_root(
        owned_root, error);
    expect(root_created, "同帧时间证据测试应建立本轮独占临时根: " + error);
    if (!root_created) return;

    DebugReportConfig config;
    config.csv_path = utf8_path((owned_root.path / "runtime.csv"));
    config.json_path = utf8_path((owned_root.path / "runtime.json"));
    config.session_id = "same-frame-source-timing";
    config.max_samples = 3;
    std::array<RuntimePipelineSample, 3> samples{
        make_sample(101, 1.0, true),
        make_sample(102, 1.0, true),
        make_sample(103, 1.0, true)};
    auto& first = samples[0].frame_timing;
    first.source_sequence = 18446744073709551613ULL;
    first.source_sequence_valid = true;
    first.source_timecode = -9007199254740993LL;
    first.source_timecode_valid = true;
    first.source_timestamp = 9007199254740993LL;
    first.source_timestamp_valid = true;
    first.source_steady_ns = 18014398509481983LL;
    first.source_steady_valid = true;
    first.capture_steady_ns = 18014398509492987LL;
    first.capture_steady_valid = true;
    first.observation_steady_ns = 18014398509481983LL;
    first.observation_steady_valid = true;
    first.control_steady_ns = 18014398509503991LL;
    first.control_steady_valid = true;
    samples[0].profile.source_clock_session_id = 18446744073709551611ULL;
    samples[0].aim_observation_epoch = 18446744073709551611ULL;
    auto& first_background = samples[0].background_motion_x;
    first_background.status = AimBackgroundMotionStatus::VALID;
    first_background.previous_sequence = 100;
    first_background.sequence = 101;
    first_background.previous_captured_at = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(18014398509471983LL));
    first_background.captured_at = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(18014398509481983LL));
    first_background.observation_epoch = samples[0].aim_observation_epoch;
    // VALID 真零不能被报告成未测得；质量和消费状态与数值独立保存。
    first_background.dx_roi_pixels = 0.0f;
    first_background.min_response = 0.75f;
    first_background.disagreement_roi_pixels = 0.125f;
    first_background.usable_patch_count = 2;
    samples[0].aim_control.background_motion_use_x = AimBackgroundMotionUse::CONSUMED;
    samples[0].aim_control.observer_camera_motion_x_source_pixels = 0.0f;
    samples[0].aim_control.observer_target_velocity_x_counts_per_second = 12.5f;
    // 独立份额哨兵防止误导出相邻阶段，第三帧继续检验缺席默认值。
    // 执行角色为报告快照；大于 float 精确范围的 double 哨兵禁止窄化。
    samples[0].aim_control.execution_proportional_x_counts = -2.125f;
    samples[0].aim_control.residual_role_x = true;
    samples[0].aim_control.residual_background_role_x = true;
    samples[0].aim_control.execution_world_preview_x_counts = 16777217.125;
    samples[0].aim_control.execution_unseen_command_x_counts = -16777219.375;
    samples[0].aim_control.history_adjusted_x_counts = -6.25f;
    samples[0].aim_control.filtered_integral_x_counts = 1.75f;
    samples[0].aim_control.pre_eligibility_filtered_x_counts = -7.625f;
    samples[0].aim_control.target_motion_maintenance_x_counts = 8.5f;
    samples[0].aim_control.error_derivative_x_source_pixels_per_second = -91.125f;
    samples[0].aim_control.filter_reset_x = true;
    samples[0].aim_control.opening_weight_x = 0.375f;
    samples[0].profile.background_motion_ms = 0.125;
    AimFrame motion_frame;
    motion_frame.recoil_y_owned = true;
    auto& external = motion_frame.external_motion;
    external.enabled = external.complete = true;
    external.covered_from = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(18014398509471983LL));
    external.covered_until = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(18014398509503991LL));
    for (std::uint64_t index = 0; index < 10; ++index) {
        external.events.push_back({9007199254740993ULL + index,
            std::chrono::steady_clock::time_point(std::chrono::nanoseconds(18014398509481983LL + index)),
            static_cast<int>(index), -static_cast<int>(index),
            std::chrono::steady_clock::time_point(std::chrono::nanoseconds(18014398509471983LL + index))});
    }
    external.revision = external.events.back().id;
    samples[0].aim_motion.capture(motion_frame);
    static_assert(std::is_trivially_copyable_v<RuntimeAimMotionEvidence>);
    expect(samples[0].aim_motion.event_count == 8 &&
               samples[0].aim_motion.events_truncated &&
               samples[0].aim_motion.source_event_count == 10 &&
               samples[0].aim_motion.events.front().id == 9007199254740995ULL &&
               samples[0].aim_motion.events.back().id == external.revision &&
               samples[0].aim_motion.events.front().dx_counts == 2 &&
               samples[0].aim_motion.events.front().dy_counts == -2,
           "同帧外部账只截取固定8条尾部并保留截断与源总数，不复制整个队列");
    // 后续改变原动态账，已经进入固定大小样本的尾部不能跟随修改。
    motion_frame.recoil_y_owned = false;
    external.events.clear();
    external.revision = 0;
    samples[1].aim_motion.capture(motion_frame);
    external.complete = false;
    RuntimeAimMotionEvidence incomplete_motion;
    incomplete_motion.capture(motion_frame);
    expect(incomplete_motion.recorded && incomplete_motion.external_enabled &&
               !incomplete_motion.external_complete && incomplete_motion.event_count == 0 &&
               samples[1].aim_motion.external_complete && samples[1].aim_motion.event_count == 0 &&
               !samples[2].aim_motion.recorded,
           "外部账缺失、已测真零与未经过Aim必须不同，源complete不能因无事件补真");
    incomplete_motion = samples[0].aim_motion;
    incomplete_motion.capture(motion_frame);
    expect(!incomplete_motion.events_truncated && incomplete_motion.events.front().id == 0,
           "重复采样为空时清除上次尾部，不能泄漏旧事件");

    // 第二帧保留相邻大整数；源序号和映射无效时不能借本地序号或上一帧补齐。
    auto& second = samples[1].frame_timing;
    second.source_timecode = -9007199254740992LL;
    second.source_timecode_valid = true;
    second.source_timestamp = 9007199254740994LL;
    second.source_timestamp_valid = true;
    second.capture_steady_ns = 18014398509492988LL;
    second.capture_steady_valid = true;
    second.observation_steady_ns = 18014398509492988LL;
    second.observation_steady_valid = true;
    second.control_steady_ns = 18014398509503992LL;
    second.control_steady_valid = true;
    samples[1].profile.source_timing_valid = false;
    samples[1].profile.source_clock_session_id = 18446744073709551612ULL;
    samples[1].aim_observation_epoch = 18446744073709551612ULL;
    auto& second_background = samples[1].background_motion_x;
    second_background.status = AimBackgroundMotionStatus::INVALID_PAIR;
    second_background.previous_sequence = 9007199254740993ULL;
    second_background.sequence = 9007199254740994ULL;
    second_background.previous_captured_at = first_background.captured_at;
    second_background.captured_at = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(18014398509492988LL));
    second_background.observation_epoch = samples[1].aim_observation_epoch;
    second_background.dx_roi_pixels = -2.5f;
    second_background.min_response = 0.5f;
    second_background.disagreement_roi_pixels = 0.25f;
    second_background.usable_patch_count = 2;
    samples[1].aim_control.background_motion_use_x = AimBackgroundMotionUse::INVALID;
    samples[1].aim_control.observer_camera_motion_x_source_pixels = -1.25f;
    samples[1].aim_control.observer_target_velocity_x_counts_per_second = -3.5f;
    samples[1].aim_control.execution_proportional_x_counts = 4.875f;
    samples[1].aim_control.residual_role_x = true;
    samples[1].aim_control.residual_background_role_x = false;
    samples[1].aim_control.execution_world_preview_x_counts = -3.625;
    samples[1].aim_control.execution_unseen_command_x_counts = 5.125;
    samples[1].aim_control.history_adjusted_x_counts = 2.125f;
    samples[1].aim_control.filtered_integral_x_counts = -4.75f;
    samples[1].aim_control.pre_eligibility_filtered_x_counts = 9.875f;
    samples[1].aim_control.target_motion_maintenance_x_counts = 3.25f;
    samples[1].aim_control.error_derivative_x_source_pixels_per_second = 47.875f;
    samples[1].aim_control.filter_reset_x = false;
    samples[1].aim_control.opening_weight_x = 0.625f;
    samples[1].profile.background_motion_ms = 0.25;
    // 第三帧全部时间证据缺席，默认零值必须与显式 false 一起导出。
    samples[2].profile.source_timing_valid = false;
    samples[2].profile.source_clock_session_id = 0;
    {
        DebugReport report;
        const bool started = report.start(config, error);
        expect(started, "同帧时间证据报告应通过公有接口启动: " + error);
        if (started) {
            report.ingest(samples);
            RuntimeSnapshot final_snapshot;
            final_snapshot.source_sequence = 777;
            final_snapshot.source_sequence_valid = true;
            final_snapshot.source_timecode = -888;
            final_snapshot.source_timecode_valid = true;
            final_snapshot.source_timestamp = 999;
            final_snapshot.source_timestamp_valid = true;
            final_snapshot.last_profile.source_clock_session_id = 444;
            expect(report.finalize(final_snapshot, error),
                   "同帧时间证据报告应通过公有接口发布: " + error);
            expect(report.summary().background_motion.sample_count == 3 &&
                       report.summary().background_motion.mean_ms == 0.125 &&
                       report.summary().background_motion.max_ms == 0.25,
                   "背景测量耗时必须进入同一公开报告的独立统计，不能并入Aim或遗漏");
        }
    }

    std::ifstream csv(std::filesystem::u8path(config.csv_path), std::ios::binary);
    std::ifstream json(std::filesystem::u8path(config.json_path), std::ios::binary);
    const std::string csv_text(
        (std::istreambuf_iterator<char>(csv)),
        std::istreambuf_iterator<char>());
    const std::string json_text(
        (std::istreambuf_iterator<char>(json)),
        std::istreambuf_iterator<char>());
    csv.close();
    json.close();
    const auto split_csv_row = [](std::string_view row) {
        std::vector<std::string> cells;
        std::string cell;
        bool quoted = false;
        for (std::size_t index = 0; index < row.size(); ++index) {
            const char character = row[index];
            if (character == '"') {
                if (quoted && index + 1 < row.size() && row[index + 1] == '"') {
                    cell += '"';
                    ++index;
                } else {
                    quoted = !quoted;
                }
            } else if (character == ',' && !quoted) {
                cells.push_back(cell);
                cell.clear();
            } else if (character != '\r') {
                cell += character;
            }
        }
        cells.push_back(cell);
        return cells;
    };
    std::vector<std::string> header;
    std::vector<std::vector<std::string>> csv_rows;
    std::istringstream csv_lines(csv_text);
    std::string line;
    while (std::getline(csv_lines, line)) {
        if (line.starts_with("sequence,capture_ms")) {
            header = split_csv_row(line);
        } else if (!header.empty() && !line.empty() && line[0] != '#') {
            csv_rows.push_back(split_csv_row(line));
        }
    }
    // 样本边界由对象起始标记确定，不依赖 JSON 排版或最终快照中的值。
    std::vector<std::string> json_rows;
    const auto samples_begin = json_text.find("\"samples\": [");
    auto sample_begin = samples_begin == std::string::npos
        ? std::string::npos
        : json_text.find("{\"sequence\":", samples_begin);
    while (sample_begin != std::string::npos) {
        const auto next_sample = json_text.find("{\"sequence\":", sample_begin + 1);
        json_rows.push_back(json_text.substr(sample_begin, next_sample - sample_begin));
        sample_begin = next_sample;
    }
    const auto json_scalar = [](const std::string& row, std::string_view name) {
        const std::string key = "\"" + std::string(name) + "\":";
        const auto position = row.find(key);
        if (position == std::string::npos) return std::string{};
        const auto begin = row.find_first_not_of(" \t", position + key.size());
        if (begin == std::string::npos) return std::string{};
        const auto delimiter = row.find_first_of(",}", begin);
        const auto end = row.find_last_not_of(" \t\r", delimiter - 1);
        return row.substr(begin, end - begin + 1);
    };
    struct ExpectedField {
        std::string_view name;
        std::array<std::string_view, 3> values;
        bool json_quoted;
    };
    const ExpectedField fields[]{
        {"sequence", {"101", "102", "103"}, false},
        {"source_sequence", {"18446744073709551613", "0", "0"}, true},
        {"source_sequence_valid", {"true", "false", "false"}, false},
        {"source_timecode", {"-9007199254740993", "-9007199254740992", "0"}, true},
        {"source_timecode_valid", {"true", "true", "false"}, false},
        {"source_timestamp", {"9007199254740993", "9007199254740994", "0"}, true},
        {"source_timestamp_valid", {"true", "true", "false"}, false},
        {"source_time_steady_ns", {"18014398509481983", "0", "0"}, true},
        {"source_time_steady_ns_valid", {"true", "false", "false"}, false},
        {"capture_steady_ns", {"18014398509492987", "18014398509492988", "0"}, true},
        {"capture_steady_ns_valid", {"true", "true", "false"}, false},
        {"aim_observation_steady_ns", {"18014398509481983", "18014398509492988", "0"}, true},
        {"aim_observation_steady_ns_valid", {"true", "true", "false"}, false},
        {"control_steady_ns", {"18014398509503991", "18014398509503992", "0"}, true},
        {"control_steady_ns_valid", {"true", "true", "false"}, false},
        {"source_clock_session_id", {"18446744073709551611", "18446744073709551612", "0"}, true},
        {"aim_observation_epoch", {"18446744073709551611", "18446744073709551612", "0"}, true},
        {"aim_background_motion_status_x", {"VALID", "INVALID_PAIR", "MISSING"}, true},
        {"aim_background_previous_sequence", {"100", "9007199254740993", "0"}, true},
        {"aim_background_sequence", {"101", "9007199254740994", "0"}, true},
        {"aim_background_previous_captured_at_ns", {"18014398509471983", "18014398509481983", "0"}, true},
        {"aim_background_captured_at_ns", {"18014398509481983", "18014398509492988", "0"}, true},
        {"aim_background_observation_epoch", {"18446744073709551611", "18446744073709551612", "0"}, true},
        {"aim_background_dx_roi_pixels", {"0", "-2.5", "0"}, false},
        {"aim_background_min_response", {"0.75", "0.5", "0"}, false},
        {"aim_background_disagreement_roi_pixels", {"0.125", "0.25", "0"}, false},
        {"aim_background_usable_patch_count", {"2", "2", "0"}, false},
        {"aim_background_motion_use_x", {"CONSUMED", "INVALID", "NOT_EVALUATED"}, true},
        {"aim_observer_camera_motion_x_source_pixels", {"0", "-1.25", "0"}, false},
        {"aim_observer_target_velocity_x_counts_per_second", {"12.5", "-3.5", "0"}, false},
        {"aim_execution_proportional_x_counts", {"-2.125", "4.875", "0"}, false},
        {"aim_residual_role_x", {"true", "true", "false"}, false},
        {"aim_residual_background_role_x", {"true", "false", "false"}, false},
        {"aim_execution_world_preview_x_counts", {"16777217.125", "-3.625", "0"}, false},
        {"aim_execution_unseen_command_x_counts", {"-16777219.375", "5.125", "0"}, false},
        {"aim_history_adjusted_x_counts", {"-6.25", "2.125", "0"}, false},
        {"aim_filtered_integral_x_counts", {"1.75", "-4.75", "0"}, false},
        {"aim_pre_eligibility_filtered_x_counts", {"-7.625", "9.875", "0"}, false},
        {"aim_target_motion_maintenance_x_counts", {"8.5", "3.25", "0"}, false},
        {"aim_error_derivative_x_source_pixels_per_second", {"-91.125", "47.875", "0"}, false},
        {"aim_filter_reset_x", {"true", "false", "false"}, false},
        {"aim_opening_weight_x", {"0.375", "0.625", "0"}, false},
        {"background_motion_ms", {"0.125", "0.25", "0"}, false},
        {"aim_input_motion_recorded", {"true", "true", "false"}, false},
        {"aim_recoil_y_owned", {"true", "false", "false"}, false},
        {"aim_external_motion_enabled", {"true", "true", "false"}, false},
        {"aim_external_motion_complete", {"true", "true", "false"}, false},
        {"aim_external_motion_revision", {"9007199254741002", "0", "0"}, true},
        {"aim_external_motion_covered_from_ns", {"18014398509471983", "18014398509471983", "0"}, true},
        {"aim_external_motion_covered_until_ns", {"18014398509503991", "18014398509503991", "0"}, true},
        {"aim_external_motion_source_event_count", {"10", "0", "0"}, true},
        {"aim_external_motion_source_first_event_id", {"9007199254740993", "0", "0"}, true},
        {"aim_external_motion_event_count", {"8", "0", "0"}, false},
        {"aim_external_motion_events_truncated", {"true", "false", "false"}, false}};
    expect(csv_rows.size() == samples.size() && json_rows.size() == samples.size(),
           "CSV/JSON 必须分别导出三条同帧时间证据样本");
    for (std::size_t index = 0; index < samples.size(); ++index) {
        if (index >= csv_rows.size() || index >= json_rows.size()) break;
        expect(csv_rows[index].size() == header.size(),
               "同帧时间证据 CSV 每行列数必须与样本头一致");
        for (const auto& field : fields) {
            const auto found = std::find(header.begin(), header.end(), field.name);
            const auto column = static_cast<std::size_t>(found - header.begin());
            const std::string expected(field.values[index]);
            const std::string context = "，样本=" + std::to_string(index + 101) +
                "，字段=" + std::string(field.name);
            expect(found != header.end() && column < csv_rows[index].size() &&
                       csv_rows[index][column] == expected,
                   "CSV 必须精确保留该样本的整数和有效性，不能取最终快照" + context);
            const std::string expected_json = field.json_quoted
                ? "\"" + expected + "\"" : expected;
            expect(json_scalar(json_rows[index], field.name) == expected_json,
                   "JSON 必须逐样本保留整数字符串和布尔有效性，不能发生浮点舍入" + context);
        }
    }

    const auto event_header = std::find(header.begin(), header.end(), "aim_external_motion_events");
    const auto event_column = static_cast<std::size_t>(event_header - header.begin());
    std::ostringstream expected_events;
    expected_events << '[';
    for (std::uint64_t index = 2; index < 10; ++index) {
        if (index != 2) expected_events << ',';
        expected_events << "{\"id\":\"" << 9007199254740993ULL + index
                        << "\",\"issued_at_ns\":\"" << 18014398509471983LL + index
                        << "\",\"completed_at_ns\":\"" << 18014398509481983LL + index
                        << "\",\"dx_counts\":" << index
                        << ",\"dy_counts\":-" << index << '}';
    }
    expected_events << ']';
    for (std::size_t index = 0; index < samples.size(); ++index) {
        if (index >= csv_rows.size() || index >= json_rows.size()) break;
        const auto expected = index == 0 ? expected_events.str() : "[]";
        expect(event_header != header.end() && event_column < csv_rows[index].size() &&
                   csv_rows[index][event_column] == expected &&
                   json_rows[index].find("\"aim_external_motion_events\": " + expected) != std::string::npos,
               "固定外部事件尾部CSV须正确转义为一个可解析单元，JSON保留同一顺序/大整数/提交与完成时刻");
    }

    error.clear();
    expect(cleanup_owned_debug_pair_test_root(owned_root, error),
           "同帧时间证据测试只能清理本轮独占临时根: " + error);
}

void test_shared_success_semantics() {
    RuntimePipelineSample disabled_mouse = make_sample(1, 1.0, true);
    disabled_mouse.mouse_status = MouseStatus::DISABLED;
    disabled_mouse.mouse_sent = false;
    expect(debug_sample_succeeded(disabled_mouse),
           "未发送命令时禁用 Mouse 是合法成功样本");
    disabled_mouse.mouse_sent = true;
    expect(!debug_sample_succeeded(disabled_mouse),
           "实际发送命令时 Mouse 必须处于 READY");
    RuntimePipelineSample failed = make_sample(2, 1.0, false);
    expect(!debug_sample_succeeded(failed),
           "Detector 或 Aim 失败不得进入成功耗时分位数");
}

void test_report_captures_optional_aim_startup_config() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error),
           "Aim快照测试须创建本轮独立临时根");
    if (owned.path.empty() || !std::filesystem::exists(owned.owner_path)) return;
    DebugReport report;
    DebugReportConfig config;
    config.csv_path = utf8_path((owned.path / "aim.csv"));
    config.json_path = utf8_path((owned.path / "aim.json"));
    for (int mode = 0; mode < 5; ++mode) {
        config.aim_config.reset();
        config.auto_stop_config.reset();
        if (mode < 4) {
            config.auto_stop_config = AutoStopConfig{true, 0x05};
            AimConfig aim;
            aim.enable_delay_compensation = (mode & 1) != 0;
            aim.enable_prediction = (mode & 2) != 0;
            aim.smoothing = 0.375f;
            aim.counts_per_pixel_x = 0.125f;
            aim.counts_per_pixel_y = 0.75f;
            aim.control_delay_ms = 15.0f;
            aim.max_delay_compensation_ms = 44.0f;
            aim.max_counts_per_frame = 14.0f;
            aim.person_class_ids = {0, 2};
            aim.head_class_ids = {1, 3};
            config.aim_config = aim;
        }
        expect(report.start(config, error), "四组合及未提供快照均可启动报告");
        if (!report.active()) continue;
        // start必须值拷贝；后续编辑UI候选不能改写已运行会话的报告。
        if (config.aim_config) {
            config.auto_stop_config->enabled = false;
            config.auto_stop_config->activation_virtual_key = 0;
            config.aim_config->enable_prediction = !(mode & 2);
            config.aim_config->counts_per_pixel_x = 9.0f;
            config.aim_config->person_class_ids = {9};
        }
        RuntimeSnapshot snapshot;
        snapshot.auto_stop.status = AutoStopStatus::AWAITING_VALIDATION;
        snapshot.auto_stop.device_protocol_available = true;
        snapshot.auto_stop.telemetry_available = mode > 0 && mode < 4;
        if (mode == 2 || mode == 3) {
            snapshot.auto_stop.status = AutoStopStatus::ESTIMATED;
            snapshot.auto_stop.request_id = 71;
            snapshot.auto_stop.requests = 3;
            snapshot.auto_stop.completed = 1;
            snapshot.auto_stop.canceled = 2;
            snapshot.auto_stop.aim_skips = 4;
            snapshot.auto_stop.acknowledged_commands = 5;
            snapshot.auto_stop.cleanup_attempts = 2;
            snapshot.auto_stop.cleanup_failures = 1;
            snapshot.auto_stop.release_commands = 2;
            snapshot.auto_stop.arbiter_wait_samples = 6;
            snapshot.auto_stop.cleanup_unknown = true;
            snapshot.auto_stop.max_release_overshoot_ns = mode == 2 ? 12000 : 0;
            snapshot.auto_stop.max_ack_wait_ns = mode == 2 ? 34000 : 0;
            snapshot.auto_stop.max_arbiter_wait_ns = mode == 2 ? 56000 : 0;
        }
        expect(report.finalize(snapshot, error), "Aim启动快照须随报告成功落盘");
        std::ifstream json_file(std::filesystem::u8path(config.json_path), std::ios::binary);
        std::ifstream csv_file(std::filesystem::u8path(config.csv_path), std::ios::binary);
        const std::string json((std::istreambuf_iterator<char>(json_file)), {});
        const std::string csv((std::istreambuf_iterator<char>(csv_file)), {});
        expect(json.find("\"schema\": 20") != std::string::npos,
               "可选Aim配置只作schema20增量元数据");
        if (mode == 4) {
            expect(json.find("\"auto_stop\"") == std::string::npos &&
                       csv.find("# auto_stop,") == std::string::npos,
                   "未提供辅助配置时不得虚构默认值或前会话配置");
            expect(json.find("\"aim_config\"") == std::string::npos &&
                       csv.find("# aim_config,") == std::string::npos,
                   "未提供快照的调用者不得误报默认或前会话Aim配置");
            continue;
        }
        expect(json.find("\"auto_stop\": {\"schema\":2,\"enabled\":true,\"activation_virtual_key\":5") != std::string::npos &&
                   json.find("\"stop_evidence_available\":false,\"fire_permitted\":false") != std::string::npos &&
                   csv.find("# auto_stop,") != std::string::npos,
               "辅助元数据须冻结启动配置且区分协议能力与停稳证据，CSV/JSON同时留档");
        // 字段可增量扩展；只在本对象中核对值，不要求请求ID与计数紧邻。
        const auto stop_begin = json.find("\"auto_stop\": {");
        const auto stop_json = stop_begin == std::string::npos ? std::string{} :
            json.substr(stop_begin, json.find('\n', stop_begin) - stop_begin);
        if (mode == 0) {
            expect(stop_json.find("\"telemetry_available\":false,\"request_id\":null,") != std::string::npos &&
                       stop_json.find("\"requests\":null,") != std::string::npos &&
                       json.find("\"cleanup_unknown\":null") != std::string::npos &&
                       csv.find("\"\"requests\"\":null") != std::string::npos,
                   "没有执行采集时必须报告未知，不能把默认零计数当实测");
        } else if (mode == 1) {
            expect(stop_json.find("\"telemetry_available\":true,\"request_id\":null,") != std::string::npos &&
                       stop_json.find("\"requests\":0,") != std::string::npos &&
                       json.find("\"max_release_overshoot_ns\":null,\"max_ack_wait_ns\":null,\"max_arbiter_wait_ns\":null") != std::string::npos,
                   "已采集但无请求可记录零计数，没有耗时样本仍须为null");
        } else {
            expect(json.find("\"status\":\"ESTIMATED\"") != std::string::npos &&
                       stop_json.find("\"request_id\":71,") != std::string::npos &&
                       stop_json.find("\"requests\":3,\"completed\":1,\"canceled\":2,\"aim_skips\":4") != std::string::npos &&
                       json.find("\"acknowledged_commands\":5,\"cleanup_attempts\":2,\"cleanup_failures\":1,\"release_commands\":2,\"arbiter_wait_samples\":6") != std::string::npos &&
                       json.find("\"cleanup_unknown\":true") != std::string::npos &&
                       csv.find("\"\"cleanup_unknown\"\":true") != std::string::npos,
                   "schema2必须保留实际计数和清理未知状态，预计完成不能变成停稳或开火许可");
            const std::string durations = mode == 2
                ? "\"max_release_overshoot_ns\":12000,\"max_ack_wait_ns\":34000,\"max_arbiter_wait_ns\":56000"
                : "\"max_release_overshoot_ns\":0,\"max_ack_wait_ns\":0,\"max_arbiter_wait_ns\":0";
            expect(json.find(durations) != std::string::npos,
                   "有样本的最大耗时须原样保存，真实零值不能与未采集混淆");
        }
        const auto begin = json.find("\"aim_config\": {");
        const auto end = json.find('}', begin);
        const std::string captured = begin == std::string::npos ? "" :
            json.substr(begin, end - begin + 1);
        const std::string delay = (mode & 1) ? "true" : "false";
        const std::string prediction = (mode & 2) ? "true" : "false";
        expect(captured.find("\"enable_delay_compensation\":" + delay) != std::string::npos &&
                   captured.find("\"enable_prediction\":" + prediction) != std::string::npos &&
                   captured.find("\"counts_per_pixel_x\":0.125") != std::string::npos &&
                   captured.find("\"counts_per_pixel_y\":0.75") != std::string::npos &&
                   captured.find("\"smoothing\":0.375") != std::string::npos &&
                   captured.find("\"max_counts_per_frame\":14") != std::string::npos &&
                   captured.find("\"control_delay_ms\":15") != std::string::npos &&
                   captured.find("\"max_delay_compensation_ms\":44") != std::string::npos &&
                   captured.find("\"person_class_ids\":[0,2]") != std::string::npos &&
                   captured.find("\"head_class_ids\":[1,3]") != std::string::npos,
               "保存再读取必须保留本次启动的四组合、分轴值和分类数组");
        expect(csv.find("# aim_config,") != std::string::npos &&
                   csv.find("\"\"enable_prediction\"\":" + prediction) != std::string::npos &&
                   captured.find("mouse") == std::string::npos,
               "CSV注释对应同一快照且Aim配置不包含Mouse身份");
    }
    expect(cleanup_owned_debug_pair_test_root(owned, error),
           "Aim快照测试仅清理本轮owned临时根");
}

void test_trigger_startup_and_final_metadata() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error), "Trigger报告创建独立临时根");
    if (owned.path.empty() || !std::filesystem::exists(owned.owner_path)) return;
    DebugReportConfig config;
    config.csv_path = utf8_path((owned.path / "trigger.csv"));
    config.json_path = utf8_path((owned.path / "trigger.json"));
    for (int mode = 0; mode < 5; ++mode) {
        config.trigger_config.reset();
        if (mode != 0) {
            TriggerConfig trigger;
            trigger.range_percent = 63.0f;
            trigger.enabled = true;
            trigger.fire_enabled = (mode % 2) == 0;
            trigger.random_timing_enabled = (mode % 2) != 0;
            trigger.fire_mode = TriggerFireMode::AUTOMATIC;
            trigger.head_width_percent = 37.5f;
            trigger.body_height_percent = 72.0f;
            trigger.fire_delay_ms = 43;
            trigger.shot_interval_ms = 157;
            trigger.person_class_ids = {0, 2};
            trigger.head_class_ids = {1, 3};
            config.trigger_config = trigger;
        }
        DebugReport report;
        expect(report.start(config, error), "Trigger报告启动");
        if (config.trigger_config) {
            config.trigger_config->fire_delay_ms = 999;
            config.trigger_config->fire_enabled = !config.trigger_config->fire_enabled;
            config.trigger_config->random_timing_enabled = !config.trigger_config->random_timing_enabled;
        }
        RuntimeSnapshot snapshot;
        snapshot.trigger_telemetry_available = mode >= 2;
        if (mode >= 3) {
            snapshot.trigger.phase = TriggerPhase::FAULT;
            snapshot.trigger.reason = TriggerReason::UNKNOWN_RECEIPT;
            snapshot.trigger.region = TriggerRegion::BODY;
            snapshot.trigger.command_id = 73;
            snapshot.trigger.candidate_id = 9;
            snapshot.trigger.observation_epoch = 2;
            snapshot.trigger.observation_sequence = 81;
            snapshot.trigger.stop_request_id = 62;
            snapshot.trigger.normalized_margin = 0.25f;
            snapshot.trigger.faulted = true;
            snapshot.trigger.button_may_be_down = true;
            snapshot.source_context.available = mode == 3;
            snapshot.source_context.focused = mode == 3;
            snapshot.source_context.session_id = 91;
            snapshot.source_context.sequence = 14;
            snapshot.source_context.age_ms = mode == 3 ? 20 : 201;
        }
        expect(report.finalize(snapshot, error), "Trigger报告封口");
        std::ifstream json_file(std::filesystem::u8path(config.json_path), std::ios::binary);
        std::ifstream csv_file(std::filesystem::u8path(config.csv_path), std::ios::binary);
        const std::string json((std::istreambuf_iterator<char>(json_file)), {});
        const std::string csv((std::istreambuf_iterator<char>(csv_file)), {});
        expect(json.find("\"schema\": 20") != std::string::npos, "Trigger不改变frame schema20");
        if (mode == 0) {
            expect(json.find("\"trigger\":") == std::string::npos && csv.find("# trigger,") == std::string::npos,
                   "没有启动配置不推断默认Trigger元数据");
            continue;
        }
        const auto begin = json.find("\"trigger\": ");
        expect(begin != std::string::npos, "JSON独立Trigger元数据存在");
        if (begin == std::string::npos) continue;
        const auto object_begin = begin + std::string("\"trigger\": ").size();
        const auto object_end = json.find(",\n", object_begin);
        const auto metadata = json.substr(object_begin, object_end - object_begin);
        std::string escaped;
        for (const char c : metadata) { escaped += c; if (c == '"') escaped += '"'; }
        expect(csv.find("# trigger,\"" + escaped + "\"") != std::string::npos,
               "CSV和JSON输出同一份完整Trigger元数据");
        expect(metadata.find("\"schema\":1") != std::string::npos &&
               metadata.find("\"range_percent\":63") != std::string::npos &&
               metadata.find("\"fire_delay_ms\":43") != std::string::npos &&
               metadata.find("\"shot_interval_ms\":157") != std::string::npos &&
               metadata.find("\"head_width_percent\":37.5") != std::string::npos &&
               metadata.find("\"body_height_percent\":72") != std::string::npos &&
               metadata.find("\"fire_mode\":\"AUTOMATIC\"") != std::string::npos &&
               metadata.find("\"head_class_ids\":[1,3]") != std::string::npos,
               "报告绑定真实启动范围、时序、模式、类别，不跟随后续config修改");
        expect(metadata.find((mode % 2) == 0 ? "\"fire_enabled\":true" : "\"fire_enabled\":false") != std::string::npos &&
                   metadata.find((mode % 2) == 0 ? "\"random_timing_enabled\":false" : "\"random_timing_enabled\":true") != std::string::npos,
               "报告绑定实际启动开火开关与随机时序，不能只报告被随机策略覆盖的fire_delay_ms");
        expect(metadata.find("token") == std::string::npos && metadata.find("host") == std::string::npos,
               "源状态元数据不含认证或网络身份字段");
        if (mode == 1) {
            expect(metadata.find("\"telemetry_available\":false,\"final\":null") != std::string::npos &&
                   metadata.find("\"focused\":null") != std::string::npos && metadata.find("\"age_ms\":null") != std::string::npos,
                   "缺测不能假装已测DISABLED、无故障或零年龄");
        } else if (mode == 2) {
            expect(metadata.find("\"command_id\":null") != std::string::npos &&
                   metadata.find("\"normalized_margin\":null") != std::string::npos &&
                   metadata.find("\"faulted\":false") != std::string::npos,
                   "已测但没有命令/候选时只保留实际状态，不捏造事件id");
        } else {
            expect(metadata.find("\"command_id\":73") != std::string::npos &&
                   metadata.find("\"stop_request_id\":62") != std::string::npos &&
                   metadata.find("\"reason\":\"UNKNOWN_RECEIPT\"") != std::string::npos &&
                   metadata.find("\"button_may_be_down\":true") != std::string::npos &&
                   metadata.find("\"session_id\":91") != std::string::npos,
                   "最终未知ACK、可能按下与源会话必须保留，不推断已清理");
            expect(metadata.find(mode == 3 ? "\"focused\":true" : "\"focused\":null") != std::string::npos,
                   "源状态过期后不把历史前台当当前焦点");
        }
    }
    expect(cleanup_owned_debug_pair_test_root(owned, error), "Trigger测试只清理本轮owned根");
}


std::string report_text(const std::string& path) {
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), {});
}

void test_session_aggregate_survives_tail_eviction() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error), "全程统计测试创建独占目录");
    if (owned.path.empty()) return;
    DebugReportConfig config;
    config.csv_path = utf8_path((owned.path / "aggregate.csv"));
    config.json_path = utf8_path((owned.path / "aggregate.json"));
    config.max_samples = 2;
    std::vector<RuntimePipelineSample> samples;
    for (std::uint64_t i = 1; i <= 10005; ++i) {
        auto sample = make_sample(i, 3.125, true);
        sample.frame_timing.control_steady_valid = true;
        sample.frame_timing.control_steady_ns = static_cast<std::int64_t>(i) * 8000000;
        sample.profile.mouse_backend_completion_timing_valid = true;
        sample.profile.capture_to_mouse_backend_completion_ms = 7.125;
        sample.profile.control_to_mouse_backend_completion_ms = 2.125;
        if (i == 1) { sample.mouse_sent = true; sample.mouse_status = MouseStatus::SEND_FAILED; }
        samples.push_back(sample);
    }
    DebugReport report;
    expect(report.start(config, error), "全程统计启动");
    report.ingest(samples);
    RuntimeSnapshot final_snapshot;
    final_snapshot.processed_frames = samples.size();
    expect(report.finalize(final_snapshot, error), "全程统计封口");
    const auto json = report_text(config.json_path);
    expect(report.summary().failed_samples == 0 && report.summary().sample_count == 2,
           "旧尾窗继续只统计最后两条成功样本");
    expect(json.find("\"scope\":\"all_ingested_samples\"") != std::string::npos &&
               json.find("\"ingested_samples\":10005") != std::string::npos &&
               json.find("\"successful_samples\":10004") != std::string::npos &&
               json.find("\"failed_samples\":1") != std::string::npos &&
               json.find("\"mouse_sent_not_ready\":1") != std::string::npos,
           "早期Mouse失败不能因10k尾环淘汰或Runtime failed=0而消失");
    expect(json.find("\"p95\":{\"lower_ms\":3,\"upper_ms\":3.25}") != std::string::npos &&
               json.find("\"p99\":{\"lower_ms\":7,\"upper_ms\":7.25}") != std::string::npos &&
               json.find("\"p95\":{\"lower_ms\":2,\"upper_ms\":2.25}") != std::string::npos,
           "三种全程时延必须返回真实秩所在桶区间");
    expect(json.find("\"max_control_gap_ns\":\"8000000\"") != std::string::npos &&
               json.find("\"minute_index\":1") != std::string::npos &&
               json.find("\"partial\":true") != std::string::npos,
           "按源样本控制时间跨分钟且末窗标记不完整分钟");
    expect(report.start(config, error), "同实例第二次启动");
    report.ingest(std::span<const RuntimePipelineSample>(samples.data() + 1, 1));
    expect(report.finalize(final_snapshot, error), "第二次统计封口");
    const auto reset_json = report_text(config.json_path);
    expect(reset_json.find("\"ingested_samples\":1,") != std::string::npos &&
               reset_json.find("\"mouse_sent_not_ready\":0") != std::string::npos,
           "重新start清空旧全程统计");
    expect(cleanup_owned_debug_pair_test_root(owned, error), "全程统计只清理独占目录");
}


std::string aggregate_section(const std::string& json) {
    const auto begin = json.find("  \"session_aggregate\":");
    const auto end = json.find("  \"minute_trend\":", begin);
    expect(begin != std::string::npos && end != std::string::npos, "全程JSON节点必须存在");
    return begin == std::string::npos || end == std::string::npos ? "" : json.substr(begin, end - begin);
}

void test_session_aggregate_boundaries_and_batching() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error), "统计边界创建独占目录");
    if (owned.path.empty()) return;
    DebugReportConfig config;
    config.csv_path = utf8_path((owned.path / "edges.csv"));
    config.json_path = utf8_path((owned.path / "edges.json"));
    config.max_samples = 1;
    std::vector<RuntimePipelineSample> samples;
    for (std::uint64_t i = 1; i <= 100; ++i) {
        auto sample = make_sample(i, i * .25, true);
        sample.frame_timing.control_steady_valid = true;
        sample.frame_timing.control_steady_ns = 100 + static_cast<std::int64_t>(i - 1) * 1000000;
        sample.profile.mouse_backend_completion_timing_valid = false;
        samples.push_back(sample);
    }
    DebugReport report;
    RuntimeSnapshot snapshot;
    expect(report.start(config, error), "桶界启动");
    report.ingest(samples);
    expect(report.finalize(snapshot, error), "桶界封口");
    const auto batched = report_text(config.json_path);
    const auto aggregate_begin = batched.find("  \"session_aggregate\":");
    const auto aggregate_end = batched.find("  \"minute_trend\":");
    std::size_t bucket_position = aggregate_begin;
    int histogram_count = 0;
    for (const std::uint64_t expected_count : {100ULL, 0ULL, 0ULL}) {
        bucket_position = batched.find("\"bucket_counts\":[", bucket_position);
        expect(bucket_position != std::string::npos && bucket_position < aggregate_end,
               "每项全程时延必须导出可合并桶");
        if (bucket_position == std::string::npos || bucket_position >= aggregate_end) break;
        bucket_position += std::string("\"bucket_counts\":[").size();
        const auto end = batched.find(']', bucket_position);
        std::string values = batched.substr(bucket_position, end - bucket_position);
        std::replace(values.begin(), values.end(), ',', ' ');
        std::istringstream input(values);
        std::uint64_t total = 0, value = 0;
        std::size_t size = 0;
        while (input >> value) { total += value; ++size; }
        expect(size == 4097 && total == expected_count,
               "4097桶含overflow且sum必须等于对应valid_samples");
        bucket_position = end;
        ++histogram_count;
    }
    expect(histogram_count == 3 &&
               batched.find("\"bucket_counts\":[", aggregate_end) == std::string::npos,
           "仅全程三项导出桶，分钟行不得复制桶扩大容量");
    expect(batched.find("\"p95\":{\"lower_ms\":23.5,\"upper_ms\":23.75}") != std::string::npos &&
               batched.find("\"p99\":{\"lower_ms\":24.5,\"upper_ms\":24.75}") != std::string::npos &&
               batched.find("\"valid_samples\":0,\"missing_samples\":100") != std::string::npos,
           "边界归上闭桶，缺失backend时间不填零，最近秩独立于桶实现");
    expect(report.start(config, error), "单样本启动");
    for (const auto& sample : samples) report.ingest(std::span(&sample, 1));
    expect(report.finalize(snapshot, error), "单样本封口");
    expect(report_text(config.json_path) == batched, "相同样本分批与逐条全报告字节等价");

    samples.resize(11);
    const std::array<double, 11> values{0, .25, std::nextafter(.25, 1.0), 1024, 1024.25,
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -1, 3.1, 3.2, 3.3};
    const std::array<std::int64_t, 11> times{100, 60000000099LL, 60000000100LL,
        60000000101LL, 180000000100LL, 180000000101LL, 60000000100LL,
        180000000100LL, 180000000101LL, 180000000102LL, 180000000103LL};
    const std::array<std::uint64_t, 11> sequences{1, 2, 2, 1, 8, 9, 10, 11, 12, 13, 14};
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i].sequence = sequences[i];
        samples[i].profile.total_ms = values[i];
        samples[i].frame_timing.control_steady_ns = times[i];
        samples[i].frame_timing.control_steady_valid = i != 5;
    }
    expect(report.start(config, error), "非法值启动");
    report.ingest(samples);
    snapshot.debug_samples_dropped = 7;
    expect(report.finalize(snapshot, error), "非法值最后只留有限样本封口");
    const auto json = report_text(config.json_path);
    expect(json.find("\"valid_samples\":8,\"missing_samples\":0,\"invalid_samples\":3,\"overflow_samples\":1") != std::string::npos &&
               json.find("\"p99\":{\"lower_ms\":1024,\"upper_ms\":null,\"overflow\":true}") != std::string::npos,
           "NaN/Inf/负时延不进桶，超1024不伪装有限分位上界");
    expect(json.find("\"invalid_time_samples\":1,\"regressed_time_samples\":1") != std::string::npos &&
               json.find("\"duplicate_sequences\":1,\"regressed_sequences\":1") != std::string::npos &&
               json.find("\"empty_minutes\":1") != std::string::npos &&
               json.find("\"complete\":false") != std::string::npos &&
               json.find("\"runtime_samples_dropped_lifetime\":7") != std::string::npos,
           "批内分钟边界、空窗、非法/回退时间与序号必须显式标出且保留Runtime丢样作用域");
    expect(aggregate_section(json).find("\"ingested_samples\":11") != std::string::npos,
           "无效时钟只影响分钟归属，不能丢弃已摄入全程计数");
    samples.resize(3);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = make_sample(i + 1, i < 2 ? (std::numeric_limits<double>::max)() : 1.0, true);
        samples[i].frame_timing.control_steady_valid = true;
        samples[i].frame_timing.control_steady_ns = static_cast<std::int64_t>(i) + 100;
        samples[i].profile.mouse_backend_completion_timing_valid = true;
        samples[i].profile.capture_to_mouse_backend_completion_ms = i == 0 ? -1.0 : 2.0;
        samples[i].profile.control_to_mouse_backend_completion_ms = i == 0
            ? std::numeric_limits<double>::quiet_NaN() : 1.0;
    }
    expect(report.start(config, error), "累加溢出启动");
    report.ingest(samples);
    expect(report.finalize(snapshot, error), "累加溢出有限尾样封口");
    const auto overflow = aggregate_section(report_text(config.json_path));
    expect(overflow.find("\"arithmetic_overflow\":true,\"mean_ms\":null") != std::string::npos &&
               overflow.find("\"valid_samples\":2,\"missing_samples\":0,\"invalid_samples\":1") != std::string::npos,
           "有限巨量累加溢出不能写Inf均值，backend两时延独立拒绝非法值");
    expect(report.start(config, error), "空报告启动");
    expect(report.finalize(snapshot, error), "空报告封口");
    const auto empty = report_text(config.json_path);
    expect(empty.find("\"first\": null, \"last\": null") != std::string::npos,
           "没有输出拒绝时不生成虚假的首次或末次故障事件");
    expect(empty.find("\"origin_control_steady_ns\":null") != std::string::npos &&
               empty.find("\"windows\":[]") != std::string::npos &&
               aggregate_section(empty).find("\"p95\":null") != std::string::npos,
           "无样本不制造完整分钟、零时延或分位数");
    expect(cleanup_owned_debug_pair_test_root(owned, error), "统计边界只清理独占目录");
}

void test_session_aggregate_minute_capacity() {
    OwnedDebugPairTestRoot owned;
    std::string error;
    expect(create_owned_debug_pair_test_root(owned, error), "分钟容量创建独占目录");
    if (owned.path.empty()) return;
    DebugReportConfig config;
    config.csv_path = utf8_path((owned.path / "minutes.csv"));
    config.json_path = utf8_path((owned.path / "minutes.json"));
    config.max_samples = 1;
    DebugReport report;
    expect(report.start(config, error), "分钟容量启动");
    for (std::uint64_t i = 0; i < 1442; ++i) {
        auto sample = make_sample(i + 1, 4.0, true);
        sample.frame_timing.control_steady_valid = true;
        sample.frame_timing.control_steady_ns = 100 + static_cast<std::int64_t>(i) * 60000000000LL;
        report.ingest(std::span(&sample, 1));
    }
    RuntimeSnapshot snapshot;
    expect(report.finalize(snapshot, error), "分钟容量封口");
    const auto json = report_text(config.json_path);
    const auto trend = json.substr(json.find("  \"minute_trend\":"));
    expect(aggregate_section(json).find("\"ingested_samples\":1442") != std::string::npos &&
               trend.find("\"windows_omitted\":2") != std::string::npos &&
               trend.find("\"complete\":false") != std::string::npos &&
               trend.find("\"minute_index\":0,") == std::string::npos &&
               trend.find("\"minute_index\":2,") != std::string::npos &&
               trend.find("\"minute_index\":1441,") != std::string::npos,
           "分钟只留1440行且显式截断，全程总体不随分钟环丢失");
    expect(cleanup_owned_debug_pair_test_root(owned, error), "分钟容量只清理独占目录");
}

} // namespace

int main() {
    LogConfig log_config;
    log_config.enable_console = false;
    log_config.enable_file = false;
    log_config.enable_ringbuf = false;
    Log::init(log_config);
    test_session_aggregate_survives_tail_eviction();
    test_session_aggregate_boundaries_and_batching();
    test_session_aggregate_minute_capacity();
    test_report_summary_and_atomic_files();
    test_percentiles_preserve_interpolation_and_success_filter();
    test_report_pair_publish_failure_preserves_previous_pair(false);
    test_report_pair_publish_failure_preserves_previous_pair(true);
    test_utf8_new_report_failure_cleanup_and_retry();
    test_report_keeps_last_samples_across_batches_and_restarts();
    test_report_rejects_invalid_capacity();
    test_aim_lock_active_marker_lifecycle(false);
    test_aim_lock_active_marker_lifecycle(true);
    test_disabled_probes_are_not_reported_as_zero_cost_samples();
    test_report_preserves_same_frame_source_timing_fields();
    test_shared_success_semantics();
    test_report_captures_optional_aim_startup_config();
    test_trigger_startup_and_final_metadata();
    Log::shutdown();
    if (failures != 0) {
        std::cerr << "Debug 测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "Debug 测试全部通过。\n";
    return 0;
}
