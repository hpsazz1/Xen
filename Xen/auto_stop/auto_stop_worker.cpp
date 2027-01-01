#include "auto_stop/auto_stop_worker_internal.h"

using namespace auto_stop_worker::detail;

void AutoStopWorker::Impl::append_execution_locked(AutoStopExecutionEvent event) noexcept {
    event.sequence = ++execution_sequence;
    event.generation = execution_generation.load(std::memory_order_relaxed);
    if (event.observed_at_ns == 0) event.observed_at_ns = now_ns();
    (*execution_page)[(event.sequence - 1) % kAutoStopExecutionCapacity] = event;
}

void AutoStopWorker::Impl::record(AutoStopExecutionEvent event) noexcept {
    if (!diagnostics_enabled.load(std::memory_order_acquire)) return;
    std::lock_guard lock(execution_mutex);
    if (diagnostics_enabled.load(std::memory_order_relaxed)) append_execution_locked(event);
}

void AutoStopWorker::Impl::execution_context_locked(AutoStopExecutionEvent& event) const noexcept {
    event.request_id = state.request_id;
    event.status = state.status; event.block_reason = state.block_reason;
    event.cleanup_unknown = state.cleanup_unknown; event.completion_ready_ns = state.completion_ready_ns;
    event.target = target_evidence;
    event.source_session_id = previous_source.session_id;
    event.source_sequence = previous_source.sequence;
    event.source_safety_epoch = previous_source.control_safety_epoch;
}

void AutoStopWorker::Impl::publish(AutoStopStatus status) {
    std::lock_guard<std::mutex> lock(mutex);
    state.status = status;
}

bool AutoStopWorker::Impl::release_key_held(const InputSnapshot& input) const noexcept {
    for (const int key : config.release_virtual_keys)
        if (key > 0 && key < 256 && input.virtual_keys[key]) return true;
    return false;
}

bool AutoStopWorker::Impl::weapon_permission() noexcept {
    AutoStopWeaponContext incoming;
    try { if (weapon_context) incoming = weapon_context(); }
    catch (...) { incoming.required = true; }
    if (incoming.required && incoming.canonical_id.empty()) incoming.valid = false;
    std::lock_guard<std::mutex> lock(mutex);
    const auto previous = state.weapon_context;
    // 并发读取可能晚归，拒绝明显倒退的代际快照覆盖已提交的新状态。
    if (weapon_context_seen && incoming.required && previous.required) {
        const bool trust_regressed = incoming.trust_generation != 0 && previous.trust_generation != 0 &&
            incoming.trust_generation < previous.trust_generation;
        const bool gen_regressed = incoming.trust_generation == previous.trust_generation &&
            incoming.generation != 0 && previous.generation != 0 &&
            incoming.generation < previous.generation;
        if (trust_regressed || gen_regressed) {
            return !previous.required || previous.valid;
        }
    }
    const bool changed = weapon_context_seen && (previous.required || incoming.required) &&
        (previous.required != incoming.required || previous.valid != incoming.valid ||
            previous.generation != incoming.generation || previous.canonical_id != incoming.canonical_id ||
            previous.trust_generation != incoming.trust_generation || previous.session_trusted != incoming.session_trusted ||
            previous.stop_required != incoming.stop_required);
    const bool trusted = previous.required && incoming.required && previous.session_trusted &&
        incoming.session_trusted && incoming.trust_generation != 0 &&
        previous.trust_generation == incoming.trust_generation;
    if (changed) {
        const auto generation = cancel_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        normal_weapon_generation = trusted ? generation : 0;
        estimated_id = 0; pending_id = 0;
        trigger_idle = false; ++trigger_idle_generation;
        target_until = {}; tracking_target_until = {}; target_lost_since = {};
    }
    if ((changed && !trusted) || (incoming.required && !incoming.valid && !incoming.session_trusted))
        state.recovery_pending = true;
    state.weapon_context = incoming;
    weapon_context_seen = true;
    return !incoming.required || incoming.valid;
}

