#ifndef RUNTIME_H
#define RUNTIME_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "aim/aim.h"
#include "auto_stop/auto_stop.h"
#include "recoil/recoil_worker.h"
#include "recoil/recoil_archive.h"
#include "aim_landmark/aim_landmark.h"
#include "capture/capture.h"
#include "config/config.h"
#include "detector/detector.h"
#include "mouse/mouse.h"
#include "input_training/input_training.h"
#include "movement/movement.h"
#include "source_context/source_context.h"

namespace data_collection { class Collector; struct Config; }
class Runtime;
// 道具短事务借用现有采集和设备；释放只归还内部暂停，不恢复用户已撤销的武装。
class RuntimeGrenadeControl final {
public:
    ~RuntimeGrenadeControl();
    RuntimeGrenadeControl(const RuntimeGrenadeControl&) = delete;
    RuntimeGrenadeControl& operator=(const RuntimeGrenadeControl&) = delete;
    bool valid() const noexcept;
    CaptureStatus grab(CapturedFrame& frame) noexcept;
    source_context::SourceContextSnapshot source_snapshot() const noexcept;
    void finish(bool cleanup_known = true) noexcept;
private:
    friend class Runtime;
    RuntimeGrenadeControl(std::function<bool()> valid,
        std::function<CaptureStatus(CapturedFrame&)> grab,
        std::function<source_context::SourceContextSnapshot()> source,
        std::function<void(bool)> release);
    std::function<bool()> valid_;
    std::function<CaptureStatus(CapturedFrame&)> grab_;
    std::function<source_context::SourceContextSnapshot()> source_;
    std::function<void(bool)> release_;
    std::atomic_bool finished_{false};
};
namespace runtime::detail {
struct StartupAdapter;
std::unique_ptr<Runtime> make_runtime_with_startup_adapter(StartupAdapter adapter);
}

enum class RuntimeState {
    STOPPED,
    STARTING,
    RUNNING,
    STOPPING,
    FAILED,
};

const char* RuntimeStateName(RuntimeState state) noexcept;

enum class DetectorReloadState {
    IDLE,
    LOADING,
    SUCCEEDED,
    FAILED,
};

const char* DetectorReloadStateName(DetectorReloadState state) noexcept;

enum class RuntimeIntentType {
    START,
    STOP,
    ARM_OUTPUT,
    DISARM_OUTPUT,
    INPUT_HEALTH_CHANGED,
    AIM_HOLD_CHANGED,
    EMERGENCY_STOP,
    RESET_EMERGENCY,
    SET_AUTO_STOP_PAUSED,
};

struct RuntimeIntent {
    RuntimeIntentType type = RuntimeIntentType::DISARM_OUTPUT;
    bool active = false;
};

struct PipelineProfile {
    double capture_ms = 0.0;
    double queue_ms = 0.0;
    InferenceProfile detector;
    AimProfile aim;
    // 同帧 CPU 背景观测的完整计算耗时；计入真实 control_at 之前的等待。
    double background_motion_ms = 0.0;
    double mouse_ms = 0.0;
    double total_ms = 0.0;
    SourceTimeBasis source_time_basis = SourceTimeBasis::UNAVAILABLE;
    SourceClockStatus source_clock_status =
        SourceClockStatus::UNSYNCHRONIZED;
    bool source_timing_valid = false;
    double source_to_capture_ms = 0.0;
    double source_to_control_ms = 0.0;
    double source_clock_uncertainty_ms = 0.0;
    double source_clock_round_trip_ms = 0.0;
    double source_clock_rate = 1.0;
    double source_clock_mapping_age_ms = 0.0;
    std::uint64_t source_clock_sample_count = 0;
    std::uint64_t source_clock_session_id = 0;
    // control_at 是 Aim 消费检测结果并开始控制计算的单调时刻；只有实际
    // 尝试发送鼠标命令时，backend completion 三项才有效，未发送帧不是 0 ms。
    bool control_timing_valid = false;
    bool mouse_backend_completion_timing_valid = false;
    bool mouse_protocol_ack_timing_valid = false;
    bool mouse_physical_effect_timing_valid = false;
    double capture_to_control_ms = 0.0;
    double control_to_mouse_backend_completion_ms = 0.0;
    double capture_to_mouse_backend_completion_ms = 0.0;
    double source_to_mouse_backend_completion_ms = 0.0;
    double control_to_mouse_protocol_ack_ms = 0.0;
    double capture_to_mouse_protocol_ack_ms = 0.0;
    double source_to_mouse_protocol_ack_ms = 0.0;
    double control_to_mouse_physical_effect_ms = 0.0;
    double capture_to_mouse_physical_effect_ms = 0.0;
    double source_to_mouse_physical_effect_ms = 0.0;
};

