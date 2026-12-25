#include "runtime/runtime.h"

#include "log/log.h"
#include "runtime/runtime_internal.h"
#include "runtime/statistics_internal.h"
#include "runtime/startup_internal.h"
#include "runtime/weapon_context_internal.h"
#include "runtime/aim_frame_internal.h"
#include "runtime/collection_frame_internal.h"
#include "runtime/source_focus_internal.h"
#include "runtime/input_training_internal.h"
#include "auto_stop/auto_stop_worker.h"
#include "auto_stop/cycle_timing_catalog.h"
#include "trigger/trigger_worker.h"
#include "recoil/recoil_worker.h"
#include "recoil/recoil_store.h"
#include "weapon/weapon_timing.h"
#include "weapon/weapon_catalog.h"
#include <unordered_map>
#include <cstdlib>
#include "data_collection/data_collection.h"
#include "model_workspace/loaded_model_schema.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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
    source_context::SourceContextClient source_context_client;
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

    bool validate_d3d11_interop_detector(
            const Detector& candidate,
            std::string& error) const noexcept {
        if (!gpu_interop_enabled()) return true;
        if (config.capture.enable_d3d11_cuda_interop) {
            if (candidate.backend_name() != "TensorrtExecutionProvider" ||
                !candidate.d3d11_interop_supported()) {
                error = "D3D11/CUDA 互操作要求实际 TensorRT CUDA Graph GPU 前处理";
                return false;
            }
        } else if (candidate.backend_name() != "DmlExecutionProvider" ||
                   !candidate.d3d11_interop_supported()) {
            error = "D3D11/DirectML 互操作要求实际严格 DirectML 固定输入工作区";
            return false;
        }
        if (candidate.input_width() != config.capture.roi_width ||
            candidate.input_height() != config.capture.roi_height) {
            error = "D3D11 GPU 互操作要求 Capture ROI 与模型输入尺寸完全一致";
            return false;
        }
        error.clear();
        return true;
    }

    bool gpu_interop_enabled() const noexcept {
        return config.capture.enable_d3d11_cuda_interop ||
               config.capture.enable_d3d11_directml_interop;
    }

    void set_error(const std::string& error) noexcept {
        try {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.last_error = error;
        } catch (...) {
        }
    }

    void record_aim_rejection(runtime::detail::AimOutputSlot& slot, bool uses_source_time) {
        slot.rejection.uses_source_time = uses_source_time;
        bool first = false;
        {
            std::lock_guard lock(snapshot_mutex);
            first = current_snapshot.aim_dispatch_rejections.total == 0;
            runtime::detail::record_aim_dispatch_rejection(
                current_snapshot.aim_dispatch_rejections, slot.rejection);
        }
        // 累计及首末记录保留每次拒绝；热路径只在会话首次拒绝时提示。
        if (first) LOG_WARN("runtime", "Aim本帧输出拒绝：seq={}，reason={}，wait_ms={}，age_ms={}",
            slot.rejection.sequence, static_cast<int>(slot.rejection.reason),
            slot.rejection.wait_ms, slot.rejection.observation_age_ms);
    }

    void set_state(RuntimeState state) noexcept {
        try {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.state = state;
        } catch (...) {
        }
    }

    void fail_runtime(const std::string& error) noexcept {
        ++grenade_cancel_epoch;
        // 故障后旧图像不再代表实时状态。递增预览代际可同时阻止已经在锁外
        // 执行颜色转换的旧帧重新发布，但保留用户开关和已分配的大缓冲。
        const auto preview_stats = preview_channel.finish_session();
        auto_arm_pending_.store(false, std::memory_order_release);
        safety_gate.emergency_stop();
        if (auto worker = auto_stop_worker.load()) worker->cancel();
        if (auto trigger = trigger_worker.load()) trigger->cancel();
        if (auto recoil = recoil_worker.load()) recoil->cancel();
        stop_requested.store(true, std::memory_order_release);
        frame_queue.stop();
        try {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.state = RuntimeState::FAILED;
            current_snapshot.last_error = error;
            current_snapshot.output_armed = false;
            current_snapshot.emergency_stopped = true;
            current_snapshot.preview_enabled = preview_stats.enabled;
            current_snapshot.preview_sampled_frames = std::max(
                current_snapshot.preview_sampled_frames,
                preview_stats.sampled_frames);
            current_snapshot.preview_dropped_frames = std::max(
                current_snapshot.preview_dropped_frames,
                preview_stats.dropped_frames);
        } catch (...) {
        }
        LOG_ERROR("runtime", "{}", error);
    }

    bool initialize(const AppConfig& value,
                    std::shared_ptr<IMouseController> input_device = {}) {
        std::string validation_error;
        if (!validate_app_config(value, validation_error)) {
            set_error(validation_error);
            return false;
        }
        if (const auto error = runtime::detail::auto_stop_startup_error(value.auto_stop, value.source_context)) {
            set_error(error);
            return false;
        }
        config = value;
        ++grenade_cancel_epoch;
        grenade_active_id.store(0);
        grenade_workers_stopped = false;
        auto_stop_user_paused.store(false);
        frame_queue.reset();
        preview_channel.set_session_active(false);
        stop_requested.store(false, std::memory_order_release);
        aim_reset_requested.store(false, std::memory_order_release);
        // 新会话清除上次武装/按住/急停，但保留 App 持续投递的独立
        // input-health；配置允许输出时随输入健康自动武装。
        safety_gate.reset_session();
        auto_arm_pending_.store(config.mouse.allow_send_input, std::memory_order_release);

        detector = std::make_unique<Detector>(config.detector);
        if (!detector->load()) {
            set_error("Detector 模型加载失败");
            return false;
        }
        if (!validate_d3d11_interop_detector(*detector, validation_error)) {
            set_error(validation_error);
            return false;
        }
        if (gpu_interop_enabled()) {
            // 预览目前只接受 CPU BGR。互操作会话强制关闭诊断支路，避免为
            // UI 恢复逐帧 readback；后续应另做最高 10 FPS 的 GPU readback。
            if (!preview_channel.set_enabled(false)) {
                set_error("关闭不兼容的 ROI 预览失败");
                return false;
            }
        }
        aim = std::make_unique<Aim>(config.aim);
        CaptureConfig capture_config = config.capture;
        capture_config.enable_performance_probes =
            config.runtime.enable_performance_probes;
        capture = startup_adapter.create_capture
            ? startup_adapter.create_capture(capture_config) : create_capture(capture_config);
        if (!capture || !capture->open()) {
            set_error(capture ? capture->last_error() : "创建 Capture 失败");
            return false;
        }
        if (gpu_interop_enabled()) {
            // 三槽纹理必须在 Capture/Pipeline 线程启动前完成创建和跨 API 预备。
            // 若先提交 D3D copy 再从另一线程首次注册/打开，驱动同步可能互等。
            const auto slots = frame_queue.initialization_slots();
            for (const auto& slot : slots) {
                if (!slot || !capture->prepare_frame(*slot)) {
                    set_error(capture->last_error().empty()
                        ? "预创建 D3D11 GPU 帧槽失败"
                        : capture->last_error());
                    return false;
                }
                if (!detector->prepare_d3d11({
                        slot->native_storage,
                        slot->native_synchronization,
                        slot->native_fence,
                        slot->native_fence_value,
                        slot->width,
                        slot->height})) {
                    set_error("预备 D3D11 GPU 帧槽失败");
                    return false;
                }
            }
            LOG_INFO("runtime", "D3D11 GPU 三槽纹理已预创建并预备");
        }
        if (input_device) {
            mouse = std::move(input_device);
            owns_mouse = false;
            if (mouse->status() == MouseStatus::CLOSED && !mouse->open()) {
                set_error(mouse->last_error().empty()
                              ? "共享 Mouse 设备打开失败" : mouse->last_error());
                return false;
            }
            if (mouse->status() != MouseStatus::READY &&
                mouse->status() != MouseStatus::DISABLED) {
                set_error(mouse->last_error().empty()
                              ? "共享 Mouse 设备不可用" : mouse->last_error());
                return false;
            }
        } else {
            auto owned_mouse = MouseDeviceFactory::create(config.mouse);
            if (owned_mouse) {
                mouse = std::shared_ptr<IMouseController>(std::move(owned_mouse));
            }
            owns_mouse = true;
        }
        if (!mouse || (owns_mouse && !mouse->open())) {
            set_error(mouse ? mouse->last_error() : "创建 Mouse 失败");
            return false;
        }
        preview_channel.set_session_active(true);
        const bool preview_enabled = preview_channel.enabled();

        {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot = {};
            current_snapshot.state = RuntimeState::STARTING;
            current_snapshot.runtime_generation = ++runtime_generation;
            current_snapshot.capture_status = capture->status();
            current_snapshot.mouse_status = mouse->status();
            current_snapshot.auto_stop = assess_auto_stop_availability(
                config.auto_stop, config.mouse.backend == MouseBackend::KMBOX_NET,
                mouse->supports_wasd_keyboard(), false);
            current_snapshot.provider = detector->backend_name();
            current_snapshot.active_model_path = config.detector.model_path;
            active_model_sha256 = detector->model_sha256();
            current_snapshot.active_model_sha256 = active_model_sha256;
            current_snapshot.active_model_class_names = detector->model_metadata("names");
            current_snapshot.detector_generation = 1;
            active_detector_generation = 1;
            current_snapshot.output_allowed_by_config =
                config.mouse.allow_send_input;
            diagnostics_enabled = config.runtime.diagnostics_enabled;
            current_snapshot.input_healthy = safety_gate.input_healthy();
            current_snapshot.preview_enabled = preview_enabled;
            current_snapshot.d3d11_cuda_interop =
                config.capture.enable_d3d11_cuda_interop;
            current_snapshot.d3d11_directml_interop =
                config.capture.enable_d3d11_directml_interop;
        }
        latency_window.reset(static_cast<std::size_t>(config.runtime.profile_window));
        if (config.movement.enabled) configure_movement(config.movement);
        debug_samples.reset();
        fps_started = std::chrono::steady_clock::now();
        fps_frame_count = 0;
        std::shared_ptr<const weapon::TimingCatalog> timing_catalog;
        if (config.trigger.enabled) {
            auto catalog = weapon::default_timing_catalog();
            std::string error;
            const auto path = std::filesystem::u8path(config.weapon_timing_file);
            std::error_code path_error;
            const bool exists = std::filesystem::exists(path, path_error);
            if (path_error) error = "无法访问资料文件";
            else if (!exists) error = "指定资料文件不存在，请在后坐力页面保存资料或恢复默认路径";
            if (path_error || (exists && !weapon::load_timing_catalog(path, catalog, error)) ||
                (!exists && config.weapon_timing_file != "cache/recoil/weapon-timing.json")) {
                set_error("武器点射资料读取失败：" + error); return false;
            }
            timing_catalog = std::make_shared<const weapon::TimingCatalog>(std::move(catalog));
        }
        std::shared_ptr<const weapon::FireIntervalCatalog> fire_interval_catalog;
        if (config.trigger.enabled || (config.auto_stop.enabled && config.auto_stop.corrected_cycle_timing)) {
            auto intervals = weapon::default_fire_interval_catalog();
            std::string error;
            const auto path = std::filesystem::u8path(config.weapon_fire_intervals_file);
            std::error_code path_error;
            const bool exists = std::filesystem::exists(path, path_error);
            const bool builtin_default = config.weapon_fire_intervals_file == "assets/weapon_fire_intervals.json";
            if (path_error) error = "无法访问发弹周期实测表";
            else if (exists && !weapon::load_fire_interval_catalog(path, intervals, error)) {}
            else if (!exists && !builtin_default) error = "指定发弹周期实测表不存在";
            if (!error.empty()) { set_error("武器发弹周期实测表读取失败：" + error); return false; }
            std::size_t measured_count = 0;
            for (const auto& entry : intervals.profiles) {
                if (entry.measured) ++measured_count;
            }
            LOG_INFO("runtime", "武器发弹周期实测表已加载：来源={}，版本=r{}，已实测={}/{}",
                exists ? config.weapon_fire_intervals_file : "builtin",
                intervals.revision, measured_count, intervals.profiles.size());
            fire_interval_catalog = std::make_shared<const weapon::FireIntervalCatalog>(std::move(intervals));
        }
        std::shared_ptr<const auto_stop_cycle::Catalog> auto_stop_cycle_catalog;
        if (!config.auto_stop_cycle_file.empty()) {
            auto_stop_cycle::Catalog catalog;
            std::string error;
            if (!auto_stop_cycle::load(std::filesystem::u8path(config.auto_stop_cycle_file), catalog, error)) {
                set_error("急停循环时序资料读取失败：" + error); return false;
            }
            auto_stop_cycle_catalog = std::make_shared<const auto_stop_cycle::Catalog>(std::move(catalog));
        }
        output_arbiter = std::make_shared<AutoStopOutputArbiter>();
        if (config.auto_stop.enabled) {
            Log::register_module("auto_stop", LogLevel::INFO);
            if (config.mouse.backend == MouseBackend::KMBOX_NET &&
                mouse->supports_wasd_keyboard()) {

                auto worker = std::make_shared<AutoStopWorker>(mouse, output_arbiter,
                    [this] {
                        return config.mouse.allow_send_input &&
                            !stop_requested.load(std::memory_order_acquire) &&
                            safety_gate.can_dispatch_auxiliary();
                    },
                    [this] {
                        auto previous = stop_request_watermark.load();
                        do { if (previous == UINT64_MAX) return std::uint64_t{0}; }
                        while (!stop_request_watermark.compare_exchange_weak(previous, previous + 1));
                        return previous + 1;
                    },
                    runtime::detail::auto_stop_source_reader([this] {
                        if (!config.source_context.enabled) {
                            return source_context::SourceContextSnapshot{true, true, 1, 0, -1, 1};
                        }
                        return source_context_client.snapshot();
                    }),
                    [this, timing_catalog, auto_stop_cycle_catalog] {
                        if (!config.gsi.enabled) return AutoStopWeaponContext{};
                        // 可被急停及扳机线程同时读取；使用不可变快照，不维护可变闭包。
                        const auto current = gsi_receiver->snapshot();
                        return runtime::detail::auto_stop_weapon_context(current,
                            config.auto_stop.cycle_enabled, timing_catalog.get(), weapon::Clock::now(),
                            auto_stop_cycle_catalog.get());
                    });
                worker->set_diagnostics_enabled(config.runtime.diagnostics_enabled);
                if (!worker->start(config.auto_stop, config.mouse.kmbox_command_timeout_ms)) {
                    set_error("启动自动急停调度失败");
                    return false;
                }
                auto_stop_worker.store(std::move(worker));
            }
            LOG_INFO("auto_stop", "自动急停支持人工松方向键反向轻点，以及允许键与人物范围触发；共用键盘所有者，源机焦点可选");
        }
        if (config.source_context.enabled) {
                auto context_config = config.source_context;
                char* token = nullptr; std::size_t token_size = 0;
                if (_dupenv_s(&token, &token_size, "XEN_SOURCE_CONTEXT_TOKEN") == 0 && token) {
                    context_config.token = token;
                    std::free(token);
                }
                if (!source_context_client.start(context_config)) {
                    const auto error = "源状态桥接未启动：" + source_context_client.last_error() +
                        "。采集和检测继续；瞄准、自动急停、扳机和压枪等待源状态。修复后停止并重新启动 Runtime。";
                    {
                        std::lock_guard<std::mutex> lock(snapshot_mutex);
                        current_snapshot.source_context_error = error;
                    }
                    // 保留 enabled，所有依赖焦点的输出仍按不可用快照拒绝。
                    LOG_WARN("runtime", "{}", error);
                }
            }
        if (config.gsi.enabled) {
            if (owns_gsi ? !gsi_receiver->start(config.gsi) : !gsi_receiver->last_error().empty()) {
                const auto error = "GSI 接收未启动：" + gsi_receiver->last_error() +
                    "。采集和检测继续；依赖武器或阵营身份的能力等待有效状态。修复配置后重新启动应用。";
                {
                    std::lock_guard lock(snapshot_mutex);
                    current_snapshot.gsi_error = error;
                }
                // 保留 enabled，不把身份缺失伪装成未启用 GSI 而放宽控制。
                LOG_WARN("runtime", "{}", error);
            }
        }
        if (config.trigger.enabled) {
            Log::register_module("trigger", LogLevel::INFO);
            if (timing_catalog) LOG_INFO("trigger", "点射使用共享武器资料r{}，启动后固定版本", timing_catalog->revision);
            auto trigger_config = config.trigger;
            // 生产只有制动完成联动，没有独立观察停稳的数据生产者。
            if (trigger_config.require_stop) trigger_config.allow_estimated_stop = true;
            trigger_config.person_class_ids = config.aim.person_class_ids;
            trigger_config.head_class_ids = config.aim.head_class_ids;
            trigger_config.ct_class_ids = config.team_filter.ct_class_ids;
            trigger_config.t_class_ids = config.team_filter.t_class_ids;
            trigger_config.cycle_resume_each_shot =
                config.auto_stop.cycle_enabled && config.auto_stop.corrected_cycle_timing;
            std::function<void(std::uint64_t, TriggerTime)> resume_movement;
            if (config.auto_stop.cycle_enabled) {
                resume_movement = [this, corrected_cycle = config.auto_stop.corrected_cycle_timing](
                        std::uint64_t id, TriggerTime next_down) {
                    if (auto stop = auto_stop_worker.load()) {
                        if (corrected_cycle) {
                            if (!stop->resume_cycle_movement(id, next_down)) stop->cancel(id);
                        } else {
                            // 下一轮制动可占用冷却尾段；扳机仍独立守住相邻DOWN最小间隔。
                            const auto next_brake = next_down - std::chrono::milliseconds(
                                (config.auto_stop.experimental_hud_model ? 72 : config.auto_stop.counter_hold_ms) +
                                config.auto_stop.shot_after_release_ms);
                            if (!stop->resume_movement(id, next_brake)) stop->cancel(id);
                        }
                    }
                };
            }
            auto worker = std::make_shared<TriggerWorker>(mouse, output_arbiter,
                [this] { return config.mouse.allow_send_input && !stop_requested.load() && safety_gate.can_dispatch_auxiliary(); },
                [this, previous_session = std::uint64_t{0} ]() mutable {
                    if (!config.source_context.enabled) return true;
                    const auto source = source_context_client.snapshot();
                    if (!source.available || !source.focused) { previous_session = 0; return false; }
                    if (source.session_id != previous_session) { previous_session = source.session_id; return false; }
                    return true;
                },
                [this] { const auto id = stop_request_watermark.load(); return id == UINT64_MAX ? 0 : id + 1; },
                [this](std::uint64_t id) {
                    if (!safety_gate.can_dispatch_auxiliary() || stop_requested.load() || id == 0) return false;
                    auto previous = stop_request_watermark.load();
                    do { if (id <= previous) return false; } while (!stop_request_watermark.compare_exchange_weak(previous, id));
                    auto stop = auto_stop_worker.load();
                    return stop && stop->request(id);
                },
                [this](std::uint64_t id) { if (auto stop = auto_stop_worker.load()) stop->cancel(id); },
                [this, timing_catalog, fire_interval_catalog, auto_stop_cycle_catalog, context = runtime::detail::TriggerWeaponContext{}]() mutable {
                    const auto current = gsi_receiver->snapshot();
                    const auto now = TriggerClock::now();
                    auto result = context.update(current, *timing_catalog, now, fire_interval_catalog.get(),
                        config.auto_stop.enabled && config.auto_stop.cycle_enabled && config.auto_stop.corrected_cycle_timing
                            ? auto_stop_cycle_catalog.get() : nullptr);
                    result.source_context_epoch = config.source_context.enabled
                        ? source_context_client.snapshot().control_safety_epoch : 0;
                    result.team_filter_required = config.team_filter.enabled;
                    result.team_filter_valid = runtime::detail::team_context_valid(current, now);
                    result.team_epoch = current.team_epoch;
                    return result;
                },
                [this] { auto stop = auto_stop_worker.load(); return stop ? stop->estimated_completion_id() : 0; },
                std::move(resume_movement), [this](std::uint64_t id) {
                    auto stop = auto_stop_worker.load();
                    return stop && stop->retain_for_manual_fire(id);
                }, [this](const InputSnapshot& input) {
                    auto stop = auto_stop_worker.load();
                    return stop && stop->idle_for_trigger(input);
                }, [this] {
                    auto stop = auto_stop_worker.load();
                    if (!stop) return false;
                    const auto snapshot = stop->snapshot();
                    return snapshot.speed_shadow_enabled && snapshot.speed_shadow_model_valid &&
                        snapshot.speed_shadow_would_allow;
                }, [this](TriggerTime up, TriggerTime next, const TriggerContext& shot) {
                    if (auto stop = auto_stop_worker.load())
                        stop->note_stationary_up(up, next, shot.timing_weapon_id, shot.trust_generation);
                });
            if (!worker->start(trigger_config)) { set_error("自动扳机启动失败或设备不支持左键"); return false; }
            trigger_worker.store(std::move(worker));
        }
        if (config.recoil.enabled) {
            motion_ledger = std::make_shared<MotionLedger>();
            motion_ledger->reset(config.aim.max_counts_per_frame, config.recoil.budget_window_ms, RecoilClock::now());
            recoil_profiles.clear();
            { std::lock_guard lock(snapshot_mutex); recoil_profile_statuses.clear(); }
            RecoilStore store(std::filesystem::u8path(config.recoil.profile_directory));
            std::vector<std::string> profiles;
            std::string error;
            if (!store.active_weapons(profiles, error)) {
                const auto message = "弹道目录读取失败：" + error + "。压枪未启动，采集和检测继续。";
                {
                    std::lock_guard lock(snapshot_mutex);
                    current_snapshot.recoil_profile_status = message;
                }
                LOG_WARN("runtime", "{}", message);
                // profiles 已清空；不启动调度，不能沿用上一次会话的曲线。
                return true;
            }
            for (const auto& id : profiles) {
                { std::lock_guard lock(snapshot_mutex); if (recoil_profile_statuses.contains(id)) continue; }
                auto resolved = store.resolve(config.recoil, id, error);
                const auto status = resolved ? id + "：已匹配 " + resolved->id + " / r" + std::to_string(resolved->revision)
                                             : id + "：" + error;
                if (resolved) recoil_profiles[id] = std::move(resolved);
                LOG_INFO("recoil", "弹道加载：{}", status);
                std::lock_guard lock(snapshot_mutex);
                recoil_profile_statuses[id] = status;
            }
            if (profiles.empty()) {
                std::lock_guard lock(snapshot_mutex);
                current_snapshot.recoil_profile_status = "尚无弹道，请先导入并校准";
            }
            auto worker = std::make_shared<RecoilWorker>(mouse, output_arbiter, motion_ledger,
                [this, previous_weapon = std::string{}, last_unmatched_profile = std::string{},
                    last_blocked_weapon = std::string{},
                    previous_epoch = std::uint64_t{0}, generation = std::uint64_t{1},
                    focus_session = std::uint64_t{0}]() mutable {
                    RecoilInput input;
                    const auto weapon = gsi_receiver->snapshot();
                    const auto focus = config.source_context.enabled
                        ? source_context_client.snapshot() : source_context::SourceContextSnapshot{};
                    if (weapon.canonical_id != previous_weapon || weapon.source_epoch != previous_epoch) {
                        previous_weapon = weapon.canonical_id; previous_epoch = weapon.source_epoch; ++generation;
                    }
                    input.device_epoch = 1; input.weapon_generation = generation;
                    input.weapon_trust_generation = weapon.recoil_safety_epoch;
                    input.source_context_epoch = config.source_context.enabled ? focus.control_safety_epoch : 0;
                    const auto found = recoil_profiles.find(weapon.canonical_id);
                    if (found != recoil_profiles.end()) input.profile = found->second;
                    else if (!weapon.canonical_id.empty() && weapon.canonical_id != last_unmatched_profile) {
                        // 只记录一次，便于区分“压枪没生效”是缺曲线而不是融合/时序问题。
                        last_unmatched_profile = weapon.canonical_id;
                        LOG_WARN("recoil", "武器{}无匹配压枪曲线，压枪与混合X不会启动", weapon.canonical_id);
                    }
                    input.weapon_block = runtime::detail::recoil_weapon_block(weapon, input.profile != nullptr, RecoilClock::now());
                    if (input.profile && input.weapon_block != RecoilWeaponBlock::NONE &&
                        !weapon.canonical_id.empty() && weapon.canonical_id != last_blocked_weapon) {
                        // 只记录一次，避免每帧刷屏；用于区分压枪未启动的具体武器阻断。
                        last_blocked_weapon = weapon.canonical_id;
                        LOG_WARN("recoil", "压枪被阻断：武器{}，原因码{}", weapon.canonical_id,
                            static_cast<int>(input.weapon_block));
                    }
                    input.profile_conditions_match = input.weapon_block == RecoilWeaponBlock::NONE;
                    if (!config.source_context.enabled) {
                        input.focused = true;
                    } else {
                        input.focused = focus.available && focus.focused && focus.session_id == focus_session;
                        focus_session = focus.available && focus.focused ? focus.session_id : 0;
                    }
                    input.permission = config.mouse.allow_send_input && !stop_requested.load() && safety_gate.can_dispatch_recoil();
                    return input;
                },
                [this] { if (auto trigger = trigger_worker.load()) return trigger->firing_signal(); return TriggerFiringSignal{}; });
            if (!worker->start(config.recoil)) { set_error("压枪调度启动失败"); return false; }
            recoil_worker.store(worker);
            auto active_archive_config = recoil_archive_config;
            if (!active_archive_config && config.recoil.archive_enabled) {
                const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                RecoilArchiveConfig cfg;
                cfg.acquisition_run_id = "live-" + std::to_string(epoch_ms);
                cfg.directory = std::filesystem::u8path(config.recoil.archive_directory) / cfg.acquisition_run_id;
                cfg.recoil = config.recoil;
                active_archive_config = std::move(cfg);
            }
            if (active_archive_config) {
                auto archive = std::make_shared<RecoilBatchArchive>();
                recoil_archive.store(archive);
                if (!archive->start(*active_archive_config, [worker](std::uint64_t after, std::size_t maximum) {
                        return worker->read_execution_events(after, maximum);
                    })) {
                    LOG_WARN("runtime", "压枪归档不可用，控制继续: {}", archive->snapshot().error);
                } else {
                    LOG_INFO("recoil", "压枪批次归档已启用：run={}，目录={}/{}",
                        active_archive_config->acquisition_run_id,
                        config.recoil.archive_directory,
                        active_archive_config->acquisition_run_id);
                }
            }
        }
        return true;
    }

    void capture_loop() noexcept {
        const bool probes_enabled = config.runtime.enable_performance_probes;
        runtime::detail::CaptureFramePublisher frame_publisher(frame_queue);
        while (!stop_requested.load(std::memory_order_acquire)) {
            auto write_slot = frame_queue.acquire_write();
            if (!write_slot) {
                std::this_thread::yield();
                continue;
            }
            const auto outcome = frame_publisher.capture_and_publish(
                *capture, write_slot, probes_enabled);
            const CaptureStatus capture_status = outcome.capture_status;
            if (capture_status == CaptureStatus::FRAME) {
                if (!outcome.frame_publish_result ||
                    *outcome.frame_publish_result ==
                        runtime::detail::FramePublishResult::INTERNAL_ERROR) {
                    fail_runtime("Runtime 帧队列发布失败");
                    return;
                }
                if (*outcome.frame_publish_result ==
                    runtime::detail::FramePublishResult::INVALID) {
                    fail_runtime("Capture 返回不符合 Runtime 契约的 FRAME");
                    return;
                }
                if (*outcome.frame_publish_result ==
                    runtime::detail::FramePublishResult::STOPPED) {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                ++fps_frame_count;
                const double elapsed =
                    std::chrono::duration<double>(now - fps_started).count();
                std::lock_guard<std::mutex> lock(snapshot_mutex);
                current_snapshot.capture_status = capture_status;
                current_snapshot.captured_frames =
                    frame_publisher.published_frames();
                current_snapshot.last_profile.capture_ms =
                    write_slot->timing.capture_ms;
                current_snapshot.source_dropped_frames =
                    write_slot->timing.source_dropped_frames;
                current_snapshot.duplication_recoveries =
                    write_slot->timing.duplication_recoveries;
                current_snapshot.transport_dropped_frames =
                    write_slot->timing.transport_dropped_frames;
                current_snapshot.transport_invalid_packets =
                    write_slot->timing.transport_invalid_packets;
                current_snapshot.source_received_frames =
                    write_slot->timing.source_received_frames;
                current_snapshot.source_sequence =
                    write_slot->timing.source_sequence;
                current_snapshot.source_sequence_valid =
                    write_slot->timing.source_sequence_valid;
                current_snapshot.source_fps = write_slot->timing.source_fps;
                current_snapshot.source_timecode =
                    write_slot->timing.source_timecode;
                current_snapshot.source_timecode_valid =
                    write_slot->timing.source_timecode_valid;
                current_snapshot.source_timestamp =
                    write_slot->timing.source_timestamp;
                current_snapshot.source_timestamp_valid =
                    write_slot->timing.source_timestamp_valid;
                current_snapshot.encoded_width = write_slot->encoded_width;
                current_snapshot.encoded_height = write_slot->encoded_height;
                current_snapshot.source_width = write_slot->source_width;
                current_snapshot.source_height = write_slot->source_height;
                current_snapshot.capture_roi_width = write_slot->width;
                current_snapshot.capture_roi_height = write_slot->height;
                current_snapshot.capture_roi_x = write_slot->roi_x;
                current_snapshot.capture_roi_y = write_slot->roi_y;
                current_snapshot.source_pixels_per_pixel_x =
                    write_slot->source_pixels_per_pixel_x;
                current_snapshot.source_pixels_per_pixel_y =
                    write_slot->source_pixels_per_pixel_y;
                if (elapsed >= 1.0) {
                    current_snapshot.capture_fps =
                        static_cast<double>(fps_frame_count) / elapsed;
                    fps_started = now;
                    fps_frame_count = 0;
                }
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(snapshot_mutex);
                current_snapshot.capture_status = capture_status;
            }
            if (capture_status == CaptureStatus::NO_FRAME) continue;
            fail_runtime(capture->last_error().empty()
                ? "Capture 运行失败" : capture->last_error());
            return;
        }
    }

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
                                  std::uint32_t filtered_phantom_heads) {
        SnapshotUpdateResult result;
        const bool probes_enabled = config.runtime.enable_performance_probes;
        const auto snapshot_started = probes_enabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        const auto preview_stats = preview_channel.stats();
        const auto snapshot_lock_requested = probes_enabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        std::unique_lock<std::mutex> lock(snapshot_mutex);
        if (probes_enabled) {
            result.snapshot_lock_wait_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() -
                    snapshot_lock_requested).count();
        }
        current_snapshot.last_sequence = frame.timing.sequence;
        current_snapshot.last_profile = profile;
        current_snapshot.detection_status = profile.detector.status;
        current_snapshot.aim_status = aim_result.status;
        current_snapshot.mouse_status = mouse_status;
        current_snapshot.last_aim = aim_result;
        const std::uint64_t runtime_overwritten_frames =
            frame_queue.overwritten_frames();
        current_snapshot.overwritten_frames = runtime_overwritten_frames;
        ++current_snapshot.processed_frames;
        if (profile.detector.status != DetectionStatus::SUCCESS ||
            aim_result.status != AimStatus::SUCCESS) {
            ++current_snapshot.failed_frames;
        }
        if (mouse_sent) ++current_snapshot.mouse_commands;
        current_snapshot.filtered_phantom_head_count += filtered_phantom_heads;
        current_snapshot.output_armed = safety_gate.output_armed();
        current_snapshot.visual_output_blocked = safety_gate.visual_output_blocked();
        current_snapshot.input_healthy = safety_gate.input_healthy();
        current_snapshot.aim_hold_active = safety_gate.hold_active();
        current_snapshot.emergency_stopped =
            safety_gate.emergency_stopped();

        const auto debug_ring_started = probes_enabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        // 重载可以在旧帧推理完成后、收尾发布前切换模型并重新开启报告。
        // 与模型切换共用 snapshot_mutex 校验归属，旧帧仍更新基本处理计数，
        // 但不能进入新模型分段；不把 Detector 锁延长到 Aim/Mouse 收尾。
        if (diagnostics_enabled &&
            frame_detector_generation == current_snapshot.detector_generation) {
            RuntimePipelineSample sample;
            sample.sequence = frame.timing.sequence;
            sample.aim_observation_epoch = aim_frame.observation_epoch;
            sample.background_motion_x = aim_frame.background_motion_x;
            if (profile.control_timing_valid) sample.aim_motion.capture(aim_frame);
            sample.frame_timing = runtime::detail::make_frame_timing_evidence(
                frame.timing, aim_frame, profile.control_timing_valid);
            sample.geometry.encoded_width = frame.encoded_width;
            sample.geometry.encoded_height = frame.encoded_height;
            sample.geometry.source_width = frame.source_width;
            sample.geometry.source_height = frame.source_height;
            sample.geometry.roi_width = frame.width;
            sample.geometry.roi_height = frame.height;
            sample.geometry.roi_x = frame.roi_x;
            sample.geometry.roi_y = frame.roi_y;
            sample.geometry.source_pixels_per_pixel_x =
                frame.source_pixels_per_pixel_x;
            sample.geometry.source_pixels_per_pixel_y =
                frame.source_pixels_per_pixel_y;
            sample.profile = profile;
            sample.capture_stages = frame.timing.capture_stages;
            sample.service = service;
            sample.source_dropped_frames = frame.timing.source_dropped_frames;
            sample.transport_dropped_frames =
                frame.timing.transport_dropped_frames;
            sample.transport_invalid_packets =
                frame.timing.transport_invalid_packets;
            sample.runtime_overwritten_frames = sample_overwritten_frames;
            sample.detection_status = profile.detector.status;
            sample.aim_status = aim_result.status;
            sample.mouse_status = mouse_status;
            sample.mouse_sent = mouse_sent;
            sample.aim_lock_active = aim_lock_active;
            sample.aim_control_center_x = aim_control_center_x;
            sample.aim_control_center_y = aim_control_center_y;
            sample.aim_acquisition_range_radius =
                aim_result.acquisition_range_radius;
            sample.aim_active_range_radius = aim_result.active_range_radius;
            sample.aim_has_target = aim_result.has_target;
            sample.aim_has_command = aim_result.has_command;
            sample.aim_range_locked = aim_result.range_locked;
            sample.aim_range_allows_control = aim_result.range_allows_control;
            sample.aim_target = aim_result.target;
            sample.aim_control = aim_result.control;
            sample.aim_command = aim_result.command;
            sample.aim_landmark = aim_landmark::inspect_head_landmark(
                frame.timing.sequence, detections, config.aim, aim_result);
            if (aim_result.has_target) {
                sample.aim_base_point_inside_box =
                    aim_result.target.base_aim_x >= aim_result.target.x1 &&
                    aim_result.target.base_aim_x <= aim_result.target.x2 &&
                    aim_result.target.base_aim_y >= aim_result.target.y1 &&
                    aim_result.target.base_aim_y <= aim_result.target.y2;
                sample.aim_prediction_point_outside_box =
                    aim_result.target.lead_active &&
                    (aim_result.target.aim_x < aim_result.target.x1 ||
                     aim_result.target.aim_x > aim_result.target.x2 ||
                     aim_result.target.aim_y < aim_result.target.y1 ||
                     aim_result.target.aim_y > aim_result.target.y2);
            }
            if (aim_result.has_command) {
                const double desired_x =
                    (aim_result.target.aim_x - aim_control_center_x) *
                    frame.source_pixels_per_pixel_x *
                    config.aim.counts_per_pixel_x;
                const double desired_y =
                    (aim_result.target.aim_y - aim_control_center_y) *
                    frame.source_pixels_per_pixel_y *
                    config.aim.counts_per_pixel_y;
                const double command_x = aim_result.command.dx_counts;
                const double command_y = aim_result.command.dy_counts;
                const double error_magnitude = std::hypot(
                    (aim_result.target.aim_x - aim_control_center_x) *
                        frame.source_pixels_per_pixel_x,
                    (aim_result.target.aim_y - aim_control_center_y) *
                        frame.source_pixels_per_pixel_y);
                const double hold_band = std::max(
                    2.0, static_cast<double>(config.aim.deadzone_pixels) * 1.5);
                sample.aim_command_toward_target =
                    (error_magnitude <= hold_band ||
                     command_x * desired_x + command_y * desired_y > 0.0) &&
                    std::hypot(command_x, command_y) <=
                        config.aim.max_counts_per_frame + 0.001;
            }
            if (profile.detector.status == DetectionStatus::SUCCESS) {
                runtime::detail::summarize_detections(
                    detections, config.aim, sample);
            }
            if (probes_enabled) {
                result.pending_token = debug_samples.push_pending(sample);
            } else {
                debug_samples.push(sample);
            }
            current_snapshot.debug_samples_dropped = debug_samples.dropped();
        }
        if (probes_enabled) {
            result.debug_ring_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() -
                    debug_ring_started).count();
        }
        current_snapshot.preview_enabled = preview_stats.enabled;
        current_snapshot.preview_sampled_frames =
            preview_stats.sampled_frames;
        current_snapshot.preview_dropped_frames =
            preview_stats.dropped_frames;

        const auto profile_window_started = probes_enabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        latency_window.observe(profile, aim_result.status, mouse_status, mouse_sent);
        const auto& pipeline_latency = latency_window.pipeline();
        const auto& control_latency = latency_window.control();
        current_snapshot.pipeline_p50_ms = pipeline_latency.p50;
        current_snapshot.pipeline_p95_ms = pipeline_latency.p95;
        current_snapshot.control_latency_available = control_latency.count != 0;
        current_snapshot.control_latency_sample_count = control_latency.count;
        current_snapshot.control_latency_last_ms = control_latency.last;
        current_snapshot.control_latency_p50_ms = control_latency.p50;
        current_snapshot.control_latency_p95_ms = control_latency.p95;
        if (probes_enabled) {
            result.profile_window_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() -
                    profile_window_started).count();
        }
        // 两阶段样本完成前保留同一关闭边界，避免封尾漏读后污染下一段。
        if (result.pending_token) result.publication_lock = std::move(lock);
        else lock.unlock();
        if (probes_enabled) {
            result.snapshot_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - snapshot_started)
                    .count();
        }
        return result;
    }

    void pipeline_loop() noexcept {
        // start 在创建线程前分配代次；stop 回收本线程前不会启动下一代 Runtime。
        const auto frame_runtime_generation = runtime_generation;
        std::uint64_t last_sequence = 0;
        runtime::detail::RuntimeObservationClock observation_clock;
        runtime::detail::CameraMotionEstimator camera_motion;
        runtime::detail::CollectionFrameGate collection_frame_gate;
        runtime::detail::AimWeaponSessionGate aim_weapon_session;
        runtime::detail::AimPartGate aim_part_gate;
        const auto sample_aim_weapon_session = [this, &aim_weapon_session] {
            // 函数实参不保证从左到右求值；必须先读状态，再取用于有效期检查的时间。
            const auto current_weapon = config.gsi.enabled ? gsi_receiver->snapshot() : weapon::WeaponSnapshot{};
            const auto source = config.source_context.enabled ? source_context_client.snapshot() :
                source_context::SourceContextSnapshot{};
            return aim_weapon_session.update(current_weapon, config.gsi.enabled, source, config.source_context.enabled,
                safety_gate.hold_active(), weapon::Clock::now(), config.team_filter.enabled);
        };
        const bool probes_enabled = config.runtime.enable_performance_probes;
        std::chrono::steady_clock::time_point last_phantom_head_log_at{};
        std::uint64_t last_aim_target_track_id = 0;
        while (!stop_requested.load(std::memory_order_acquire)) {
            std::uint64_t overwritten_frames_at_consume = 0;
            const auto frame = frame_queue.wait_latest(
                last_sequence, stop_requested,
                &overwritten_frames_at_consume);
            if (!frame) continue;
            last_sequence = frame->timing.sequence;
            const auto pipeline_started = std::chrono::steady_clock::now();
            PipelineProfile profile;
            profile.capture_ms = frame->timing.capture_ms;
            profile.source_time_basis = frame->timing.source_time_basis;
            profile.source_clock_status = frame->timing.source_clock_status;
            profile.source_clock_uncertainty_ms =
                frame->timing.source_clock_uncertainty_ms;
            profile.source_clock_round_trip_ms =
                frame->timing.source_clock_round_trip_ms;
            profile.source_clock_rate = frame->timing.source_clock_rate;
            profile.source_clock_mapping_age_ms =
                frame->timing.source_clock_mapping_age_ms;
            profile.source_clock_sample_count =
                frame->timing.source_clock_sample_count;
            profile.source_clock_session_id =
                frame->timing.source_clock_session_id;
            if (frame->timing.source_time_timing_valid) {
                profile.source_timing_valid = true;
                profile.source_to_capture_ms =
                    std::chrono::duration<double, std::milli>(
                        frame->timing.captured_at -
                        frame->timing.source_time_at).count();
            }
            profile.queue_ms = std::chrono::duration<double, std::milli>(
                pipeline_started - frame->timing.captured_at).count();

            std::vector<Detection> detections;
            std::uint64_t frame_detector_generation = 0;
            {
                // profile() 必须与同一次 detect() 使用同一代 Detector；重载只会
                // 在两帧之间取得此锁并交换指针。
                std::lock_guard<std::mutex> lock(detector_mutex);
                if (aim_reset_requested.exchange(
                        false, std::memory_order_acq_rel)) {
                    aim->reset();
                    camera_motion.reset();
                    aim_part_gate.reset();
                    last_aim_target_track_id = 0;
                }
                if (frame->storage == CapturedFrameStorage::D3D11_BGRA8 ||
                    frame->storage ==
                        CapturedFrameStorage::D3D11_BGRA8_DIRECTML) {
                    detections = detector->detect_d3d11({
                        frame->native_storage,
                        frame->native_synchronization,
                        frame->native_fence,
                        frame->native_fence_value,
                        frame->width,
                        frame->height});
                } else {
                    detections = detector->detect(frame->bgr);
                }
                profile.detector = detector->profile();
                frame_detector_generation = active_detector_generation;
            }
            if (profile.detector.status != DetectionStatus::SUCCESS) {
                if (auto stop = auto_stop_worker.load()) {
                    stop->publish_target({}); stop->publish_tracking_target({});
                }
                if (auto trigger = trigger_worker.load()) trigger->publish(std::make_shared<TriggerObservation>());
            }
            AimResult aim_result;
            AimFrame aim_frame;
            bool mouse_sent = false;
            double mouse_elapsed_ms = 0.0;
            std::uint32_t filtered_phantom_heads = 0;
            if (profile.detector.status == DetectionStatus::SUCCESS) {
                // WARMING→VALID 会从辅机 frame-ready 切到更早的 NDI
                // submission 时刻；source session 重启或拟合更新也可能让
                // 映射跳回。跨时间基准的旧轨迹不能混算 dt，先重置再消费。
                const auto frame_weapon_session = sample_aim_weapon_session();
                auto prepared = runtime::detail::prepare_aim_frame(
                    *frame, std::move(detections), observation_clock,
                    camera_motion, safety_gate.can_dispatch() && frame_weapon_session.allowed);
                if (prepared.reset_aim || frame_weapon_session.reset_aim) {
                    if (auto stop = auto_stop_worker.load()) {
                        stop->publish_target({}); stop->publish_tracking_target({});
                    }
                    aim->reset();
                    aim_part_gate.reset();
                    last_aim_target_track_id = 0;
                }
                aim_frame = std::move(prepared.frame);
                bool physical_left_down = false;
                if (mouse) {
                    InputSnapshot input;
                    if (mouse->poll_input(input)) {
                        physical_left_down = input.virtual_keys[1];
                    }
                }
                if (config.team_filter.enabled) {
                    // 背景运动先使用完整检测掩码；控制过滤不污染采集预标注。
                    detections = std::move(aim_frame.detections);
                    aim_frame.detections = runtime::detail::enemy_detections(detections, config.team_filter,
                        frame_weapon_session.team, frame_weapon_session.game_phase, frame_weapon_session.team_valid,
                        config.aim.person_class_ids, config.aim.head_class_ids);
                }
                filtered_phantom_heads = runtime::detail::filter_giant_phantom_heads(
                    aim_frame.detections, config.aim, config.team_filter,
                    aim_frame.roi_width, aim_frame.roi_height,
                    !config.team_filter.enabled ? &detections : nullptr);
                if (filtered_phantom_heads > 0) {
                    const auto log_now = std::chrono::steady_clock::now();
                    if (last_phantom_head_log_at == std::chrono::steady_clock::time_point{} ||
                        log_now - last_phantom_head_log_at >= std::chrono::seconds(1)) {
                        LOG_INFO("runtime", "巨型幻影头框已过滤: count={}, roi={}x{}",
                                 filtered_phantom_heads, aim_frame.roi_width, aim_frame.roi_height);
                        last_phantom_head_log_at = log_now;
                    }
                }
                // 部位偏好使用过滤后的检测：步枪/霰弹枪按准星到头框距离动态选头或身体，
                // 并结合帧时间与目标轨 ID 在单帧头框漏检时保持约 16ms。
                aim_frame.preferred_part = aim_part_gate.update(
                    frame_weapon_session.weapon_class, physical_left_down,
                    aim_frame.detections, aim_frame.control_center_x, aim_frame.control_center_y,
                    config.aim, aim_frame.roi_width, aim_frame.roi_height,
                    pipeline_started, last_aim_target_track_id);
                profile.background_motion_ms = prepared.background_motion_ms;
                if (auto trigger = trigger_worker.load()) {
                    auto observation = std::make_shared<TriggerObservation>();
                    observation->detections = aim_frame.detections;
                    observation->center_x = aim_frame.control_center_x;
                    observation->center_y = aim_frame.control_center_y;
                    observation->roi_width = aim_frame.roi_width;
                    observation->roi_height = aim_frame.roi_height;
                    observation->epoch = aim_frame.observation_epoch;
                    observation->team_epoch = frame_weapon_session.team_epoch;
                    observation->sequence = aim_frame.sequence;
                    const bool use_source_time = frame->timing.source_time_timing_valid &&
                        (config.capture.backend != CaptureBackend::NDI || !config.capture.ndi_clock_sync_url.empty());
                    if (use_source_time) {
                        observation->observed_at = frame->timing.source_time_at;
                        observation->timing_valid = std::isfinite(frame->timing.source_clock_uncertainty_ms) &&
                            frame->timing.source_clock_uncertainty_ms >= 0.0 &&
                            frame->timing.source_clock_uncertainty_ms <= config.trigger.max_observation_age_ms;
                        if (observation->timing_valid) observation->uncertainty = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::duration<double, std::milli>(frame->timing.source_clock_uncertainty_ms));
                    } else {
                        observation->observed_at = frame->timing.captured_at;
                        observation->uncertainty = std::chrono::nanoseconds::zero();
                        observation->timing_valid = frame->timing.captured_at != std::chrono::steady_clock::time_point{};
                    }
                    observation->valid = true;
                    trigger->publish(std::move(observation));
                }
                if (config.recoil.enabled && !config.recoil.mixed_aim) aim_frame.lock_active = false;
                // 在计算前等待正在执行的短事务；辅助动作计时不占通道。
                // 不先算好命令再等锁，也不把正常短事务竞争当作零执行继续推进控制。
                runtime::detail::AimOutputSlot output_slot;
                if (runtime::detail::aim_frame_dispatch_allowed(aim_frame, safety_gate.can_dispatch()) && output_arbiter) {
                    const int timeout_ms = config.mouse.backend == MouseBackend::MAKCU
                        ? config.mouse.makcu_command_timeout_ms : config.mouse.kmbox_command_timeout_ms;
                    output_slot = runtime::detail::acquire_aim_output_slot(
                        aim_frame, safety_gate, *output_arbiter, std::chrono::milliseconds(timeout_ms + 5));
                    if (output_slot.rejection.reason != AimDispatchRejection::NONE) {
                        record_aim_rejection(output_slot, frame->timing.source_time_timing_valid);
                        if (output_slot.rejection.reason == AimDispatchRejection::OUTPUT_FAULT) {
                            aim_reset_requested.store(true, std::memory_order_release);
                            set_error("Aim共享输出故障，已急停");
                        }
                    }
                }
                const auto control_weapon_session = sample_aim_weapon_session();
                if (control_weapon_session.reset_aim) aim_reset_requested.store(true, std::memory_order_release);
                aim_frame.lock_active = runtime::detail::aim_frame_dispatch_allowed(aim_frame, safety_gate.can_dispatch(),
                    frame_weapon_session, control_weapon_session);
                aim_frame.control_at = std::chrono::steady_clock::now();
                profile.control_timing_valid = true;
                profile.capture_to_control_ms = std::chrono::duration<double, std::milli>(
                    aim_frame.control_at - frame->timing.captured_at).count();
                if (profile.source_timing_valid) profile.source_to_control_ms = std::chrono::duration<double, std::milli>(
                    aim_frame.control_at - frame->timing.source_time_at).count();
                if (config.recoil.enabled) {
                    if (!config.recoil.mixed_aim) aim_frame.lock_active = false;
                    else aim_frame.external_motion = motion_ledger->snapshot(RecoilClock::now());
                }
                aim_frame.recoil_y_owned = output_arbiter && output_arbiter->recoil_y_owned();
                aim_result = aim->process(aim_frame);
                last_aim_target_track_id = aim_result.has_target ? aim_result.target.track_id : 0;
                profile.aim = aim_result.profile;
                if (auto stop = auto_stop_worker.load()) {
                    // 同帧选中目标决定准入和保持；不以原始集合中的任意残留框延续旧接管。
                    const auto permits = runtime::detail::auto_stop_target_permits(
                        aim_frame, aim_result, config.aim, frame->timing, std::chrono::steady_clock::now());
                    const auto stop_observed_at = frame->timing.source_time_timing_valid
                        ? frame->timing.source_time_at : frame->timing.captured_at;
                    const AutoStopTargetEvidence stop_evidence{aim_frame.observation_epoch, aim_frame.sequence,
                        stop_observed_at != std::chrono::steady_clock::time_point{}
                            ? std::chrono::duration_cast<std::chrono::nanoseconds>(stop_observed_at.time_since_epoch()).count() : 0};
                    stop->publish_target(permits.admission_until, permits.reason, stop_evidence);
                    stop->publish_tracking_target(permits.tracking_until, stop_evidence);
                }

                if (aim_result.status == AimStatus::SUCCESS &&
                    aim_result.has_command) {
                    const MouseMoveCommand command{
                        aim_result.command.dx_counts,
                        aim_result.command.dy_counts};
                    const auto dispatch_weapon_session = sample_aim_weapon_session();
                    if (dispatch_weapon_session.reset_aim) aim_reset_requested.store(true, std::memory_order_release);
                    bool dispatch_allowed = runtime::detail::aim_frame_dispatch_allowed(
                        aim_frame, safety_gate.can_dispatch(), frame_weapon_session, dispatch_weapon_session) &&
                        (!config.recoil.enabled || config.recoil.mixed_aim);
                    if (output_arbiter) dispatch_allowed = dispatch_allowed && output_slot.guard.owns_lock() &&
                        aim_frame.recoil_y_owned == output_arbiter->recoil_y_owned();
                    if (dispatch_allowed && config.recoil.enabled) {
                        dispatch_allowed = motion_ledger->revision() == aim_frame.external_motion.revision &&
                            motion_ledger->permits(command, RecoilClock::now());
                    }
                    auto mouse_backend_completed =
                        std::chrono::steady_clock::now();
                    MouseMoveReceipt mouse_receipt;
                    // 压枪占Y期间把追踪X交给压枪线程，与下一条压枪命令合并为单一X输出；
                    // 追踪位移由Aim自身记账，外部位移账本只记录压枪配方。
                    const auto recoil_target = recoil_worker.load();
                    const bool fuse_tracking_x = dispatch_allowed && config.recoil.enabled && config.recoil.mixed_aim &&
                        aim_frame.recoil_y_owned && recoil_target != nullptr && command.dx_counts != 0;
                    if (dispatch_allowed && !fuse_tracking_x && !runtime::detail::aim_output_fresh_before_send(
                            aim_frame, safety_gate, output_slot, mouse_backend_completed)) {
                        dispatch_allowed = false;
                        record_aim_rejection(output_slot, frame->timing.source_time_timing_valid);
                    }
                    if (fuse_tracking_x) {
                        recoil_target->submit_tracking_x(command.dx_counts);
                        mouse_sent = true;
                    } else if (dispatch_allowed) {
                        const auto mouse_started = mouse_backend_completed;
                        mouse_receipt = mouse->move(command);
                        mouse_sent = mouse_receipt.succeeded;
                        if (config.recoil.enabled) {
                            if (!motion_ledger->record(command, mouse_receipt, false)) output_arbiter->latch_output_fault();
                        }
                        mouse_backend_completed =
                            mouse_receipt.backend_completed_at ==
                                std::chrono::steady_clock::time_point{}
                                ? std::chrono::steady_clock::now()
                                : mouse_receipt.backend_completed_at;
                        mouse_elapsed_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_backend_completed - mouse_started)
                                .count();
                        profile.mouse_backend_completion_timing_valid = true;
                        profile.control_to_mouse_backend_completion_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_backend_completed -
                                aim_frame.control_at).count();
                        profile.capture_to_mouse_backend_completion_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_backend_completed -
                                frame->timing.captured_at).count();
                        if (profile.source_timing_valid) {
                            profile.source_to_mouse_backend_completion_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_backend_completed -
                                    frame->timing.source_time_at).count();
                        }
                        if (mouse_receipt.protocol_ack_received &&
                            mouse_receipt.protocol_ack_received_at !=
                                std::chrono::steady_clock::time_point{}) {
                            profile.mouse_protocol_ack_timing_valid = true;
                            profile.control_to_mouse_protocol_ack_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.protocol_ack_received_at -
                                    aim_frame.control_at).count();
                            profile.capture_to_mouse_protocol_ack_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.protocol_ack_received_at -
                                    frame->timing.captured_at).count();
                            if (profile.source_timing_valid) {
                                profile.source_to_mouse_protocol_ack_ms =
                                    std::chrono::duration<double, std::milli>(
                                        mouse_receipt.protocol_ack_received_at -
                                        frame->timing.source_time_at).count();
                            }
                        }
                        if (mouse_receipt.physical_effect_observed &&
                            mouse_receipt.physical_effect_at !=
                                std::chrono::steady_clock::time_point{}) {
                            profile.mouse_physical_effect_timing_valid = true;
                            profile.control_to_mouse_physical_effect_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.physical_effect_at -
                                    aim_frame.control_at).count();
                            profile.capture_to_mouse_physical_effect_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.physical_effect_at -
                                    frame->timing.captured_at).count();
                            if (profile.source_timing_valid) {
                                profile.source_to_mouse_physical_effect_ms =
                                    std::chrono::duration<double, std::milli>(
                                        mouse_receipt.physical_effect_at -
                                        frame->timing.source_time_at).count();
                            }
                        }
                    }
                    // Aim 先记录预计算命令，Mouse 返回后再用同一序号原位
                    // 确认。安全门在两次检查间释放或后端失败时确认零，
                    // 绝不让未被后端接受的命令进入下一帧的延迟命令与在途库存。
                    const bool backend_completion_recorded =
                        aim->record_backend_completed_command(
                            aim_result.command.sequence,
                            mouse_backend_completed,
                            mouse_sent ? command.dx_counts : 0,
                            mouse_sent ? command.dy_counts : 0);
                    if (!backend_completion_recorded) {
                        safety_gate.block_visual_output();
                        aim_reset_requested.store(
                            true, std::memory_order_release);
                        set_error("Aim 后端完成反馈与预计算历史不一致");
                        LOG_ERROR("runtime", "Aim后端反馈拒绝：seq={}，frame_allowed={}，dispatch_allowed={}，sent={}，command=({}, {})，control_ns={}，completed_ns={}",
                            aim_result.command.sequence, aim_frame.lock_active, dispatch_allowed, mouse_sent,
                            command.dx_counts, command.dy_counts,
                            std::chrono::duration_cast<std::chrono::nanoseconds>(aim_frame.control_at.time_since_epoch()).count(),
                            std::chrono::duration_cast<std::chrono::nanoseconds>(mouse_backend_completed.time_since_epoch()).count());
                    }
                    if (dispatch_allowed && !mouse_sent) {
                        safety_gate.emergency_stop();
                        aim_reset_requested.store(true,
                                                  std::memory_order_release);
                        set_error(mouse->last_error());
                    }
                }
                // 预览、遥测及下一帧图像处理不占后端时隙。
                if (output_slot.guard.owns_lock()) output_slot.guard.unlock();
                runtime::detail::finish_aim_output_slot(*aim, output_slot);
            } else {
                aim_result.status = AimStatus::NOT_RUN;
                camera_motion.reset();
                aim_reset_requested.store(true, std::memory_order_release);
            }
            const auto finished = std::chrono::steady_clock::now();
            profile.mouse_ms = mouse_elapsed_ms;
            profile.total_ms = std::chrono::duration<double, std::milli>(
                finished - frame->timing.captured_at).count();
            const std::span<const Detection> preview_detections =
                profile.detector.status == DetectionStatus::SUCCESS && detections.empty() &&
                    !config.team_filter.enabled
                    ? std::span<const Detection>(aim_frame.detections)
                    : std::span<const Detection>(detections);
            // 本帧输出已经完成，采集只复制被选中的同帧像素，不等待编码/磁盘。
            // 此开销位于service尾部，仍会影响下一帧服务时间，不能称作零开销。
            const auto collection_source = config.source_context.enabled
                ? source_context_client.snapshot() : source_context::SourceContextSnapshot{};
            const bool collect_frame = collection_frame_gate.accept(
                config.source_context.enabled, collection_source, frame->timing,
                std::chrono::steady_clock::now(),
                config.capture.backend == CaptureBackend::NDI &&
                    !config.capture.ndi_clock_sync_url.empty());
            if (data_collector && collect_frame) {
                if (startup_adapter.before_collection_offer)
                    startup_adapter.before_collection_offer(frame_detector_generation, profile.detector.status);
                const auto collection_weapon = config.gsi.enabled
                    ? gsi_receiver->snapshot() : weapon::WeaponSnapshot{};
                data_collector->offer(*frame, preview_detections,
                    profile.detector.status, frame_detector_generation,
                    runtime::detail::collection_game_context_allowed(config.gsi.enabled,
                        collection_weapon, std::chrono::steady_clock::now()), frame_runtime_generation);
            }
            const float control_center_x = frame->source_pixels_per_pixel_x > 0.0
                ? static_cast<float>(
                    (frame->source_width * 0.5 - frame->roi_x) /
                    frame->source_pixels_per_pixel_x)
                : 0.0f;
            const float control_center_y = frame->source_pixels_per_pixel_y > 0.0
                ? static_cast<float>(
                    (frame->source_height * 0.5 - frame->roi_y) /
                    frame->source_pixels_per_pixel_y)
                : 0.0f;
            RuntimeServiceProfile service;
            service.preview_attempted =
                frame->storage == CapturedFrameStorage::CPU_BGR;
            if (frame->storage == CapturedFrameStorage::CPU_BGR) {
                const auto preview_started = probes_enabled
                    ? std::chrono::steady_clock::now()
                    : std::chrono::steady_clock::time_point{};
                service.preview_published = preview_channel.publish(
                    frame->bgr, frame->timing.sequence,
                    control_center_x, control_center_y,
                    profile.detector.status, aim_result.status,
                    preview_detections, aim_result,
                    std::chrono::steady_clock::now());
                if (probes_enabled) {
                    service.preview_ms =
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() -
                            preview_started).count();
                }
            }
            SnapshotUpdateResult snapshot_result = update_pipeline_snapshot(
                *frame, frame_detector_generation, profile, service, overwritten_frames_at_consume,
                aim_result, preview_detections, aim_frame,
                aim_frame.control_center_x, aim_frame.control_center_y,
                mouse->status(), mouse_sent, aim_frame.lock_active,
                filtered_phantom_heads);
            if (probes_enabled) {
                const auto tail_finished = std::chrono::steady_clock::now();
                service.valid = true;
                service.snapshot_ms = snapshot_result.snapshot_ms;
                service.snapshot_lock_wait_ms =
                    snapshot_result.snapshot_lock_wait_ms;
                service.debug_ring_ms = snapshot_result.debug_ring_ms;
                service.profile_window_ms =
                    snapshot_result.profile_window_ms;
                service.service_tail_ms =
                    std::chrono::duration<double, std::milli>(
                        tail_finished - finished).count();
                service.pipeline_service_ms =
                    std::chrono::duration<double, std::milli>(
                        tail_finished - pipeline_started).count();
                service.pipeline_complete_ms =
                    std::chrono::duration<double, std::milli>(
                        tail_finished - frame->timing.captured_at).count();
                const bool publication_failed = snapshot_result.pending_token && !debug_samples.finalize(
                        snapshot_result.pending_token,
                        [&service](RuntimePipelineSample& sample) noexcept {
                            sample.service = service;
                        });
                if (snapshot_result.publication_lock.owns_lock()) snapshot_result.publication_lock.unlock();
                if (publication_failed) {
                    fail_runtime("性能探针样本两阶段发布失败");
                    return;
                }
            }
        }
    }

    bool configure_movement(const movement::Config& value) noexcept {
        if (safety_gate.grenade_suspended()) return value == config.movement;
        if (value.enabled && !movement::valid_config(value)) return false;
        if (auto worker = movement_worker.load()) {
            if (!(config.movement == value)) {
                auto applied = value;
                if (!value.enabled && !movement::valid_config(value)) {
                    applied = config.movement;
                    applied.enabled = false;
                }
                worker->configure(applied);
            }
            config.movement = value;
            return true;
        }
        if (movement_start_failed && config.movement == value) return false;
        movement_start_failed = false;
        config.movement = value;
        if (!value.enabled) return true;
        try {
            auto worker = std::make_shared<movement::Worker>(mouse, [this] {
                // 只沿用应用已有输出开关/急停；身法没有视觉、武器或地面前提。
                return config.mouse.allow_send_input && !stop_requested.load() &&
                    !safety_gate.grenade_suspended() && safety_gate.output_armed() && !safety_gate.emergency_stopped();
            }, [this](bool suspended) {
                if (auto counter_strafe = auto_stop_worker.load()) {
                    counter_strafe->set_movement_suspended(suspended);
                    return !suspended || counter_strafe->movement_suspension_ready();
                }
                return true;
            });
            if (!worker->start(value)) {
                movement_start_failed = true;
                std::lock_guard lock(snapshot_mutex);
                current_snapshot.movement = worker->snapshot();
                current_snapshot.movement.state = movement::State::FAULT;
                current_snapshot.movement.error = "身法输入订阅失败或设备不支持；关闭后重新启用可重试";
                return false;
            }
            movement_worker.store(std::move(worker));
            return true;
        } catch (...) { movement_start_failed = true; return false; }
    }

    void stop_training() noexcept {
        // 先冻结设备水位，再让后台排空；不发送任何软件按键或鼠标命令。
        if (training_device) training_device->set_input_report_subscription(false);
        if (auto session = training.load()) session->stop();
        training_device.reset();
    }

    bool stop_grenade_outputs(std::string& reason) {
        // 取消标志不是清理确认。复用各worker的有界停止协议，等待其输入归还，
        // 采集与推理线程保持运行；随后穿过Aim同一提交锁排空在途发送。
        grenade_workers_stopped = true;
        if (auto worker = movement_worker.load()) worker->stop();
        if (auto worker = trigger_worker.load()) worker->stop();
        if (auto worker = recoil_worker.load()) worker->stop();
        if (auto worker = auto_stop_worker.load()) worker->stop();
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(std::clamp(config.mouse.kmbox_command_timeout_ms, 1, 1000) + 100);
        std::unique_lock<std::timed_mutex> barrier;
        while (output_arbiter && std::chrono::steady_clock::now() < deadline) {
            barrier = output_arbiter->try_enter_cleanup();
            if (barrier.owns_lock()) break;
        }
        if (output_arbiter && !barrier.owns_lock()) {
            reason = "既有输出尚未完成，无法借用道具控制"; return false;
        }
        bool clean = mouse && !mouse->left_button_faulted() && !mouse->left_button_cleanup_required();
        if (auto worker = movement_worker.load()) clean = clean && worker->snapshot().state != movement::State::FAULT;
        if (auto worker = trigger_worker.load()) {
            const auto state = worker->snapshot(); clean = clean && !state.faulted && !state.button_may_be_down;
        }
        if (auto worker = recoil_worker.load()) clean = clean && !worker->snapshot().faulted;
        if (auto worker = auto_stop_worker.load()) {
            const auto state = worker->snapshot(); clean = clean && !state.cleanup_unknown && state.status != AutoStopStatus::FAULT;
        }
        if (!clean) reason = "既有输出清理未完成，道具控制未接管";
        return clean;
    }

    bool resume_grenade_outputs() {
        if (!grenade_workers_stopped) return true;
        const int timeout = config.mouse.backend == MouseBackend::MAKCU
            ? config.mouse.makcu_command_timeout_ms : config.mouse.kmbox_command_timeout_ms;
        bool ready = true;
        if (auto worker = auto_stop_worker.load()) {
            ready = worker->start(config.auto_stop, timeout) && ready;
            worker->set_paused(auto_stop_user_paused.load());
        }
        if (auto worker = trigger_worker.load()) {
            auto trigger_config = config.trigger;
            if (trigger_config.require_stop) trigger_config.allow_estimated_stop = true;
            trigger_config.person_class_ids = config.aim.person_class_ids;
            trigger_config.head_class_ids = config.aim.head_class_ids;
            trigger_config.ct_class_ids = config.team_filter.ct_class_ids;
            trigger_config.t_class_ids = config.team_filter.t_class_ids;
            trigger_config.cycle_resume_each_shot =
                config.auto_stop.cycle_enabled && config.auto_stop.corrected_cycle_timing;
            ready = worker->start(trigger_config) && ready;
        }
        if (auto worker = recoil_worker.load()) ready = worker->start(config.recoil) && ready;
        if (auto worker = movement_worker.load()) ready = worker->start(config.movement) && ready;
        grenade_workers_stopped = false;
        aim_reset_requested.store(true);
        return ready;
    }

    bool grenade_control_valid(std::uint64_t id, std::uint64_t epoch) const noexcept {
        try {
            if (grenade_active_id.load() != id || grenade_cancel_epoch.load() != epoch ||
                stop_requested.load() || safety_gate.emergency_stopped() || !safety_gate.input_healthy()) return false;
            std::lock_guard lock(snapshot_mutex);
            return current_snapshot.state == RuntimeState::RUNNING;
        } catch (...) { return false; }
    }

    void finish_grenade_control(std::uint64_t id, std::uint64_t generation, bool cleanup_known) noexcept {
        try {
            std::lock_guard lock(lifecycle_mutex);
            if (grenade_active_id.load() != id || runtime_generation != generation) return;
            grenade_active_id.store(0);
            RuntimeState state;
            { std::lock_guard lock(snapshot_mutex); state = current_snapshot.state; }
            if (!cleanup_known) {
                safety_gate.emergency_stop(); ++grenade_cancel_epoch;
                set_error("道具输入清理未确认，其他输出保持暂停");
                return;
            }
            if (state != RuntimeState::RUNNING || stop_requested.load()) return;
            // End或解除武装只改变原有SafetyGate；重启空闲worker不会重新武装。
            if (!resume_grenade_outputs()) {
                safety_gate.emergency_stop(); ++grenade_cancel_epoch;
                set_error("归还道具控制后输出模块恢复失败"); return;
            }
            safety_gate.set_grenade_suspended(false);
        } catch (...) { safety_gate.emergency_stop(); ++grenade_cancel_epoch; }
    }

    void release_modules() noexcept {
        // 生产线程已回收或尚未启动；先排空并关闭携带旧模型身份的采集会话。
        // 初始化失败、启动期故障与直接重启必须与显式 stop 同样收尾。
        if (data_collector) data_collector->stop();
        movement_start_failed = false;
        if (auto worker = movement_worker.exchange(std::shared_ptr<movement::Worker>{})) {
            worker->stop();
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.movement = worker->snapshot();
            current_snapshot.movement_available = false;
        }
        stop_training();
        if (auto worker = trigger_worker.exchange(std::shared_ptr<TriggerWorker>{})) {
            worker->stop();
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.trigger = worker->snapshot();
            current_snapshot.trigger_telemetry_available = true;
            current_snapshot.trigger_execution_log = worker->execution_log();
        }
        if (auto worker = recoil_worker.exchange(std::shared_ptr<RecoilWorker>{})) {
            worker->stop();
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.recoil = worker->snapshot(); current_snapshot.recoil_telemetry_available = true;
            current_snapshot.recoil_execution_log = worker->execution_log();
        }
        // 先停止事件生产，再读尽最终边界；磁盘工作始终在输出锁外。
        if (auto archive = recoil_archive.exchange(std::shared_ptr<RecoilBatchArchive>{})) {
            archive->stop();
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.recoil_archive = archive->snapshot();
        }
        {
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.weapon_snapshot = gsi_receiver->snapshot();
            if (config.recoil.enabled && current_snapshot.recoil_telemetry_available) {
                const auto& id = current_snapshot.weapon_snapshot.canonical_id;
                const auto found = recoil_profile_statuses.find(id);
                current_snapshot.recoil_profile_status = id.empty() ? "等待有效武器身份" :
                    found == recoil_profile_statuses.end() ? id + "：无匹配曲线" : found->second;
            }
        }
        if (owns_gsi) gsi_receiver->stop();
        source_context_client.stop();
        if (auto worker = auto_stop_worker.exchange(
                std::shared_ptr<AutoStopWorker>{})) {
            worker->stop();
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.auto_stop_execution_log = worker->execution_log();
            current_snapshot.auto_stop = worker->snapshot();
        }
        if (output_arbiter) {
            std::lock_guard lock(snapshot_mutex);
            current_snapshot.output_arbitration = output_arbiter->snapshot();
            current_snapshot.output_arbitration_available = true;
        }
        output_arbiter.reset();
        if (mouse && owns_mouse) mouse->close();
        // CUDA registration 持有 D3D11 资源引用。先销毁 Detector/registration，
        // 再关闭 Capture 的 D3D11 设备，保持跨 API 释放顺序可解释。
        if (detector) detector->reset();
        if (capture) capture->close();
        if (aim) aim->reset();
        mouse.reset();
        owns_mouse = false;
        capture.reset();
        detector.reset();
        aim.reset();
    }
};