bool AutoStopWorker::Impl::permission(const InputSnapshot& input) noexcept {
    try {
        if (!weapon_permission()) return false;
        { std::lock_guard<std::mutex> lock(mutex); if (state.recovery_pending) return false; }
        return allowed && allowed() && !arbiter->faulted_.load(std::memory_order_acquire) &&
            input.state_valid && input.status == InputMonitorStatus::READY &&
            !release_key_held(input) &&
            !input.virtual_keys[0x23] && config.activation_virtual_key > 0 &&
            config.activation_virtual_key < 256 &&
            (input.virtual_keys[config.activation_virtual_key] || manual_fire_id.load() != 0) &&
            !movement_blocked() && !paused.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire);
    } catch (...) { return false; }
}

bool AutoStopWorker::Impl::source_permission() noexcept {
    source_context::SourceContextSnapshot incoming;
    try { if (source_context) incoming = source_context(); } catch (...) {}
    std::lock_guard lock(mutex);
    // 读取可并发，旧读取不能覆盖已提交的新代际；撤销和完成资格属于同一owner。
    if (source_seen && incoming.control_safety_epoch < previous_source.control_safety_epoch) return false;
    const bool healthy = incoming.available && incoming.focused && incoming.session_id != 0;
    const bool changed = source_seen && (incoming.session_id != previous_source.session_id ||
        incoming.control_safety_epoch != previous_source.control_safety_epoch);
    if (changed || (state.source_focused && !healthy)) {
        cancel_generation.fetch_add(1, std::memory_order_acq_rel);
        pending_id = estimated_id = resume_id = 0;
        normal_weapon_generation = normal_target_generation = tracked_request_id = 0;
        target_until = {}; tracking_target_until = {}; target_lost_since = {};
        state.target_available = false;
        trigger_idle = false; ++trigger_idle_generation;
    }
    if (changed || !healthy) state.recovery_pending = true;
    previous_source = incoming;
    source_seen = true;
    state.source_focused = healthy;
    return healthy && !changed;
}

bool AutoStopWorker::Impl::manual_permission(const InputSnapshot& input) noexcept {
    try {
        // 自动恢复只阻断目标循环；人工松键仍独立核验输入、来源与 GSI 持枪状态。
        if (!config.use_counterpulse_timing || !allocate_request || !source_permission() || !weapon_permission())
            return false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // 切刀/投掷物/死亡/切屏或 GSI 未就绪时禁止人工松键反向轻点；
            // 冲锋枪/霰弹枪/机枪跑打同样不做反向轻点。
            if ((state.weapon_context.required &&
                 (!state.weapon_context.valid || !state.weapon_context.session_trusted)) ||
                !state.weapon_context.stop_required) {
                return false;
            }
        }
        return allowed && allowed() && !arbiter->faulted_.load() &&
            input.state_valid && input.status == InputMonitorStatus::READY &&
            !release_key_held(input) && !input.virtual_keys[0x23] && !movement_blocked() && !paused.load() && !stopping.load();
    } catch (...) { return false; }
}

void AutoStopWorker::Impl::invalidate_tracking_locked(Clock::time_point now) noexcept {
    if (!allocate_request || tracked_request_id == 0 || tracked_request_id != state.request_id || tracking_target_until > now ||
        (state.status != AutoStopStatus::BRAKING && state.status != AutoStopStatus::ESTIMATED &&
         state.status != AutoStopStatus::MASKED) || submitted_generation != cancel_generation.load()) return;
    // 目标丢失的短窗口只由publish_tracking_target显式开启；期限自然过期和人工保持仍立即撤销。
    const bool automatic = manual_fire_id.load() == 0 && !state.recovery_pending;
    if (automatic && target_lost_since != Clock::time_point{} && now < target_lost_since + kTrackingTargetHold) return;
    const auto generation = cancel_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    normal_target_generation = automatic ? generation : 0;
    estimated_id = 0;
    target_lost_since = {};
    trigger_idle = false; ++trigger_idle_generation;
}

bool AutoStopWorker::Impl::session_permission(bool require_target) noexcept {
    try {
        const bool source_focused = source_permission();
        std::lock_guard<std::mutex> lock(mutex);
        const auto now = Clock::now();
        invalidate_tracking_locked(now);
        state.target_available = now < target_until;
        return source_focused && !state.recovery_pending &&
            now < tracking_target_until && (manual_fire_id.load() != 0 || !require_target || state.target_available);
    } catch (...) { return false; }
}