// `total_ms` 必须继续在 Aim/Mouse 完成时封口。该结构只描述随后发生的
// Pipeline 收尾；valid=false 时默认零值不是实测零耗时。snapshot_ms 包含
// debug_ring_ms 与 profile_window_ms，三者是包含关系，禁止直接相加。
struct RuntimeServiceProfile {
    bool valid = false;
    bool preview_attempted = false;
    bool preview_published = false;
    double preview_ms = 0.0;
    double snapshot_ms = 0.0;
    double snapshot_lock_wait_ms = 0.0;
    double debug_ring_ms = 0.0;
    double profile_window_ms = 0.0;
    // 从旧 total_ms 的终点到 Snapshot 解锁，包含 Preview 和原有观测收尾；
    // 刻意排除探针自身的 debug ring finalize，避免自我计时递归。
    double service_tail_ms = 0.0;
    // 从 Pipeline 取到帧到收尾结束，不包含 queue_ms。
    double pipeline_service_ms = 0.0;
    // 从 captured_at 到原有收尾结束；同样不含探针自身 finalize。探针完整
    // 扰动只能由 off/on A/B 的旧 total/queue 对照量化。
    double pipeline_complete_ms = 0.0;
};

// 每个 Pipeline 样本都固化对应输入帧的几何，避免只看最终快照时漏掉
// 网络重连、OBS 场景切换或显示模式变化造成的瞬时坐标漂移。
struct RuntimeFrameGeometry {
    int encoded_width = 0;
    int encoded_height = 0;
    int source_width = 0;
    int source_height = 0;
    int roi_width = 0;
    int roi_height = 0;
    double roi_x = 0.0;
    double roi_y = 0.0;
    double source_pixels_per_pixel_x = 1.0;
    double source_pixels_per_pixel_y = 1.0;
};

inline constexpr std::size_t kRuntimeReportedClassCount = 16;

// 每帧诊断固定保留的检测框数量；超出只计入类别统计，不复制进报告环。
// 坐标是 ROI 像素，与 Aim 的检测输入同一坐标系，便于离线核对误识别/乱锁。
inline constexpr std::size_t kRuntimeReportedDetectionCount = 8;
struct RuntimeDetectionSample {
    int class_id = -1;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float confidence = 0.0f;
};

// 原始源标识与单调时刻绑定实际处理帧，不从异步更新的最新捕获快照补齐。
// 原始时间码/时间戳沿用Capture单位；steady_ns只在当前Runtime会话内比较，
// 不代表曝光、游戏采样或鼠标实际生效。无效值不得补作本地sequence或零时延。
struct RuntimeFrameTimingEvidence {
    std::uint64_t source_sequence = 0;
    bool source_sequence_valid = false;
    std::int64_t source_timecode = 0;
    bool source_timecode_valid = false;
    std::int64_t source_timestamp = 0;
    bool source_timestamp_valid = false;
    std::int64_t source_steady_ns = 0;
    bool source_steady_valid = false;
    std::int64_t capture_steady_ns = 0;
    bool capture_steady_valid = false;
    std::int64_t observation_steady_ns = 0;
    bool observation_steady_valid = false;
    std::int64_t control_steady_ns = 0;
    bool control_steady_valid = false;
};

