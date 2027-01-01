#include "runtime/runtime_impl_internal.h"
#include "runtime/weapon_context_internal.h"
#include "runtime/source_focus_internal.h"
#include "auto_stop/cycle_timing_catalog.h"
#include "recoil/recoil_store.h"
#include "recoil/human_recoil_profile_internal.h"
#include "weapon/weapon_timing.h"
#include "weapon/weapon_catalog.h"
#include "log/log.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

bool Runtime::Impl::validate_d3d11_interop_detector(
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

bool Runtime::Impl::gpu_interop_enabled() const noexcept {
    return config.capture.enable_d3d11_cuda_interop ||
           config.capture.enable_d3d11_directml_interop;
}

bool Runtime::Impl::initialize(
        const AppConfig& value,
        std::shared_ptr<IMouseController> input_device) {
    std::string validation_error;
    if (!validate_app_config(value, validation_error)) {
        set_error(validation_error);
        return false;
    }
    if (const auto error = runtime::detail::auto_stop_startup_error(value.auto_stop)) {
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
    AimConfig effective_aim = config.aim;
    if (std::fabs(effective_aim.recoil_human_slew_match_ratio - 1.0f) < 1e-4f) {
        const auto hp = recoil::detail::load_human_recoil_profile();
        if (hp.loaded) {
            effective_aim.recoil_human_slew_match_ratio = static_cast<float>(hp.slew_match_ratio);
        }
    }
    aim = std::make_unique<Aim>(effective_aim);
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
    if (config.auto_stop.enabled && config.auto_stop.cycle_enabled &&
        config.auto_stop.corrected_cycle_timing && !config.auto_stop_cycle_file.empty()) {
        auto_stop_cycle::Catalog catalog;
        std::string error;
        if (!auto_stop_cycle::load(std::filesystem::u8path(config.auto_stop_cycle_file), catalog, error)) {
            set_error("急停循环时序资料读取失败：" + error); return false;
        }
        LOG_INFO("runtime", "急停循环时序资料已加载：来源={}，版本=r{}，武器数={}",
            config.auto_stop_cycle_file, catalog.revision, catalog.profiles.size());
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
                runtime::detail::auto_stop_source_reader([] {
                    return source_context::disabled_focused_snapshot();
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
        LOG_INFO("auto_stop", "自动急停支持人工松方向键反向轻点，以及允许键与人物范围触发；共用键盘所有者");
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
        trigger_config.sniper_body_aim_height_ratio =
            std::clamp(config.aim.body_aim_height_ratio, 0.32f, 0.36f);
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
            [] { return true; },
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
                result.source_context_epoch = 0;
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
            }, [this] {
                if (auto stop = auto_stop_worker.load())
                    stop->notify_left_button_released();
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
                previous_epoch = std::uint64_t{0}, generation = std::uint64_t{1}]() mutable {
                RecoilInput input;
                const auto weapon = gsi_receiver->snapshot();
                if (weapon.canonical_id != previous_weapon || weapon.source_epoch != previous_epoch) {
                    previous_weapon = weapon.canonical_id; previous_epoch = weapon.source_epoch; ++generation;
                }
                input.device_epoch = 1; input.weapon_generation = generation;
                input.weapon_trust_generation = weapon.recoil_safety_epoch;
                input.source_context_epoch = 0;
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
                input.focused = true;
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

bool Runtime::Impl::configure_movement(const movement::Config& value) noexcept {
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
                !safety_gate.grenade_suspended() && safety_gate.output_armed() && !safety_gate.emergency_stopped() &&
                (!output_arbiter || !output_arbiter->output_faulted());
        }, [this](bool suspended) {
            if (auto counter_strafe = auto_stop_worker.load()) {
                counter_strafe->set_movement_suspended(suspended);
                return !suspended || counter_strafe->movement_suspension_ready();
            }
            return true;
        });
        worker->set_output_lease_acquirer([this](std::string& reason) -> movement::Worker::OutputLease {
            if (!config.mouse.allow_send_input || stop_requested.load() ||
                safety_gate.grenade_suspended() || !safety_gate.output_armed() ||
                safety_gate.emergency_stopped() ||
                (output_arbiter && output_arbiter->output_faulted())) {
                reason = "当前不允许输出";
                return {};
            }
            if (safety_gate.movement_suspended()) {
                reason = "身法输出租约已占用";
                return {};
            }
            // 先挂起 Aim/Trigger/AutoStop/Recoil，再短持并释放 barrier 以排空在途硬件事务，
            // 避免跨 200-850ms 身法执行期持有 arbiter mutex 造成死锁。
            safety_gate.set_movement_suspended(true);
            if (output_arbiter) {
                auto barrier = output_arbiter->try_enter_cleanup(std::chrono::milliseconds(120));
                if (!barrier.owns_lock()) {
                    safety_gate.set_movement_suspended(false);
                    reason = "输出通道忙";
                    return {};
                }
            }
            movement::Worker::OutputLease lease;
            lease.valid = [this] {
                return config.mouse.allow_send_input && !stop_requested.load() &&
                    !safety_gate.grenade_suspended() && safety_gate.output_armed() &&
                    !safety_gate.emergency_stopped() &&
                    (!output_arbiter || !output_arbiter->output_faulted());
            };
            lease.finish = [this](bool cleanup_known) {
                safety_gate.set_movement_suspended(false);
                if (!cleanup_known) {
                    safety_gate.emergency_stop();
                    if (output_arbiter) output_arbiter->latch_output_fault();
                }
            };
            return lease;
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

void Runtime::Impl::stop_training() noexcept {
    // 先冻结设备水位，再让后台排空；不发送任何软件按键或鼠标命令。
    if (training_device) training_device->set_input_report_subscription(false);
    if (auto session = training.load()) session->stop();
    training_device.reset();
}

bool Runtime::Impl::stop_grenade_outputs(std::string& reason) {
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
    while (output_arbiter) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        barrier = output_arbiter->try_enter_cleanup(
            std::clamp(remaining, std::chrono::milliseconds(1), std::chrono::milliseconds(100)));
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

bool Runtime::Impl::resume_grenade_outputs() {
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
        trigger_config.sniper_body_aim_height_ratio =
            std::clamp(config.aim.body_aim_height_ratio, 0.32f, 0.36f);
        ready = worker->start(trigger_config) && ready;
    }
    if (auto worker = recoil_worker.load()) ready = worker->start(config.recoil) && ready;
    if (auto worker = movement_worker.load()) ready = worker->start(config.movement) && ready;
    grenade_workers_stopped = false;
    aim_reset_requested.store(true);
    return ready;
}

bool Runtime::Impl::grenade_control_valid(std::uint64_t id, std::uint64_t epoch) const noexcept {
    try {
        if (grenade_active_id.load() != id || grenade_cancel_epoch.load() != epoch ||
            stop_requested.load() || safety_gate.emergency_stopped() || !safety_gate.input_healthy()) return false;
        std::lock_guard lock(snapshot_mutex);
        return current_snapshot.state == RuntimeState::RUNNING;
    } catch (...) { return false; }
}

void Runtime::Impl::finish_grenade_control(std::uint64_t id, std::uint64_t generation, bool cleanup_known) noexcept {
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

void Runtime::Impl::release_modules() noexcept {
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