void AutoStopWorker::Impl::receipt(const KeyboardReceipt& result, std::int64_t started) {
    if (result.disposition != KeyboardDisposition::ACKNOWLEDGED ||
        (!result.datagram_sent && result.protocol_ack_received_at == Clock::time_point{})) return;
    std::lock_guard<std::mutex> lock(mutex);
    ++state.acknowledged_commands;
    state.max_ack_wait_ns = std::max(state.max_ack_wait_ns, now_ns() - started);
}

AutoStopWorker::AutoStopWorker(std::shared_ptr<IMouseController> mouse,
        std::shared_ptr<AutoStopOutputArbiter> arbiter, std::function<bool()> permission,
        std::function<std::uint64_t()> allocate_request, std::function<bool()> focused,
        std::function<AutoStopWeaponContext()> weapon_context)
    : AutoStopWorker(std::move(mouse), std::move(arbiter), std::move(permission), std::move(allocate_request),
        [focused = std::move(focused)] {
            const bool healthy = focused && focused();
            return source_context::SourceContextSnapshot{healthy, healthy, 1, 0, -1};
        }, std::move(weapon_context)) {}

AutoStopWorker::AutoStopWorker(std::shared_ptr<IMouseController> mouse,
        std::shared_ptr<AutoStopOutputArbiter> arbiter, std::function<bool()> permission,
        std::function<std::uint64_t()> allocate_request,
        std::function<source_context::SourceContextSnapshot()> source_context,
        std::function<AutoStopWeaponContext()> weapon_context)
    : impl_(std::make_unique<Impl>(std::move(mouse), std::move(arbiter), std::move(permission))) {
    impl_->allocate_request = std::move(allocate_request);
    impl_->source_context = std::move(source_context);
    impl_->weapon_context = std::move(weapon_context);
}

void AutoStopWorker::publish_target(std::chrono::steady_clock::time_point valid_until, AutoStopBlockReason reason,
    AutoStopTargetEvidence evidence) noexcept {
    if (!impl_) return;
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->movement_blocked()) return;
        impl_->target_until = valid_until;
        impl_->target_evidence = evidence;
        impl_->target_reason = valid_until == Clock::time_point{} ? reason : AutoStopBlockReason::NONE;
        impl_->wake.notify_all();
    } catch (...) {}
}

void AutoStopWorker::publish_tracking_target(Clock::time_point valid_until, AutoStopTargetEvidence evidence) noexcept {
    if (!impl_) return;
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto now = Clock::now();
        const bool had_tracking_target = impl_->tracking_target_until != Clock::time_point{};
        if (had_tracking_target && (impl_->tracking_target_until <= now || valid_until <= now)) {
            ++impl_->tracking_revision;
            impl_->stationary_up = {};
        }
        // 旧期限与新空检测都能撤销旧持有，新帧到达也必须先完成旧请求清理。
        impl_->invalidate_tracking_locked(now);
        if (impl_->movement_blocked()) return;
        impl_->tracking_target_until = valid_until;
        impl_->tracking_target_evidence = evidence;
        if (valid_until > now) impl_->target_lost_since = {};
        else if (had_tracking_target && impl_->target_lost_since == Clock::time_point{})
            impl_->target_lost_since = now;
        impl_->invalidate_tracking_locked(now);
        impl_->wake.notify_all();
    } catch (...) {}
}

AutoStopWorker::~AutoStopWorker() { stop(); }