inline constexpr std::size_t kRuntimeExternalMotionEventCapacity = 8;

// 固化交给Aim的同一份输入账。只保留固定尾部，离线按id去重/查缺；
// truncated只描述导出截断，不能改写源账complete或把缺测当零位移。
struct RuntimeAimMotionEvidence {
    bool recorded = false;
    bool recoil_y_owned = false;
    bool external_enabled = false;
    bool external_complete = false;
    std::uint64_t external_revision = 0;
    std::int64_t covered_from_ns = 0;
    std::int64_t covered_until_ns = 0;
    std::uint64_t source_event_count = 0;
    std::uint64_t source_first_event_id = 0;
    std::uint32_t event_count = 0;
    bool events_truncated = false;
    std::array<ExternalMotionEvent, kRuntimeExternalMotionEventCapacity> events{};

    void capture(const AimFrame& frame) noexcept {
        *this = {};
        recorded = true;
        recoil_y_owned = frame.recoil_y_owned;
        const auto& source = frame.external_motion;
        external_enabled = source.enabled;
        external_complete = source.complete;
        external_revision = source.revision;
        covered_from_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            source.covered_from.time_since_epoch()).count();
        covered_until_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            source.covered_until.time_since_epoch()).count();
        source_event_count = source.events.size();
        source_first_event_id = source.events.empty() ? 0 : source.events.front().id;
        const auto count = source.events.size() < events.size()
            ? source.events.size() : events.size();
        event_count = static_cast<std::uint32_t>(count);
        events_truncated = source.events.size() > count;
        const auto begin = source.events.size() - count;
        for (std::size_t index = 0; index < count; ++index) {
            events[index] = source.events[begin + index];
        }
    }
};

// Runtime 每处理一帧发布一个固定大小的诊断样本。该样本只包含数值和枚举，
// 不持有图像、模型或设备资源，便于在主线程锁外写入报告。
struct RuntimePipelineSample {
    std::uint64_t sequence = 0;
    std::uint64_t aim_observation_epoch = 0;
    AimBackgroundMotionX background_motion_x;
    RuntimeAimMotionEvidence aim_motion;
    RuntimeFrameGeometry geometry;
    RuntimeFrameTimingEvidence frame_timing;
    PipelineProfile profile;
    CaptureStageTiming capture_stages;
    RuntimeServiceProfile service;
    // 固化本帧完成时的累计计数，使 startup/warmup/formal 能以样本边界
    // 做单调差分，不再把最终快照累计值直接除以正式样本数。
    std::uint64_t source_dropped_frames = 0;
    std::uint64_t transport_dropped_frames = 0;
    std::uint64_t transport_invalid_packets = 0;
    std::uint64_t runtime_overwritten_frames = 0;
    DetectionStatus detection_status = DetectionStatus::NOT_RUN;
    AimStatus aim_status = AimStatus::NOT_RUN;
    MouseStatus mouse_status = MouseStatus::CLOSED;
    bool mouse_sent = false;
    // 本帧是否处于人工武装、按住热键且急停未锁存的物理派发窗口。
    // 与 mouse_sent 分离，用于区分控制门已打开但本帧没有命令的情况。
    bool aim_lock_active = false;
    // Aim 诊断只固化固定大小快照，不复制检测容器。control_center 与几何比例
    // 可把 ROI 点、速度和命令统一换算到主机 FOV 口径做双机 A/B。
    float aim_control_center_x = 0.0f;
    float aim_control_center_y = 0.0f;
    float aim_acquisition_range_radius = 0.0f;
    float aim_active_range_radius = 0.0f;
    bool aim_has_target = false;
    bool aim_has_command = false;
    bool aim_range_locked = false;
    bool aim_range_allows_control = false;
    bool aim_base_point_inside_box = false;
    bool aim_prediction_point_outside_box = false;
    bool aim_command_toward_target = false;
    AimTargetSnapshot aim_target;
    AimControlDiagnostics aim_control;
    AimCommand aim_command;
    // 独立视觉 landmark 仅用于同帧诊断；landmark v1 固定不可接入控制。
    aim_landmark::Diagnostic aim_landmark;
    // 分类诊断只保留固定标量；count=0 时对应 confidence=0，避免把无检测
    // 与真实 0 置信度混为一谈，也不把动态检测集合复制进报告环。
    std::uint32_t person_detection_count = 0;
    std::uint32_t head_detection_count = 0;
    float max_person_confidence = 0.0f;
    float max_head_confidence = 0.0f;
    // 固定 0..15 类别槽保留模型原始类别维度，避免身体/头部角色聚合再次
    // 折叠 CT/T 等业务类别；更大 class_id 仍参与角色统计，但不进入此诊断表。
    std::array<std::uint32_t, kRuntimeReportedClassCount>
        detection_count_by_class{};
    std::array<float, kRuntimeReportedClassCount> max_confidence_by_class{};
    // 检测框本体（ROI 像素）只保留前 kRuntimeReportedDetectionCount 个，
    // 供离线核对误识别、重复框和乱锁；不改变 Aim 使用的检测集合。
    std::uint32_t detection_sample_count = 0;
    std::array<RuntimeDetectionSample, kRuntimeReportedDetectionCount>
        detection_samples{};
};

