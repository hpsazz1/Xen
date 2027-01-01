#include "runtime/runtime_impl_internal.h"
#include "runtime/input_training_internal.h"
#include "model_workspace/loaded_model_schema.h"
#include "log/log.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

void Runtime::Impl::set_error(const std::string& error) noexcept {
    try {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        current_snapshot.last_error = error;
    } catch (...) {
    }
}

void Runtime::Impl::record_aim_rejection(
        runtime::detail::AimOutputSlot& slot, bool uses_source_time) {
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

void Runtime::Impl::set_state(RuntimeState state) noexcept {
    try {
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        current_snapshot.state = state;
    } catch (...) {
    }
}

void Runtime::Impl::fail_runtime(const std::string& error) noexcept {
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
        if (require_cpu_roi && (impl_->config.capture.roi_width != 320 ||
            impl_->config.capture.roi_height != 320)) {
            reason = "道具对齐需要当前Runtime的320×320图像"; return {};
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
                    if (latest->width != 320 || latest->height != 320)
                        return CaptureStatus::INVALID_CONFIG;
                    output = *latest;
                    if (latest->storage == CapturedFrameStorage::CPU_BGR) {
                        output.bgr = latest->bgr.clone();
                    } else if (value->capture && value->capture->readback_frame(*latest, output.bgr)) {
                        output.storage = CapturedFrameStorage::CPU_BGR;
                    } else {
                        return CaptureStatus::INVALID_CONFIG;
                    }
                    output.bgr_storage.reset();
                    last_sequence = latest->timing.sequence;
                    return CaptureStatus::FRAME;
                },
                [weak] {
                    const auto value = weak.lock();
                    if (!value) return source_context::SourceContextSnapshot{};
                    return source_context::disabled_focused_snapshot();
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
                std::unique_ptr<Detector> retired;
                std::uint64_t generation = 0;
                {
                    std::scoped_lock lock(
                        state->detector_mutex, state->snapshot_mutex);
                    if (state->stop_requested.load(
                            std::memory_order_acquire)) {
                        return;
                    }
                    state->config.detector = std::move(config);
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
        RuntimeSnapshot result;
        std::unordered_map<std::string, std::string> recoil_statuses;
        {
            std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
            result = impl_->current_snapshot;
            recoil_statuses = impl_->recoil_profile_statuses;
        }
        if (auto worker = impl_->movement_worker.load()) {
            result.movement = worker->snapshot();
            result.movement_available = true;
        }
        if (auto session = impl_->training.load()) result.training = session->snapshot();
        if (auto archive = impl_->recoil_archive.load()) result.recoil_archive = archive->snapshot();
        if (auto trigger = impl_->trigger_worker.load()) {
            result.trigger = trigger->snapshot(); result.trigger_telemetry_available = true;
        }
        result.source_context = source_context::disabled_focused_snapshot();
        // 当前GSI武器是只读显示上下文；停止态仍需提供给移动 HUD 和界面，
        // 不因此授予任何输出、队伍或停稳许可。
        result.weapon_snapshot = impl_->gsi_receiver->snapshot();
        if (auto recoil = impl_->recoil_worker.load()) {
            result.recoil = recoil->snapshot(); result.recoil_telemetry_available = true;
            const auto& weapon_id = result.weapon_snapshot.canonical_id;
            const auto found = recoil_statuses.find(weapon_id);
            result.recoil_profile_status = weapon_id.empty() ? "等待有效武器身份" :
                found == recoil_statuses.end() ? weapon_id + "：无匹配曲线" : found->second;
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

void Runtime::set_radar_teammate_in_front_cone_provider(std::function<bool()> provider) {
    if (!impl_) return;
    if (provider) {
        impl_->radar_teammate_in_front_cone_provider.store(
            std::make_shared<const std::function<bool()>>(std::move(provider)),
            std::memory_order_release);
    } else {
        impl_->radar_teammate_in_front_cone_provider.store({}, std::memory_order_release);
    }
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