const char* RuntimeStateName(RuntimeState state) noexcept {
    switch (state) {
        case RuntimeState::STOPPED: return "STOPPED";
        case RuntimeState::STARTING: return "STARTING";
        case RuntimeState::RUNNING: return "RUNNING";
        case RuntimeState::STOPPING: return "STOPPING";
        case RuntimeState::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

const char* DetectorReloadStateName(DetectorReloadState state) noexcept {
    switch (state) {
        case DetectorReloadState::IDLE: return "IDLE";
        case DetectorReloadState::LOADING: return "LOADING";
        case DetectorReloadState::SUCCEEDED: return "SUCCEEDED";
        case DetectorReloadState::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

Runtime::Runtime(std::shared_ptr<weapon::GsiReceiver> shared_gsi) : impl_(std::make_shared<Impl>()) {
    if (shared_gsi) { impl_->gsi_receiver = std::move(shared_gsi); impl_->owns_gsi = false; }
    Log::register_module("runtime", LogLevel::INFO);
}

std::unique_ptr<Runtime> runtime::detail::make_runtime_with_startup_adapter(
        StartupAdapter adapter) {
    auto runtime = std::make_unique<Runtime>();
    runtime->impl_->startup_adapter = std::move(adapter);
    return runtime;
}

Runtime::~Runtime() {
    stop();
}

RuntimeGrenadeControl::RuntimeGrenadeControl(std::function<bool()> valid,
    std::function<CaptureStatus(CapturedFrame&)> grab,
    std::function<source_context::SourceContextSnapshot()> source,
    std::function<void(bool)> release)
    : valid_(std::move(valid)), grab_(std::move(grab)), source_(std::move(source)), release_(std::move(release)) {}
RuntimeGrenadeControl::~RuntimeGrenadeControl() { finish(); }
bool RuntimeGrenadeControl::valid() const noexcept {
    try { return !finished_.load() && valid_ && valid_(); } catch (...) { return false; }
}
CaptureStatus RuntimeGrenadeControl::grab(CapturedFrame& frame) noexcept {
    try {
        if (!valid()) return CaptureStatus::ACCESS_LOST;
        const auto status = grab_(frame);
        if (!valid()) { frame = {}; return CaptureStatus::ACCESS_LOST; }
        return status;
    } catch (...) { frame = {}; return CaptureStatus::FAILURE; }
}
source_context::SourceContextSnapshot RuntimeGrenadeControl::source_snapshot() const noexcept {
    try { return valid() && source_ ? source_() : source_context::SourceContextSnapshot{}; }
    catch (...) { return {}; }
}
void RuntimeGrenadeControl::finish(bool cleanup_known) noexcept {
    if (finished_.exchange(true)) return;
    try { if (release_) release_(cleanup_known); } catch (...) {}
}

std::shared_ptr<RuntimeGrenadeControl> Runtime::acquire_grenade_control(
    std::atomic_bool& canceled, std::string& reason, bool require_cpu_roi) noexcept {
    try {
        if (!impl_) { reason = "Runtime不可用"; return {}; }
        std::unique_lock lock(impl_->lifecycle_mutex, std::try_to_lock);
        if (!lock.owns_lock()) { reason = "Runtime正在切换，请稍后重试"; return {}; }
        RuntimeState state;
        { std::lock_guard snapshot_lock(impl_->snapshot_mutex); state = impl_->current_snapshot.state; }
        if (state != RuntimeState::RUNNING || canceled.load() || impl_->stop_requested.load() ||
            impl_->safety_gate.emergency_stopped() || !impl_->safety_gate.input_healthy() ||
            !impl_->config.mouse.allow_send_input || !impl_->mouse || !impl_->mouse->output_owner_exclusive() ||
            impl_->mouse->status() != MouseStatus::READY) {
            reason = "Runtime或输入状态不能借用独占控制"; return {};
        }
        if (impl_->grenade_active_id.load() || impl_->safety_gate.grenade_suspended()) {
            reason = "已有独占控制尚未归还"; return {};
        }
        if (require_cpu_roi && (impl_->gpu_interop_enabled() || impl_->config.capture.roi_width != 320 ||
            impl_->config.capture.roi_height != 320)) {
            reason = "道具对齐需要当前Runtime的320×320 CPU图像"; return {};
        }
        const auto id = ++impl_->grenade_next_id;
        const auto generation = impl_->runtime_generation;
        const auto epoch = impl_->grenade_cancel_epoch.load();
        impl_->grenade_active_id.store(id);
        impl_->safety_gate.set_grenade_suspended(true);
        bool clean = false;
        try { clean = impl_->stop_grenade_outputs(reason); }
        catch (...) { reason = "既有输出交接异常"; }
        if (!clean || canceled.load() || !impl_->grenade_control_valid(id, epoch)) {
            if (reason.empty()) reason = "道具控制请求已取消";
            lock.unlock();
            impl_->finish_grenade_control(id, generation, clean);
            return {};
        }
        const std::weak_ptr<Impl> weak = impl_;
        try {
            auto result = std::shared_ptr<RuntimeGrenadeControl>(new RuntimeGrenadeControl(
                [weak,id,epoch] { const auto value = weak.lock(); return value && value->grenade_control_valid(id,epoch); },
                [weak,last_sequence=std::uint64_t{0}](CapturedFrame& output) mutable {
                    const auto value = weak.lock();
                    if (!value) return CaptureStatus::ACCESS_LOST;
                    // stop/start可重置原槽；只在复制这张小ROI时短持生命周期锁。
                    std::unique_lock copy_lock(value->lifecycle_mutex, std::try_to_lock);
                    if (!copy_lock.owns_lock()) return CaptureStatus::NO_FRAME;
                    const auto latest = value->frame_queue.peek_latest();
                    if (!latest || latest->timing.sequence <= last_sequence) return CaptureStatus::NO_FRAME;
                    if (latest->storage != CapturedFrameStorage::CPU_BGR || latest->width != 320 || latest->height != 320)
                        return CaptureStatus::INVALID_CONFIG;
                    output = *latest;
                    output.bgr = latest->bgr.clone();
                    output.bgr_storage.reset();
                    last_sequence = latest->timing.sequence;
                    return CaptureStatus::FRAME;
                },
                [weak] {
                    const auto value = weak.lock();
                    if (!value) return source_context::SourceContextSnapshot{};
                    if (!value->config.source_context.enabled) {
                        return source_context::disabled_focused_snapshot();
                    }
                    return value->source_context_client.snapshot();
                },
                [weak,id,generation](bool known) { if (const auto value = weak.lock()) value->finish_grenade_control(id,generation,known); }));
            reason.clear();
            return result;
        } catch (...) {
            lock.unlock(); impl_->finish_grenade_control(id,generation,true);
            reason = "创建道具控制借用失败"; return {};
        }
    } catch (...) { reason = "道具控制借用失败"; return {}; }
}

bool Runtime::set_data_collector(
        std::shared_ptr<data_collection::Collector> collector) noexcept {
    try {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        if (impl_->capture_thread.joinable() || impl_->pipeline_thread.joinable() ||
            impl_->detector_reload_thread.joinable()) return false;
        impl_->data_collector = std::move(collector);
        return true;
    } catch (...) { return false; }
}

bool Runtime::start(const AppConfig& config) noexcept {
    return start(config, {});
}

bool Runtime::start_data_collection(const data_collection::Config& config,
        const RuntimeSnapshot& expected, std::string& error) noexcept {
    try {
        if (!impl_) { error = "Runtime未初始化，无法开始采集"; return false; }
        std::unique_lock owner(impl_->lifecycle_mutex, std::try_to_lock);
        if (!owner.owns_lock()) {
            error = "Runtime正在启动、停止或切换模型，请完成后重新开始采集";
            return false;
        }
        auto bound_config = config;
        std::string loaded_names;
        {
            std::lock_guard snapshot_lock(impl_->snapshot_mutex);
            const auto& current = impl_->current_snapshot;
            if (current.state != RuntimeState::RUNNING || expected.state != RuntimeState::RUNNING ||
                impl_->stop_requested.load(std::memory_order_acquire) ||
                current.detector_reload_state == DetectorReloadState::LOADING ||
                expected.runtime_generation == 0 || expected.detector_generation == 0 ||
                current.runtime_generation != expected.runtime_generation ||
                current.detector_generation != expected.detector_generation ||
                current.active_model_path != expected.active_model_path ||
                config.model_path != current.active_model_path) {
                error = "Runtime或模型已变化，请核对当前模型后重新开始采集";
                return false;
            }
            if (impl_->active_model_sha256.empty() ||
                (!config.expected_model_sha256.empty() &&
                 config.expected_model_sha256 != impl_->active_model_sha256)) {
                error = "模型字节身份与已加载模型不同，请重新加载模型并确认类别后采集";
                return false;
            }
            bound_config.expected_model_sha256 = impl_->active_model_sha256;
            loaded_names = current.active_model_class_names;
            if (current.d3d11_cuda_interop || current.d3d11_directml_interop) {
                error = "当前GPU纹理路径不支持图片采集，请停止后选择CPU图像路径";
                return false;
            }
        }
        // 只信当前代的模型元数据。旧模型无法解析 names 时仍允许工作区手工核对。
        const auto names = model_workspace::parse_model_class_names(loaded_names);
        if (names && *names != bound_config.class_names) {
            error = "类别名称/顺序与已加载模型不同，请先同步已加载模型类别";
            return false;
        }
        if (!impl_->data_collector) { error = "图片采集模块未接入"; return false; }
        // 模型哈希和会话创建可能访问磁盘，不持snapshot锁；生命周期锁阻止stop或新重载穿过提交。
        return impl_->data_collector->start(bound_config, error,
            {expected.runtime_generation, expected.detector_generation});
    } catch (const std::exception& exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "采集提交失败";
        return false;
    }
}

bool Runtime::start(const AppConfig& config,
                    std::shared_ptr<IMouseController> input_device,
                    std::optional<RecoilArchiveConfig> archive) noexcept {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lifecycle_lock(impl_->lifecycle_mutex);
    // 上次失败可能留下已退出但仍 joinable 的线程，先完整回收。
    if (impl_->capture_thread.joinable() || impl_->pipeline_thread.joinable() ||
        impl_->detector_reload_thread.joinable()) {
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->frame_queue.stop();
        if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
        if (impl_->pipeline_thread.joinable()) impl_->pipeline_thread.join();
        if (impl_->detector_reload_thread.joinable()) {
            impl_->detector_reload_thread.join();
        }
        impl_->detector_reload_running.store(false,
                                             std::memory_order_release);
        impl_->release_modules();
    }
    impl_->set_state(RuntimeState::STARTING);
    try {
        // 证据配置只取实际执行配置，调用者只能提供归档身份与资源位置。
        if (archive) archive->recoil = config.recoil;
        impl_->recoil_archive_config = std::move(archive);
        if (!impl_->initialize(config, std::move(input_device))) {
            impl_->release_modules();
            impl_->set_state(RuntimeState::FAILED);
            return false;
        }
        const auto capture_task = [this] {
            impl_->capture_loop();
        };
        impl_->capture_thread = impl_->startup_adapter.create_thread
            ? impl_->startup_adapter.create_thread(capture_task)
            : std::thread(capture_task);
        const auto pipeline_task = [this] {
            impl_->pipeline_loop();
        };
        impl_->pipeline_thread = impl_->startup_adapter.create_thread
            ? impl_->startup_adapter.create_thread(pipeline_task)
            : std::thread(pipeline_task);
        if (impl_->startup_adapter.before_running) impl_->startup_adapter.before_running(*this);
        bool running_published = false;
        {
            // 成功与 fail_runtime 的失败发布共用一把锁，失败先发生时不得覆盖。
            std::lock_guard lock(impl_->snapshot_mutex);
            if (impl_->current_snapshot.state == RuntimeState::STARTING &&
                !impl_->stop_requested.load(std::memory_order_acquire)) {
                impl_->current_snapshot.state = RuntimeState::RUNNING;
                if (impl_->config.mouse.allow_send_input &&
                    impl_->auto_arm_pending_.load(std::memory_order_acquire) &&
                    !impl_->detector_reload_running.load(std::memory_order_acquire) &&
                    !impl_->safety_gate.emergency_stopped() &&
                    impl_->safety_gate.input_healthy()) {
                    if (impl_->safety_gate.arm()) {
                        impl_->auto_arm_pending_.store(false, std::memory_order_release);
                    }
                }
                impl_->current_snapshot.output_armed = impl_->safety_gate.output_armed();
                running_published = true;
            }
        }
        if (!running_published) {
            // fail_runtime 先请求停止、后发布错误；在锁外等线程退出，保证返回时失败信息完整。
            if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
            if (impl_->pipeline_thread.joinable()) impl_->pipeline_thread.join();
            // 线程已不再 joinable，下次 start 的线程回收分支不会再替本轮清理模块。
            impl_->release_modules();
            return false;
        }
        LOG_INFO("runtime", "Runtime 已启动: provider={}",
                 impl_->detector->backend_name());
        return true;
    } catch (...) {
        impl_->fail_runtime("启动 Runtime 时发生未知异常");
        // fail_runtime 已停止并唤醒流水线；构造后续线程失败时先回收已启动线程。
        if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
        if (impl_->pipeline_thread.joinable()) impl_->pipeline_thread.join();
        // 首个线程也可能尚未构造：子 worker 与订阅仍须同步释放，保留 FAILED 诊断。
        impl_->release_modules();
        return false;
    }
}

void Runtime::stop() noexcept {
    if (!impl_) return;
    ++impl_->grenade_cancel_epoch;
    std::lock_guard<std::mutex> lifecycle_lock(impl_->lifecycle_mutex);
    impl_->auto_arm_pending_.store(false, std::memory_order_release);
    impl_->safety_gate.emergency_stop();
    if (auto worker = impl_->auto_stop_worker.load()) worker->cancel();
            if (auto trigger = impl_->trigger_worker.load()) trigger->cancel();
            if (auto recoil = impl_->recoil_worker.load()) recoil->cancel();
    impl_->set_state(RuntimeState::STOPPING);
    impl_->stop_requested.store(true, std::memory_order_release);
    impl_->frame_queue.stop();
    try {
        if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
        if (impl_->pipeline_thread.joinable()) impl_->pipeline_thread.join();
        // ORT/TensorRT Session 创建不可取消。停止请求先让候选线程放弃切换，
        // 再等待加载自然结束，保证 Runtime 析构后没有后台资源访问。
        if (impl_->detector_reload_thread.joinable()) {
            impl_->detector_reload_thread.join();
        }
    } catch (...) {
    }
    const std::uint64_t final_runtime_overwritten_frames =
        impl_->frame_queue.overwritten_frames();
    impl_->detector_reload_running.store(false, std::memory_order_release);
    impl_->release_modules();
    // Pipeline 已退出后清除旧预览，但保留三槽大缓冲和用户的启用选择。
    // 下次启动会从新会话首帧重新发布，不把停止前图像误当成实时画面。
    const auto preview_stats = impl_->preview_channel.finish_session();
    {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        impl_->current_snapshot.state = RuntimeState::STOPPED;
        impl_->current_snapshot.capture_status = CaptureStatus::CLOSED;
        impl_->current_snapshot.mouse_status = MouseStatus::CLOSED;
        impl_->current_snapshot.detector_reload_state =
            DetectorReloadState::IDLE;
        impl_->current_snapshot.detector_reload_error.clear();
        impl_->current_snapshot.output_armed = false;
        impl_->current_snapshot.input_healthy =
            impl_->safety_gate.input_healthy();
        impl_->current_snapshot.aim_hold_active = false;
        impl_->current_snapshot.emergency_stopped = true;
        impl_->current_snapshot.preview_enabled = preview_stats.enabled;
        impl_->current_snapshot.preview_sampled_frames = std::max(
            impl_->current_snapshot.preview_sampled_frames,
            preview_stats.sampled_frames);
        impl_->current_snapshot.preview_dropped_frames = std::max(
            impl_->current_snapshot.preview_dropped_frames,
            preview_stats.dropped_frames);
        // 最后一个 Pipeline 样本完成后到 stop() 封口之间仍可能发生 latest-only
        // 覆盖。线程 join 后读取终值，正式覆盖阶段才能包含这段尾差。
        impl_->current_snapshot.overwritten_frames =
            final_runtime_overwritten_frames;
    }
}

bool Runtime::reload_detector(const DetectorConfig& config) noexcept {
    if (!impl_) return false;
    try {
        std::lock_guard<std::mutex> lifecycle_lock(impl_->lifecycle_mutex);

        const auto collection = impl_->data_collector
            ? impl_->data_collector->snapshot() : data_collection::Snapshot{};
        if (collection.active || collection.draining) {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            impl_->current_snapshot.detector_reload_state = DetectorReloadState::FAILED;
            impl_->current_snapshot.detector_reload_error =
                "请先结束图片采集，再切换模型以保持样本身份一致";
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            if (impl_->current_snapshot.state != RuntimeState::RUNNING ||
                impl_->stop_requested.load(std::memory_order_acquire) ||
                impl_->detector_reload_running.load(
                    std::memory_order_acquire)) {
                return false;
            }
        }

        if (impl_->gpu_interop_enabled()) {
            // 互操作预处理器会跨帧缓存三槽 D3D11 资源的 CUDA 注册。
            // 热重载销毁旧 Session 时 Capture 线程仍可能向空闲槽提交 GPU copy，
            // 因此首版契约要求先停止 Runtime，再更换模型并重新启动。
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            impl_->current_snapshot.detector_reload_state =
                DetectorReloadState::FAILED;
            impl_->current_snapshot.detector_reload_error =
                "D3D11 GPU 互操作启用时不支持 Detector 热重载；"
                "请停止 Runtime 后更换模型";
            return false;
        }

        AppConfig candidate_config = impl_->config;
        candidate_config.detector = config;
        std::string validation_error;
        if (!validate_app_config(candidate_config, validation_error)) {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            impl_->current_snapshot.detector_reload_state =
                DetectorReloadState::FAILED;
            impl_->current_snapshot.detector_reload_error = validation_error;
            return false;
        }

        // 已结束的 std::thread 仍是 joinable；创建下一次请求前先回收句柄。
        if (impl_->detector_reload_thread.joinable()) {
            impl_->detector_reload_thread.join();
        }

        {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            impl_->current_snapshot.detector_reload_state =
                DetectorReloadState::LOADING;
            impl_->current_snapshot.detector_reload_error.clear();
        }
        impl_->detector_reload_running.store(true, std::memory_order_release);

        Impl* const state = impl_.get();
        impl_->detector_reload_thread = std::thread([state, config]() mutable {
            struct ReloadCompletion final {
                std::atomic<bool>& running;
                ~ReloadCompletion() {
                    running.store(false, std::memory_order_release);
                }
            } completion{state->detector_reload_running};

            try {
                LOG_INFO("runtime", "开始异步加载 Detector: model={}",
                         config.model_path);
                auto candidate = std::make_unique<Detector>(config);
                if (!candidate->load()) candidate.reset();
                std::string interop_error;
                if (candidate &&
                    !state->validate_d3d11_interop_detector(
                        *candidate, interop_error)) {
                    candidate.reset();
                }

                if (state->stop_requested.load(std::memory_order_acquire)) {
                    return;
                }

                if (!candidate) {
                    std::string reload_error = interop_error.empty()
                        ? "Detector 模型加载失败: " + config.model_path
                        : interop_error;
                    {
                        std::lock_guard<std::mutex> lock(
                            state->snapshot_mutex);
                        state->current_snapshot.detector_reload_state =
                            DetectorReloadState::FAILED;
                        state->current_snapshot.detector_reload_error.swap(
                            reload_error);
                    }
                    LOG_WARN(
                        "runtime", "Detector 热重载失败，继续使用旧模型: {}",
                        config.model_path);
                    return;
                }

                std::string provider = candidate->backend_name();
                std::string active_model_path = config.model_path;
                auto model_sha256 = candidate->model_sha256();
                std::string model_class_names = candidate->model_metadata("names");
                const std::string loaded_provider = provider;
                const std::string loaded_model_path = active_model_path;
                state->config.detector = std::move(config);
                std::unique_ptr<Detector> retired;
                std::uint64_t generation = 0;
                {
                    std::scoped_lock lock(
                        state->detector_mutex, state->snapshot_mutex);
                    if (state->stop_requested.load(
                            std::memory_order_acquire)) {
                        return;
                    }
                    retired = std::move(state->detector);
                    state->detector = std::move(candidate);
                    state->active_model_sha256.swap(model_sha256);
                    state->current_snapshot.active_model_sha256 = state->active_model_sha256;
                    state->current_snapshot.active_model_class_names.swap(model_class_names);
                    state->safety_gate.block_visual_output();
                    state->aim_reset_requested.store(
                        true, std::memory_order_release);
                    state->current_snapshot.provider.swap(provider);
                    state->current_snapshot.active_model_path.swap(
                        active_model_path);
                    state->current_snapshot.detector_reload_state =
                        DetectorReloadState::SUCCEEDED;
                    state->current_snapshot.detector_reload_error.clear();
                    generation = ++state->current_snapshot.detector_generation;
                    state->active_detector_generation = generation;
                    state->current_snapshot.output_armed = state->safety_gate.output_armed();
                    state->current_snapshot.visual_output_blocked = true;
                }

                // 新模型不能继承旧轨迹和视觉输出许可；普通压枪保留全局武装。retired 在本加载线程析构，
                // 避免 Pipeline 热路径释放 ORT/TensorRT 大型资源。
                LOG_INFO(
                    "runtime", "Detector 热重载成功: generation={}, provider={}, model={}",
                    generation, loaded_provider, loaded_model_path);
                retired.reset();
            } catch (...) {
                if (!state->stop_requested.load(std::memory_order_acquire)) {
                    try {
                        std::lock_guard<std::mutex> lock(
                            state->snapshot_mutex);
                        state->current_snapshot.detector_reload_state =
                            DetectorReloadState::FAILED;
                        state->current_snapshot.detector_reload_error =
                            "Detector 热重载发生未知异常";
                    } catch (...) {
                    }
                    LOG_ERROR("runtime", "Detector 热重载发生未知异常");
                }
            }
        });
        return true;
    } catch (...) {
        impl_->detector_reload_running.store(false, std::memory_order_release);
        try {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            impl_->current_snapshot.detector_reload_state =
                DetectorReloadState::FAILED;
            impl_->current_snapshot.detector_reload_error =
                "创建 Detector 重载线程失败";
        } catch (...) {
        }
        return false;
    }
}

bool Runtime::post_intent(const RuntimeIntent& intent) noexcept {
    if (!impl_) return false;
    switch (intent.type) {
        case RuntimeIntentType::ARM_OUTPUT:
            // 重载完成会强制解除控制武装；加载窗口拒绝新的武装请求，
            // 避免指针交换与主线程 ARM 意图竞争后意外恢复状态。
            if (impl_->detector_reload_running.load(
                    std::memory_order_acquire) ||
                !impl_->safety_gate.arm()) {
                return false;
            }
            impl_->auto_arm_pending_.store(false, std::memory_order_release);
            break;
        case RuntimeIntentType::DISARM_OUTPUT:
            ++impl_->grenade_cancel_epoch;
            impl_->auto_arm_pending_.store(false, std::memory_order_release);
            impl_->safety_gate.disarm();
            if (auto worker = impl_->auto_stop_worker.load()) worker->cancel();
            if (auto trigger = impl_->trigger_worker.load()) trigger->cancel();
            if (auto recoil = impl_->recoil_worker.load()) recoil->cancel();
            break;
        case RuntimeIntentType::INPUT_HEALTH_CHANGED:
            impl_->safety_gate.set_input_health(intent.active);
            if (!intent.active) {
                ++impl_->grenade_cancel_epoch;
                if (auto worker = impl_->auto_stop_worker.load()) worker->cancel();
            if (auto trigger = impl_->trigger_worker.load()) trigger->cancel();
            if (auto recoil = impl_->recoil_worker.load()) recoil->cancel();
            }
            break;
        case RuntimeIntentType::AIM_HOLD_CHANGED:
            impl_->safety_gate.set_hold(intent.active);
            // 按住键只控制物理发送门。Aim 在未按键期间仍按每个观测帧持续
            // 更新轨迹、预测和最新命令，下一次按下即可直接放行当前结果。
            break;
        case RuntimeIntentType::EMERGENCY_STOP:
            ++impl_->grenade_cancel_epoch;
            impl_->auto_arm_pending_.store(false, std::memory_order_release);
            impl_->safety_gate.emergency_stop();
            if (auto worker = impl_->auto_stop_worker.load()) worker->cancel();
            if (auto trigger = impl_->trigger_worker.load()) trigger->cancel();
            if (auto recoil = impl_->recoil_worker.load()) recoil->cancel();
            impl_->aim_reset_requested.store(true, std::memory_order_release);
            break;
        case RuntimeIntentType::RESET_EMERGENCY:
            if (!impl_->safety_gate.reset_emergency()) return false;
            break;
        case RuntimeIntentType::SET_AUTO_STOP_PAUSED: {
            impl_->auto_stop_user_paused.store(intent.active);
            auto worker = impl_->auto_stop_worker.load();
            if (!worker) return false;
            worker->set_paused(intent.active);
            return true;
        }
        case RuntimeIntentType::START:
        case RuntimeIntentType::STOP:
            return false;
    }
    try {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        if (intent.type == RuntimeIntentType::INPUT_HEALTH_CHANGED &&
            intent.active &&
            impl_->current_snapshot.state == RuntimeState::RUNNING &&
            impl_->config.mouse.allow_send_input &&
            impl_->auto_arm_pending_.load(std::memory_order_acquire) &&
            !impl_->stop_requested.load(std::memory_order_acquire) &&
            !impl_->detector_reload_running.load(std::memory_order_acquire) &&
            !impl_->safety_gate.emergency_stopped() &&
            !impl_->safety_gate.visual_output_blocked()) {
            if (impl_->safety_gate.arm()) {
                impl_->auto_arm_pending_.store(false, std::memory_order_release);
            }
        }
        impl_->current_snapshot.output_armed =
            impl_->safety_gate.output_armed();
        impl_->current_snapshot.visual_output_blocked = impl_->safety_gate.visual_output_blocked();
        impl_->current_snapshot.input_healthy =
            impl_->safety_gate.input_healthy();
        impl_->current_snapshot.aim_hold_active =
            impl_->safety_gate.hold_active();
        impl_->current_snapshot.emergency_stopped =
            impl_->safety_gate.emergency_stopped();
    } catch (...) {
        return false;
    }
    return true;
}

bool Runtime::request_auto_stop(std::uint64_t request_id) noexcept {
    if (!impl_ || !impl_->safety_gate.can_dispatch_auxiliary() ||
        impl_->stop_requested.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        if (impl_->current_snapshot.state != RuntimeState::RUNNING) return false;
    }
    if (request_id == 0) return false;
    auto previous = impl_->stop_request_watermark.load();
    do { if (request_id <= previous) return false; } while (!impl_->stop_request_watermark.compare_exchange_weak(previous, request_id));
    auto worker = impl_->auto_stop_worker.load();
    return worker && worker->request(request_id);
}

void Runtime::cancel_auto_stop(std::uint64_t request_id) noexcept {
    if (!impl_) return;
    if (auto worker = impl_->auto_stop_worker.load()) worker->cancel(request_id);
}

RuntimeSnapshot Runtime::snapshot() const noexcept {
    if (!impl_) return {};
    try {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        auto result = impl_->current_snapshot;
        if (auto worker = impl_->movement_worker.load()) {
            result.movement = worker->snapshot();
            result.movement_available = true;
        }
        if (auto session = impl_->training.load()) result.training = session->snapshot();
        if (auto archive = impl_->recoil_archive.load()) result.recoil_archive = archive->snapshot();
        if (auto trigger = impl_->trigger_worker.load()) {
            result.trigger = trigger->snapshot(); result.trigger_telemetry_available = true;
        }
        result.source_context = impl_->source_context_client.snapshot();
        // 当前GSI武器是只读显示上下文；停止态仍需提供给移动 HUD 和界面，
        // 不因此授予任何输出、队伍或停稳许可。
        result.weapon_snapshot = impl_->gsi_receiver->snapshot();
        if (auto recoil = impl_->recoil_worker.load()) {
            result.recoil = recoil->snapshot(); result.recoil_telemetry_available = true;
            const auto& weapon_id = result.weapon_snapshot.canonical_id;
            const auto found = impl_->recoil_profile_statuses.find(weapon_id);
            result.recoil_profile_status = weapon_id.empty() ? "等待有效武器身份" :
                found == impl_->recoil_profile_statuses.end() ? weapon_id + "：无匹配曲线" : found->second;
        }
        if (auto worker = impl_->auto_stop_worker.load()) {
            result.auto_stop = worker->snapshot();
        }
        return result;
    } catch (...) {
        return {};
    }
}

bool Runtime::set_movement_config(const movement::Config& value) noexcept {
    if (!impl_ || (value.enabled && !movement::valid_config(value))) return false;
    std::unique_lock lock(impl_->lifecycle_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    {
        std::lock_guard snapshot_lock(impl_->snapshot_mutex);
        if (impl_->current_snapshot.state != RuntimeState::RUNNING) return false;
    }
    // 未启用时不新建监听线程；已有Worker自行在停用时释放模拟按键。
    return impl_->configure_movement(value);
}

bool Runtime::start_input_training(const std::filesystem::path& directory,
                                   std::shared_ptr<IMouseController> input_device) noexcept {
    if (!impl_) return false;
    try {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (auto prior = impl_->training.load()) {
            const auto view = prior->snapshot();
            if (view && (input_training::is_busy(view->status) ||
                         view->status == input_training::Status::STOP_TIMEOUT)) return false;
        }
        impl_->stop_training();
        auto device = input_device ? std::move(input_device) : impl_->mouse;
        if (!device || !device->set_input_report_subscription(true)) return false;
        std::shared_ptr<input_training::Session> session;
        try {
            auto source = std::make_shared<runtime::detail::InputTrainingSource>(device);
            session = std::make_shared<input_training::Session>();
            if (!session->start(directory, {}, [source] { return source->read(); })) {
                device->set_input_report_subscription(false);
                impl_->training.store(session);
                return false;
            }
        } catch (...) {
            device->set_input_report_subscription(false);
            return false;
        }
        impl_->training_device = std::move(device);
        impl_->training.store(std::move(session));
        return true;
    } catch (...) { return false; }
}

void Runtime::stop_input_training() noexcept {
    if (!impl_) return;
    try {
        std::lock_guard lock(impl_->lifecycle_mutex);
        impl_->stop_training();
    } catch (...) {}
}

bool Runtime::load_input_training(const std::filesystem::path& directory) noexcept {
    if (!impl_) return false;
    try {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (auto prior = impl_->training.load()) {
            const auto view = prior->snapshot();
            if (view && (input_training::is_busy(view->status) ||
                         view->status == input_training::Status::STOP_TIMEOUT)) return false;
        }
        impl_->stop_training();
        auto session = std::make_shared<input_training::Session>();
        const bool loaded = session->load(directory);
        impl_->training.store(std::move(session));
        return loaded;
    } catch (...) { return false; }
}

bool Runtime::set_preview_enabled(bool enabled) noexcept {
    if (!impl_) return false;
    if (enabled && impl_->gpu_interop_enabled()) {
        return false;
    }
    const bool succeeded = impl_->preview_channel.set_enabled(enabled);
    if (!succeeded) return false;
    try {
        const auto stats = impl_->preview_channel.stats();
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        impl_->current_snapshot.preview_enabled = stats.enabled;
        impl_->current_snapshot.preview_sampled_frames = stats.sampled_frames;
        impl_->current_snapshot.preview_dropped_frames = stats.dropped_frames;
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<const RuntimePreviewFrame>
Runtime::preview_frame() const noexcept {
    if (!impl_) return nullptr;
    return impl_->preview_channel.latest();
}

bool Runtime::drain_pipeline_samples(
        std::vector<RuntimePipelineSample>& samples) noexcept {
    if (!impl_) return false;
    return impl_->debug_samples.drain(samples);
}

void Runtime::set_diagnostics_enabled(bool enabled) noexcept {
    if (!impl_) return;
    {
        std::lock_guard lock(impl_->snapshot_mutex);
        impl_->diagnostics_enabled = enabled;
    }
    if (!enabled) if (auto archive = impl_->recoil_archive.load()) archive->request_stop();
    if (auto worker = impl_->auto_stop_worker.load()) worker->set_diagnostics_enabled(enabled);
}

bool Runtime::set_recoil_archive(std::optional<RecoilArchiveConfig> config) noexcept {
    if (!impl_) return false;
    try {
        std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
        if (auto previous = impl_->recoil_archive.exchange({})) {
            previous->stop();
            std::lock_guard lock(impl_->snapshot_mutex);
            impl_->current_snapshot.recoil_archive = previous->snapshot();
        }
        if (!config) return true;
        const auto worker = impl_->recoil_worker.load();
        if (!worker) return true;
        config->recoil = impl_->config.recoil;
        config->after_sequence = worker->read_execution_events(0, 0).latest_sequence;
        auto archive = std::make_shared<RecoilBatchArchive>();
        impl_->recoil_archive.store(archive);
        const bool started = archive->start(*config, [worker](std::uint64_t after, std::size_t maximum) {
            return worker->read_execution_events(after, maximum);
        });
        if (!started) LOG_WARN("runtime", "压枪归档不可用，控制继续: {}", archive->snapshot().error);
        return started;
    } catch (...) { return false; }
}

RecoilExecutionLog Runtime::recoil_execution_log() const {
    if (!impl_) return {};
    if (auto worker = impl_->recoil_worker.load()) return worker->execution_log();
    std::lock_guard lock(impl_->snapshot_mutex);
    return impl_->current_snapshot.recoil_execution_log;
}

TriggerExecutionLog Runtime::trigger_execution_log(std::uint64_t after_sequence) const {
    if (!impl_) return {};
    if (auto worker = impl_->trigger_worker.load()) return worker->execution_log(after_sequence);
    std::lock_guard lock(impl_->snapshot_mutex);
    auto result = impl_->current_snapshot.trigger_execution_log;
    std::erase_if(result.events, [after_sequence](const auto& event) { return event.sequence <= after_sequence; });
    result.first_sequence = result.events.empty() ? 0 : result.events.front().sequence;
    result.last_sequence = result.events.empty() ? 0 : result.events.back().sequence;
    return result;
}

AutoStopExecutionLog Runtime::auto_stop_execution_log(std::uint64_t after_sequence) const {
    if (!impl_) return {};
    if (auto worker = impl_->auto_stop_worker.load()) return worker->execution_log(after_sequence);
    std::lock_guard lock(impl_->snapshot_mutex);
    auto result = impl_->current_snapshot.auto_stop_execution_log;
    std::erase_if(result.events, [after_sequence](const auto& event) { return event.sequence <= after_sequence; });
    return result;
}

OutputArbiterSnapshot Runtime::output_arbitration() const {
    if (!impl_) return {};
    // 冷路径与启停串行，避免读取正在重置的仲裁器；不在逐帧UI调用。
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->output_arbiter) return impl_->output_arbiter->snapshot();
    std::lock_guard lock(impl_->snapshot_mutex);
    return impl_->current_snapshot.output_arbitration;
}