inline constexpr int kRuntimePreviewMaxDimension = 512;
inline constexpr std::size_t kRuntimePreviewMaxDetections = 128;

// 可选诊断预览使用独立固定容量通道，不进入 RuntimeSnapshot 的高频复制。
// bgra 在首次启用时按最大尺寸一次分配，实际有效字节由 width/height 决定。
struct RuntimePreviewFrame {
    // 与 Pipeline 输入帧一致的单调序号，用于保证图像与下列标注同帧。
    std::uint64_t sequence = 0;
    // BGRA 有效区域尺寸，单位为像素；只缩小、不放大，最长边不超过 512。
    int width = 0;
    int height = 0;
    // Capture 交付的原始 BGR ROI 尺寸，Detection 和 Aim 坐标均以此为基准。
    int roi_width = 0;
    int roi_height = 0;
    // 原始 ROI 坐标到 BGRA 预览像素的独立横纵比例。
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    // 主机准星中心在原始 ROI 内的位置，允许落在 ROI 边界之外。
    float control_center_x = 0.0f;
    float control_center_y = 0.0f;
    float aim_acquisition_range_radius = 0.0f;
    float aim_active_range_radius = 0.0f;
    bool aim_range_locked = false;
    bool aim_range_allows_control = false;
    DetectionStatus detection_status = DetectionStatus::NOT_RUN;
    AimStatus aim_status = AimStatus::NOT_RUN;
    std::vector<std::uint8_t> bgra;
    // 检测框仍使用原始 ROI 像素坐标；超出固定容量时仅截断诊断显示。
    std::array<Detection, kRuntimePreviewMaxDetections> detections{};
    std::size_t detection_count = 0;
    bool has_target = false;
    AimTargetSnapshot target;
};

enum class AimDispatchRejection {
    NONE,
    ENTRY_DEADLINE_EXPIRED,
    WAIT_DEADLINE_EXPIRED,
    ACQUIRED_DEADLINE_EXPIRED,
    COMPUTE_DEADLINE_EXPIRED,
    OUTPUT_FAULT,
};

struct AimDispatchRejectionRecord {
    std::uint64_t sequence = 0;
    AimDispatchRejection reason = AimDispatchRejection::NONE;
    double wait_ms = 0.0;
    double observation_age_ms = 0.0;
    bool uses_source_time = false;
};

// 当前 Runtime 会话累计，独立于处理成功数及有界逐帧报告。
struct AimDispatchRejectionSummary {
    std::uint64_t total = 0;
    std::uint64_t entry_deadline_expired = 0;
    std::uint64_t wait_deadline_expired = 0;
    std::uint64_t acquired_deadline_expired = 0;
    std::uint64_t compute_deadline_expired = 0;
    std::uint64_t output_fault = 0;
    AimDispatchRejectionRecord first;
    AimDispatchRejectionRecord last;
};