bool AutoStopWorker::start(const AutoStopConfig& config, int command_timeout_ms) noexcept {
    if (!impl_) return false;
    bool starting_claimed = false;
    try {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        if (impl_->running || impl_->starting || impl_->thread.joinable() || impl_->fault) return false;
        impl_->config = config;
        if (config.experimental_hud_model && !config.use_counterpulse_timing) return false;
        impl_->state = {};
        impl_->trigger_idle = false;
        impl_->trigger_idle_cursor = {};
        ++impl_->trigger_idle_generation;
        impl_->weapon_context_seen = false;
        impl_->source_seen = false;
        impl_->previous_source = {};
        impl_->resume_id = 0;
        impl_->resume_corrected_cycle = false;
        impl_->manual_fire_id = 0;
        impl_->tracking_target_until = {};
        impl_->target_lost_since = {};
        impl_->normal_target_generation = 0;
        impl_->tracked_request_id = 0;
        impl_->movement_not_before = {};
        impl_->stationary_up = impl_->stationary_next = {};
        impl_->state.use_counterpulse_timing = config.use_counterpulse_timing;
        impl_->state.experimental_hud_model = config.experimental_hud_model;
        impl_->state.cycle_phase = AutoStopCyclePhase::NONE;
        impl_->state.cycle_last_overrun_ns = 0;
        if (config.use_counterpulse_timing) {
            if (config.counter_hold_ms < 1 || config.counter_hold_ms > 200 ||
                config.shot_after_release_ms < 0 || config.shot_after_release_ms > 200) return false;
            impl_->state.counter_hold_ms = config.counter_hold_ms;
            impl_->state.shot_after_release_ms = config.shot_after_release_ms;
        }
        if (config.corrected_cycle_timing) {
            if (!config.cycle_enabled || !config.use_counterpulse_timing ||
                !valid_auto_stop_cycle_timing(config.cycle_timing) ||
                (config.cycle_use_direction_a && !valid_auto_stop_cycle_timing(config.cycle_timing_a)) ||
                (config.cycle_use_direction_d && !valid_auto_stop_cycle_timing(config.cycle_timing_d)))
                return false;
        }
        impl_->state.independent_trigger_enabled = static_cast<bool>(impl_->allocate_request);
        impl_->state.focus_required = impl_->state.independent_trigger_enabled;
        if (!config.enabled) return true;
        if (!impl_->mouse || !impl_->arbiter || impl_->arbiter->faulted_.load() || !impl_->mouse->output_owner_exclusive() ||
            !impl_->mouse->supports_wasd_keyboard() || command_timeout_ms < 1 || command_timeout_ms > 1000) return false;
        // App共享owner可跨Runtime存活；新worker不能假定上个会话已清掉设备债务。
        impl_->state.telemetry_available = true;
        impl_->state.device_protocol_available = true;
        impl_->execution_generation.fetch_add(1, std::memory_order_relaxed);
        impl_->starting = true;
        starting_claimed = true;
        const auto cleanup_started = now_ns();
        AutoStopExecutionEvent startup_cleanup;
        if (impl_->diagnostics_enabled.load(std::memory_order_acquire)) {
            startup_cleanup.kind = AutoStopExecutionKind::BACKEND_BEGIN;
            startup_cleanup.backend_action = AutoStopBackendAction::CLEANUP; startup_cleanup.reason = "startup_cleanup";
            startup_cleanup.backend_call_id = impl_->backend_call_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
            startup_cleanup.call_started_ns = cleanup_started;
            impl_->execution_context_locked(startup_cleanup); impl_->record(startup_cleanup);
        }
        // I/O 与状态锁分离：同步 UDP 清理（最多 4 次 ACK）不在 impl_->mutex 内阻塞外部查询。
        lock.unlock();
        impl_->arbiter->set_cleanup_timeout_ms(command_timeout_ms + 20);
        const auto initial_cleanup = impl_->mouse->cleanup_wasd_keyboard();
        lock.lock();
        if (startup_cleanup.backend_call_id) {
            startup_cleanup.kind = AutoStopExecutionKind::BACKEND_RESULT;
            startup_cleanup.observed_at_ns = now_ns(); startup_cleanup.receipt = initial_cleanup.disposition;
            startup_cleanup.datagram_sent = initial_cleanup.datagram_sent;
            startup_cleanup.backend_completed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(initial_cleanup.backend_completed_at.time_since_epoch()).count();
            startup_cleanup.protocol_ack_received_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(initial_cleanup.protocol_ack_received_at.time_since_epoch()).count();
            impl_->record(startup_cleanup);
        }
        ++impl_->state.cleanup_attempts;
        if (initial_cleanup.disposition != KeyboardDisposition::ACKNOWLEDGED) {
            ++impl_->state.cleanup_failures;
            impl_->state.cleanup_unknown = true;
            impl_->state.status = AutoStopStatus::FAULT;
            impl_->fault = true;
            impl_->starting = false;
            impl_->arbiter->latch_output_fault();
            LOG_WARN("auto_stop", "共享设备的历史键盘债务清理未确认，拒绝启动新会话");
            AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::CLEANUP_UNKNOWN;
            event.reason = "startup_cleanup_unconfirmed"; impl_->execution_context_locked(event); impl_->record(event);
            return false;
        }
        if (initial_cleanup.datagram_sent || initial_cleanup.protocol_ack_received_at != Clock::time_point{}) {
            ++impl_->state.acknowledged_commands;
            impl_->state.max_ack_wait_ns = now_ns() - cleanup_started;
        }
        if (!impl_->mouse->set_wasd_event_subscription(true)) {
            impl_->starting = false;
            return false;
        }
        impl_->command_timeout_ms = command_timeout_ms;
        impl_->stopping.store(false);
        impl_->paused.store(false);
        impl_->state.status = config.activation_virtual_key == 0 ? AutoStopStatus::UNBOUND : AutoStopStatus::WAITING_INPUT;
        impl_->state.device_protocol_available = true;
        impl_->state.telemetry_available = true;
        impl_->starting = false;
        impl_->running = true;
        AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::WORKER_STARTED;
        impl_->execution_context_locked(event); impl_->record(event);
        Log::register_module("auto_stop", LogLevel::INFO);
        impl_->thread = std::thread([this]() { impl_->run(); });
        return true;
    } catch (...) {
        if (impl_->mouse) impl_->mouse->set_wasd_event_subscription(false);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (starting_claimed) impl_->starting = false;
        impl_->running = false;
        impl_->state.status = AutoStopStatus::FAULT;
        return false;
    }
}

