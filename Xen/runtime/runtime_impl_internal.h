#ifndef RUNTIME_IMPL_INTERNAL_H
#define RUNTIME_IMPL_INTERNAL_H

#include "runtime/runtime.h"
#include "runtime/runtime_internal.h"
#include "runtime/statistics_internal.h"
#include "runtime/startup_internal.h"
#include "runtime/aim_frame_internal.h"
#include "auto_stop/auto_stop_worker.h"
#include "trigger/trigger_worker.h"
#include "recoil/recoil_worker.h"
#include "recoil/recoil_archive.h"
#include "data_collection/data_collection.h"
#include "input_training/input_training.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>

struct Runtime::Impl {
    static constexpr std::size_t kDebugSampleCapacity = 4096;
    using DebugSampleRing = runtime::detail::BoundedSampleRing<
        RuntimePipelineSample, kDebugSampleCapacity>;

    struct SnapshotUpdateResult {
        DebugSampleRing::PendingToken pending_token;
        std::unique_lock<std::mutex> publication_lock;
        double snapshot_ms = 0.0;
        double snapshot_lock_wait_ms = 0.0;
        double debug_ring_ms = 0.0;
        double profile_window_ms = 0.0;
    };

    mutable std::mutex lifecycle_mutex;
    std::uint64_t runtime_generation = 0;
    mutable std::mutex snapshot_mutex;
    // Detector 不支持 detect() 与资源切换并发；候选加载始终在锁外完成。
    mutable std::mutex detector_mutex;
    AppConfig config;
    runtime::detail::StartupAdapter startup_adapter;
    RuntimeSnapshot current_snapshot;
    std::shared_ptr<AutoStopOutputArbiter> output_arbiter;
    // 公有控制入口可与停止并发；原子共享引用保证清理期间对象仍存活。
    std::atomic<std::shared_ptr<AutoStopWorker>> auto_stop_worker;
    std::atomic<std::shared_ptr<TriggerWorker>> trigger_worker;
    std::atomic<std::shared_ptr<movement::Worker>> movement_worker;
    bool movement_start_failed = false;
    std::shared_ptr<weapon::GsiReceiver> gsi_receiver = std::make_shared<weapon::GsiReceiver>();
    bool owns_gsi = true;
    std::atomic<std::shared_ptr<RecoilWorker>> recoil_worker;
    std::optional<RecoilArchiveConfig> recoil_archive_config;
    std::atomic<std::shared_ptr<RecoilBatchArchive>> recoil_archive;
    std::atomic<std::shared_ptr<input_training::Session>> training;
    std::shared_ptr<IMouseController> training_device;
    std::shared_ptr<MotionLedger> motion_ledger;
    std::unordered_map<std::string, std::shared_ptr<const RecoilProfile>> recoil_profiles;
    // 只在启动时写入，并受snapshot_mutex保护；就绪提示按当前武器查询。
    std::unordered_map<std::string, std::string> recoil_profile_statuses;
    std::atomic<std::uint64_t> stop_request_watermark{0};
    runtime::detail::LatestFrameQueue frame_queue;
    runtime::detail::RuntimePreviewChannel preview_channel;
    runtime::detail::SafetyGate safety_gate;
    std::unique_ptr<ICapture> capture;
    std::unique_ptr<Detector> detector;
    std::shared_ptr<data_collection::Collector> data_collector;
    std::atomic<std::shared_ptr<const std::function<bool()>>> radar_teammate_in_front_cone_provider;
    std::uint64_t active_detector_generation = 1;
    std::string active_model_sha256; // 与current_snapshot模型代次共用snapshot_mutex。
    std::unique_ptr<Aim> aim;
    std::shared_ptr<IMouseController> mouse;
    bool owns_mouse = false;
    std::thread capture_thread;
    std::thread pipeline_thread;
    std::thread detector_reload_thread;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> aim_reset_requested{false};
    std::atomic<bool> detector_reload_running{false};
    std::atomic<bool> auto_arm_pending_{false};
    std::atomic<std::uint64_t> grenade_cancel_epoch{0};
    std::atomic<std::uint64_t> grenade_active_id{0};
    std::uint64_t grenade_next_id = 0;
    bool grenade_workers_stopped = false;
    std::atomic<bool> auto_stop_user_paused{false};
    runtime::detail::PipelineLatencyWindow latency_window;
    DebugSampleRing debug_samples;
    bool diagnostics_enabled = false; // snapshot_mutex 保护
    std::chrono::steady_clock::time_point fps_started{};
    std::uint64_t fps_frame_count = 0;

    // 生命周期与状态发布 (runtime.cpp)
    void set_error(const std::string& error) noexcept;
    void record_aim_rejection(runtime::detail::AimOutputSlot& slot, bool uses_source_time);
    void set_state(RuntimeState state) noexcept;
    void fail_runtime(const std::string& error) noexcept;

    // 初始化、模块装配与清理 (runtime_init.cpp)
    bool validate_d3d11_interop_detector(
        const Detector& candidate, std::string& error) const noexcept;
    bool gpu_interop_enabled() const noexcept;
    bool initialize(const AppConfig& value,
                    std::shared_ptr<IMouseController> input_device = {});
    bool configure_movement(const movement::Config& value) noexcept;
    void stop_training() noexcept;
    bool stop_grenade_outputs(std::string& reason);
    bool resume_grenade_outputs();
    bool grenade_control_valid(std::uint64_t id, std::uint64_t epoch) const noexcept;
    void finish_grenade_control(std::uint64_t id, std::uint64_t generation, bool cleanup_known) noexcept;
    void release_modules() noexcept;

    // 采集、推理控制流水线与快照更新 (runtime_pipeline.cpp)
    void capture_loop() noexcept;
    SnapshotUpdateResult update_pipeline_snapshot(
        const CapturedFrame& frame,
        std::uint64_t frame_detector_generation,
        const PipelineProfile& profile,
        const RuntimeServiceProfile& service,
        std::uint64_t sample_overwritten_frames,
        const AimResult& aim_result,
        std::span<const Detection> detections,
        const AimFrame& aim_frame,
        float aim_control_center_x,
        float aim_control_center_y,
        MouseStatus mouse_status,
        bool mouse_sent,
        bool aim_lock_active,
        std::uint32_t filtered_phantom_heads);
    void pipeline_loop() noexcept;
};

#endif // RUNTIME_IMPL_INTERNAL_H