struct RuntimeSnapshot {
    movement::Snapshot movement;
    bool movement_available = false;
    AimDispatchRejectionSummary aim_dispatch_rejections;
    std::shared_ptr<const input_training::Snapshot> training;
    AutoStopSnapshot auto_stop;
    AutoStopExecutionLog auto_stop_execution_log;
    TriggerSnapshot trigger;
    bool trigger_telemetry_available = false;
    TriggerExecutionLog trigger_execution_log;
    OutputArbiterSnapshot output_arbitration;
    bool output_arbitration_available = false;
    source_context::SourceContextSnapshot source_context;
    // 桥接初始化失败仅降级依赖源状态的能力，不替代 Runtime 致命错误。
    std::string source_context_error;
    std::string gsi_error;
    RecoilSnapshot recoil;
    bool recoil_telemetry_available = false;
    RecoilExecutionLog recoil_execution_log;
    RecoilArchiveStatus recoil_archive;
    weapon::WeaponSnapshot weapon_snapshot;
    std::string recoil_profile_status;
    RuntimeState state = RuntimeState::STOPPED;
    // 同一Runtime对象跨启动递增；旧UI请求不能借同模型重启恢复准入。
    std::uint64_t runtime_generation = 0;
    CaptureStatus capture_status = CaptureStatus::CLOSED;
    DetectionStatus detection_status = DetectionStatus::NOT_RUN;
    AimStatus aim_status = AimStatus::NOT_RUN;
    MouseStatus mouse_status = MouseStatus::CLOSED;
    DetectorReloadState detector_reload_state = DetectorReloadState::IDLE;
    std::string provider;
    // 当前实际服务 Pipeline 的模型，不是 Overlay 中尚未提交的编辑值。
    std::string active_model_path;
    // 当前已加载模型容器字节 SHA-256 与 ONNX names 原始元数据；与 active_model_path 同代更新。
    std::string active_model_sha256;
    std::string active_model_class_names;
    // 模型重载错误独立于 Runtime 致命错误；失败时旧模型继续工作。
    std::string detector_reload_error;
    std::string last_error;
    std::uint64_t detector_generation = 0;
    std::uint64_t captured_frames = 0;
    std::uint64_t processed_frames = 0;
    std::uint64_t failed_frames = 0;
    std::uint64_t source_dropped_frames = 0;
    std::uint64_t duplication_recoveries = 0;
    std::uint64_t transport_dropped_frames = 0;
    std::uint64_t transport_invalid_packets = 0;
    std::uint64_t source_received_frames = 0;
    std::uint64_t source_sequence = 0;
    bool source_sequence_valid = false;
    double source_fps = 0.0;
    std::int64_t source_timecode = 0;
    bool source_timecode_valid = false;
    std::int64_t source_timestamp = 0;
    bool source_timestamp_valid = false;
    std::uint64_t overwritten_frames = 0;
    std::uint64_t mouse_commands = 0;
    std::uint64_t filtered_phantom_head_count = 0;
    std::uint64_t debug_samples_dropped = 0;
    bool preview_enabled = false;
    bool d3d11_cuda_interop = false;
    bool d3d11_directml_interop = false;
    std::uint64_t preview_sampled_frames = 0;
    std::uint64_t preview_dropped_frames = 0;
    std::uint64_t last_sequence = 0;
    int encoded_width = 0;
    int encoded_height = 0;
    int source_width = 0;
    int source_height = 0;
    int capture_roi_width = 0;
    int capture_roi_height = 0;
    double capture_roi_x = 0.0;
    double capture_roi_y = 0.0;
    double source_pixels_per_pixel_x = 1.0;
    double source_pixels_per_pixel_y = 1.0;
    double capture_fps = 0.0;
    double pipeline_p50_ms = 0.0;
    double pipeline_p95_ms = 0.0;
    bool control_latency_available = false;
    std::size_t control_latency_sample_count = 0;
    double control_latency_last_ms = 0.0;
    double control_latency_p50_ms = 0.0;
    double control_latency_p95_ms = 0.0;
    PipelineProfile last_profile;
    bool output_allowed_by_config = false;
    bool input_healthy = false;
    bool output_armed = false;
    bool aim_hold_active = false;
    bool emergency_stopped = false;
    bool visual_output_blocked = false;
    AimResult last_aim;
};