void AutoStopWorker::notify_left_button_released() noexcept {
    if (!impl_) return;
    impl_->left_button_release_epoch.fetch_add(1, std::memory_order_release);
    impl_->wake.notify_all();
}

void AutoStopWorker::stop() noexcept {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
    impl_->wake.notify_all();
    try { if (impl_->thread.joinable()) impl_->thread.join(); } catch (...) {}
}

bool AutoStopWorker::request(std::uint64_t id) noexcept {
    if (!impl_ || id == 0) return false;
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running || impl_->fault || impl_->movement_blocked() || impl_->paused.load() || impl_->stopping.load() ||
            impl_->pending_id || id <= impl_->last_request_id || impl_->state.status != AutoStopStatus::READY) {
            AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::REQUEST_REJECTED;
            event.reason = "request_not_available"; impl_->execution_context_locked(event); event.request_id = id;
            impl_->record(event); return false;
        }
        impl_->last_request_id = id;
        impl_->pending_id = id;
        impl_->submitted_at = Clock::now();
        impl_->submitted_generation = impl_->cancel_generation.load();
        impl_->state.request_id = id;
        ++impl_->state.requests;
        impl_->state.status = AutoStopStatus::BRAKING;
        impl_->wake.notify_all();
        return true;
    } catch (...) { return false; }
}

bool AutoStopWorker::retain_for_manual_fire(std::uint64_t request_id) noexcept {
    if (!impl_ || request_id == 0) return false;
    try {
        InputSnapshot input;
        if (!impl_->mouse->poll_input(input) || !input.state_valid || input.status != InputMonitorStatus::READY ||
            !input.virtual_keys[1] || input.virtual_keys[0x23] || impl_->release_key_held(input)) return false;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running || !impl_->allocate_request || impl_->fault || impl_->state.cleanup_unknown ||
            impl_->movement_blocked() || impl_->paused.load() || impl_->stopping.load() || impl_->arbiter->faulted_.load() ||
            impl_->state.recovery_pending || !impl_->state.source_focused ||
            impl_->state.status != AutoStopStatus::ESTIMATED || impl_->estimated_id != request_id ||
            impl_->estimated_generation != impl_->cancel_generation.load() ||
            Clock::now() >= impl_->tracking_target_until ||
            (impl_->state.weapon_context.required && !impl_->state.weapon_context.valid)) return false;
        impl_->manual_fire_id = request_id;
        AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::MANUAL_FIRE_RETAINED;
        impl_->execution_context_locked(event); event.left_button_held = input.virtual_keys[1];
        event.input_valid = input.state_valid; event.input_status = input.status; event.monitor_sequence = input.sequence;
        event.physical_wasd_mask = held_wasd(input); impl_->record(event);
        impl_->resume_id = 0;
        impl_->wake.notify_all();
        return true;
    } catch (...) { return false; }
}