class Runtime {
public:
    // App 注入共享来源时只读取快照；独立入口仍自行管理接收器。
    explicit Runtime(std::shared_ptr<weapon::GsiReceiver> shared_gsi = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    bool start(const AppConfig& config) noexcept;
    bool start(const AppConfig& config,
               std::shared_ptr<IMouseController> input_device,
               std::optional<RecoilArchiveConfig> archive = {}) noexcept;
    void stop() noexcept;
    // 动作参数热更新，只应用于下一轮；停用会取消当前动作并清理。
    bool set_movement_config(const movement::Config& config) noexcept;
    // 只订阅调用方已经打开的设备，停止态也可记录；不启动检测或武装输出。
    bool start_input_training(const std::filesystem::path& directory,
                              std::shared_ptr<IMouseController> input_device = {}) noexcept;
    void stop_input_training() noexcept;
    bool load_input_training(const std::filesystem::path& directory) noexcept;
    // 仅在停止且没有后台线程时接入；采集器不拥有输出设备。
    bool set_data_collector(std::shared_ptr<data_collection::Collector> collector) noexcept;
    // Workspace完成模型/类别校验后提交；与start/stop/reload共用生命周期所有者。
    // expected是发起请求时快照，锁忙或运行/模型已换代时拒绝，不等待停止清理。
    bool start_data_collection(const data_collection::Config& config,
                               const RuntimeSnapshot& expected, std::string& error) noexcept;
    // 仅在 RUNNING 状态接受请求。候选模型异步加载，失败不替换旧模型。
    bool reload_detector(const DetectorConfig& config) noexcept;
    bool post_intent(const RuntimeIntent& intent) noexcept;
    std::shared_ptr<RuntimeGrenadeControl> acquire_grenade_control(
        std::atomic_bool& canceled, std::string& reason, bool require_cpu_roi = true) noexcept;
    // 自动扳机的窄接口；允许键只授予许可，本接口才创建制动请求。
    // 请求编号在一次会话中严格递增。预计完成不等于已停稳或允许开火。
    bool request_auto_stop(std::uint64_t request_id) noexcept;
    void cancel_auto_stop(std::uint64_t request_id) noexcept;
    RecoilExecutionLog recoil_execution_log() const;
    TriggerExecutionLog trigger_execution_log(std::uint64_t after_sequence = 0) const;
    AutoStopExecutionLog auto_stop_execution_log(std::uint64_t after_sequence = 0) const;
    OutputArbiterSnapshot output_arbitration() const;
    RuntimeSnapshot snapshot() const noexcept;
    // 诊断预览默认关闭；启用时最多 10 FPS，最长边 512，且只保留最新同帧图像与标注。
    bool set_preview_enabled(bool enabled) noexcept;
    std::shared_ptr<const RuntimePreviewFrame> preview_frame() const noexcept;
    // 取出自上次调用以来的诊断样本；失败时不影响 Runtime 主链。
    bool drain_pipeline_samples(
        std::vector<RuntimePipelineSample>& samples) noexcept;
    // 切断逐帧诊断生产，保留基本快照与控制；不访问磁盘。
    void set_diagnostics_enabled(bool enabled) noexcept;
    // 冷路径切换自动压枪归档；关闭按固定事件边界封尾，调用方放在后台执行。
    bool set_recoil_archive(std::optional<RecoilArchiveConfig> archive) noexcept;

private:
    friend std::unique_ptr<Runtime> runtime::detail::make_runtime_with_startup_adapter(
        runtime::detail::StartupAdapter adapter);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

#endif // RUNTIME_H