bool AutoStopWorker::resume_movement(std::uint64_t request_id, Clock::time_point not_before) noexcept {
    if (!impl_ || request_id == 0) return false;
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto now = Clock::now();
        if (!impl_->running || impl_->manual_fire_id.load() != 0 || !impl_->config.cycle_enabled || !impl_->allocate_request || impl_->fault ||
            impl_->movement_blocked() || impl_->paused.load() || impl_->stopping.load() || impl_->state.cleanup_unknown ||
            impl_->state.recovery_pending || impl_->state.status != AutoStopStatus::ESTIMATED ||
            impl_->estimated_id != request_id || impl_->resume_id != 0 ||
            impl_->estimated_generation != impl_->cancel_generation.load() ||
            not_before > now + std::chrono::seconds(10)) return false;
        impl_->resume_id = request_id;
        impl_->resume_generation = impl_->estimated_generation;
        impl_->resume_not_before = not_before;
        impl_->resume_corrected_cycle = false;
        AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::RESUME_REQUESTED;
        impl_->execution_context_locked(event); impl_->record(event);
        impl_->wake.notify_all();
        return true;
    } catch (...) { return false; }
}

void AutoStopWorker::note_stationary_up(Clock::time_point completed, Clock::time_point next_down,
        std::string_view weapon_id, std::uint64_t trust_generation) noexcept {
    if (!impl_ || weapon_id.empty() || !trust_generation) return;
    try {
        std::lock_guard lock(impl_->mutex);
        const auto now = Clock::now();
        const auto& w = impl_->state.weapon_context;
        if (!impl_->running || !impl_->config.corrected_cycle_timing || !impl_->config.cycle_enabled ||
            !impl_->trigger_idle || !impl_->allocate_request || impl_->fault || impl_->state.cleanup_unknown ||
            impl_->state.recovery_pending || impl_->pending_id || impl_->estimated_id || impl_->resume_id ||
            impl_->paused.load() || impl_->stopping.load() || impl_->movement_blocked() ||
            !w.required || !w.valid || !w.session_trusted || !w.stop_required ||
            w.canonical_id != weapon_id || w.trust_generation != trust_generation ||
            impl_->tracking_target_until <= now || completed == Clock::time_point{} || completed > now || next_down <= now ||
            next_down > now + std::chrono::seconds(10)) return;
        impl_->stationary_up = completed; impl_->stationary_next = next_down;
        impl_->stationary_generation = impl_->cancel_generation.load();
        impl_->stationary_cursor = impl_->trigger_idle_cursor;
        impl_->wake.notify_all();
    } catch (...) {}
}

bool AutoStopWorker::resume_cycle_movement(std::uint64_t request_id,
        Clock::time_point next_shot_at) noexcept {
    if (!impl_ || request_id == 0) return false;
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto now = Clock::now();
        if (!impl_->running || impl_->manual_fire_id.load() != 0 || !impl_->config.cycle_enabled ||
            !impl_->config.corrected_cycle_timing || !impl_->allocate_request || impl_->fault ||
            impl_->movement_blocked() || impl_->paused.load() || impl_->stopping.load() ||
            impl_->state.cleanup_unknown || impl_->state.recovery_pending ||
            impl_->state.status != AutoStopStatus::ESTIMATED || impl_->estimated_id != request_id ||
            impl_->resume_id != 0 || impl_->estimated_generation != impl_->cancel_generation.load() ||
            next_shot_at <= now || next_shot_at > now + std::chrono::seconds(10)) return false;
        impl_->resume_id = request_id;
        impl_->resume_generation = impl_->estimated_generation;
        impl_->resume_not_before = next_shot_at;
        impl_->resume_corrected_cycle = true;
        AutoStopExecutionEvent event; event.kind = AutoStopExecutionKind::RESUME_REQUESTED;
        impl_->execution_context_locked(event); impl_->record(event);
        impl_->wake.notify_all();
        return true;
    } catch (...) { return false; }
}

void AutoStopWorker::cancel() noexcept {
    if (!impl_) return;
    impl_->cancel_generation.fetch_add(1, std::memory_order_acq_rel);
    impl_->wake.notify_all();
}

void AutoStopWorker::cancel(std::uint64_t request_id) noexcept {
    if (!impl_ || request_id == 0) return;
    try {
        impl_->weapon_permission();
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running || impl_->state.request_id != request_id) return;
        // 武器或目标已撤销该请求时，Trigger的对应UP清理不再升级成独立信任中断。
        if ((impl_->normal_weapon_generation != impl_->cancel_generation.load() &&
             impl_->normal_target_generation != impl_->cancel_generation.load()) ||
            impl_->submitted_generation == impl_->cancel_generation.load()) {
            const auto submitted = impl_->submitted_generation;
            const bool lost = impl_->tracked_request_id == request_id && impl_->estimated_id == request_id &&
                impl_->target_lost_since != Clock::time_point{} && impl_->tracking_target_until <= Clock::now() &&
                impl_->manual_fire_id.load() == 0 && !impl_->state.recovery_pending && !impl_->fault &&
                !impl_->state.cleanup_unknown && !impl_->movement_blocked() && !impl_->paused.load() &&
                !impl_->stopping.load() && !impl_->arbiter->faulted_.load();
            const auto previous = impl_->cancel_generation.fetch_add(1, std::memory_order_acq_rel);
            if (lost && previous == submitted) impl_->normal_target_generation = previous + 1;
            impl_->estimated_id = 0;
            impl_->target_until = {}; impl_->tracking_target_until = {}; impl_->target_lost_since = {};
            impl_->state.target_available = false;
        }
        impl_->wake.notify_all();
    } catch (...) {}
}

void AutoStopWorker::set_movement_suspended(bool suspended) noexcept {
    if (!impl_) return;
    try {
        std::lock_guard lock(impl_->mutex);
        if (impl_->movement_suspended.load() == suspended) return;
        if (suspended && !impl_->movement_transition.load()) impl_->movement_prior_recovery_pending = impl_->state.recovery_pending;
        impl_->movement_transition.store(true, std::memory_order_release);
        impl_->movement_suspended.store(suspended, std::memory_order_release);
        ++impl_->movement_generation;
        impl_->movement_ready = false;
        impl_->cancel_generation.fetch_add(1, std::memory_order_acq_rel);
        impl_->pending_id = impl_->estimated_id = impl_->resume_id = 0;
        impl_->target_until = {}; impl_->tracking_target_until = {}; impl_->target_lost_since = {};
        impl_->state.target_available = false;
        impl_->wake.notify_all();
    } catch (...) {}
}

bool AutoStopWorker::movement_suspension_ready() const noexcept {
    if (!impl_) return false;
    try {
        std::lock_guard lock(impl_->mutex);
        return impl_->running && !impl_->stopping.load() && impl_->movement_suspended.load() &&
            impl_->movement_ready && !impl_->fault && !impl_->state.cleanup_unknown && !impl_->arbiter->faulted_.load();
    } catch (...) { return false; }
}

void AutoStopWorker::set_paused(bool paused) noexcept {
    if (!impl_) return;
    impl_->paused.store(paused, std::memory_order_release);
    if (paused) impl_->cancel_generation.fetch_add(1, std::memory_order_acq_rel);
    impl_->wake.notify_all();
}

AutoStopSnapshot AutoStopWorker::snapshot() const noexcept {
    if (!impl_) return {};
    try {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto result = impl_->state;
        if (impl_->arbiter) result.aim_skips = impl_->arbiter->aim_skips();
        return result;
    } catch (...) { return {}; }
}

void AutoStopWorker::set_diagnostics_enabled(bool enabled) noexcept {
    if (!impl_) return;
    try {
        std::lock_guard lock(impl_->execution_mutex);
        if (impl_->diagnostics_enabled.load(std::memory_order_relaxed) == enabled) return;
        AutoStopExecutionEvent event;
        event.kind = enabled ? AutoStopExecutionKind::RECORDING_STARTED : AutoStopExecutionKind::RECORDING_STOPPED;
        if (enabled) impl_->execution_generation.fetch_add(1, std::memory_order_relaxed);
        // 边界和偏好在同一锁内发布；stop/start不清零已有序号或删除已保存证据。
        impl_->append_execution_locked(event);
        impl_->diagnostics_enabled.store(enabled, std::memory_order_release);
    } catch (...) {}
}

AutoStopExecutionLog AutoStopWorker::execution_log(std::uint64_t after_sequence) const {
    AutoStopExecutionLog result;
    if (!impl_) return result;
    std::lock_guard reader_lock(impl_->reader_mutex);
    if (!impl_->reader) impl_->reader = std::make_unique<Impl::ExecutionReader>();
    auto& reader = *impl_->reader;
    {
        std::lock_guard lock(impl_->execution_mutex);
        result.enabled = impl_->diagnostics_enabled.load(std::memory_order_relaxed);
        result.generation = impl_->execution_generation.load(std::memory_order_relaxed);
        result.last_sequence = impl_->execution_sequence;
        if (reader.copied != result.last_sequence) reader.staged.swap(impl_->execution_page);
    }
    const auto end = result.last_sequence;
    const auto first = end > kAutoStopExecutionCapacity ? end - kAutoStopExecutionCapacity : 0;
    result.first_sequence = end ? first + 1 : 0;
    result.dropped_count = first;
    for (auto offset = std::max(first, reader.copied); offset < end; ++offset) {
        const auto index = offset % kAutoStopExecutionCapacity;
        reader.history[index] = (*reader.staged)[index];
    }
    reader.copied = end;
    const auto begin = std::max(first, after_sequence);
    if (begin < end) result.events.reserve(static_cast<std::size_t>(end - begin));
    for (auto offset = begin; offset < end; ++offset)
        result.events.push_back(reader.history[offset % kAutoStopExecutionCapacity]);
    return result;
}

bool AutoStopWorker::idle_for_trigger(const InputSnapshot& input) const noexcept {
    if (!impl_ || !input.state_valid || input.status != InputMonitorStatus::READY || held_wasd(input) != 0 ||
        input.virtual_keys[0x23] || impl_->release_key_held(input)) return false;
    try {
        if (!impl_->weapon_permission()) return false;
        WasdEventCursor cursor;
        std::uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (!impl_->running || !impl_->trigger_idle || impl_->pending_id || impl_->fault ||
                impl_->state.status == AutoStopStatus::BRAKING || impl_->state.status == AutoStopStatus::ESTIMATED ||
                impl_->state.status == AutoStopStatus::MASKED || impl_->state.status == AutoStopStatus::FAULT ||
                impl_->state.cleanup_unknown || impl_->state.recovery_pending || impl_->movement_blocked() || impl_->paused.load() ||
                impl_->stopping.load()) return false;
            cursor = impl_->trigger_idle_cursor;
            generation = impl_->trigger_idle_generation;
        }
        const auto previous = cursor;
        WasdEventBatch tail;
        if (!impl_->mouse->read_wasd_events(cursor, tail) || !tail.subscribed || tail.gap ||
            cursor.epoch != previous.epoch || tail.count == tail.events.size()) return false;
        auto sequence = previous.sequence;
        for (std::size_t i = 0; i < tail.count; ++i) {
            const auto& event = tail.events[i];
            if (!event.state_valid || event.epoch != previous.epoch || event.held_mask != 0 ||
                event.sequence <= sequence || event.sequence - sequence != 1) return false;
            sequence = event.sequence;
        }
        if (cursor.sequence != sequence) return false;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->running && impl_->trigger_idle && impl_->trigger_idle_generation == generation &&
            !impl_->pending_id && !impl_->fault && !impl_->state.cleanup_unknown && !impl_->state.recovery_pending &&
            !impl_->movement_blocked() && !impl_->paused.load() && !impl_->stopping.load() &&
            impl_->state.status != AutoStopStatus::BRAKING && impl_->state.status != AutoStopStatus::ESTIMATED &&
            impl_->state.status != AutoStopStatus::MASKED && impl_->state.status != AutoStopStatus::FAULT;
    } catch (...) { return false; }
}

std::uint64_t AutoStopWorker::estimated_completion_id() const noexcept {
    if (!impl_) return 0;
    try {
        { std::lock_guard<std::mutex> lock(impl_->mutex); if (impl_->estimated_id == 0) return 0; }
        InputSnapshot input;
        if (!impl_->mouse->poll_input(input) || !impl_->permission(input) || !impl_->session_permission(false)) return 0;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->running && !impl_->fault && !impl_->state.cleanup_unknown &&
            impl_->state.status == AutoStopStatus::ESTIMATED && impl_->state.source_focused &&
            impl_->estimated_generation == impl_->cancel_generation.load() &&
            !impl_->movement_blocked() && !impl_->paused.load() && !impl_->stopping.load() &&
            ak47_threshold_speed_valid(impl_->state, input.sequence) ? impl_->estimated_id : 0;
    } catch (...) { return 0; }
}
