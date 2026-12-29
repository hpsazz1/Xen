#include "auto_stop/auto_stop_worker_internal.h"

using namespace auto_stop_worker::detail;

AutoStopWorker::Impl::RunContext::RunContext(Impl& owner)
    : self(owner),
      output(owner.arbiter->mutex_, std::defer_lock),
      controller(owner.config),
      calibrated(owner.config.experimental_hud_model && owner.config.calibrated_speed_shadow &&
          owner.config.use_counterpulse_timing && owner.config.ak47_stable_speed > 0),
      observed_left_release_epoch(owner.left_button_release_epoch.load(std::memory_order_acquire)) {}

AutoStopRunMode AutoStopWorker::Impl::RunContext::active_mode() const noexcept {
    if (manual_release) return AutoStopRunMode::MANUAL_RELEASE;
    if (cycle_phase != CyclePhase::NONE) return AutoStopRunMode::CORRECTED_CYCLE;
    if (mask_only) return AutoStopRunMode::MASK_ONLY;
    if (active_id != 0) return AutoStopRunMode::TARGET_ESTIMATED;
    return AutoStopRunMode::NONE;
}

void AutoStopWorker::Impl::RunContext::report_hud() {
    if (!self.config.experimental_hud_model) return;
    const auto model = controller.hud_telemetry();
    std::lock_guard lock(self.mutex);
    self.state.hud_velocity = model.velocity;
    self.state.hud_plan_ms = model.planned_ms;
    self.state.hud_seeded = model.seeded;
    self.state.ak47_target_speed = model.ak47_target_speed;
    self.state.ak47_threshold_used = model.ak47_threshold_used;
}

AutoStopExecutionEvent AutoStopWorker::Impl::RunContext::make_event(
    AutoStopExecutionKind kind, const char* reason) {
    AutoStopExecutionEvent event;
    if (!self.diagnostics_enabled.load(std::memory_order_acquire)) return event;
    event.kind = kind; event.reason = reason; event.observed_at_ns = now_ns();
    { std::lock_guard lock(self.mutex); self.execution_context_locked(event); }
    event.request_id = active_id;
    if (active_id) event.target = active_target_evidence;
    event.input_epoch = intent.epoch; event.input_sequence = intent.sequence;
    event.input_received_ns = intent.received_at_ns; event.monitor_sequence = input.sequence;
    event.physical_wasd_mask = held_wasd(input); event.event_wasd_mask = intent.held_mask;
    event.software_mask = software_mask; event.input_valid = input.state_valid;
    event.event_valid = intent.input_continuous; event.input_continuous = intent.input_continuous;
    event.history_valid = intent.history_valid; event.input_status = input.status;
    event.left_button_held = input.virtual_keys[1]; event.end_held = input.virtual_keys[0x23];
    event.activation_held = self.config.activation_virtual_key > 0 && self.config.activation_virtual_key < 256 &&
        input.virtual_keys[self.config.activation_virtual_key];
    event.release_held = self.release_key_held(input);
    event.independent = independent; event.manual_release = manual_release;
    return event;
}

void AutoStopWorker::Impl::RunContext::emit(AutoStopExecutionKind kind, const char* reason) {
    if (self.diagnostics_enabled.load(std::memory_order_acquire)) self.record(make_event(kind, reason));
}

AutoStopExecutionEvent AutoStopWorker::Impl::RunContext::backend_begin(
    AutoStopBackendAction action, std::uint8_t command_mask,
    std::uint64_t command_id, std::int64_t started) {
    auto event = make_event(AutoStopExecutionKind::BACKEND_BEGIN);
    if (!self.diagnostics_enabled.load(std::memory_order_acquire)) return event;
    event.backend_action = action; event.command_mask = command_mask; event.command_id = command_id;
    event.backend_call_id = self.backend_call_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    event.call_started_ns = started;
    self.record(event);
    return event;
}

void AutoStopWorker::Impl::RunContext::backend_result(
    AutoStopExecutionEvent event, const KeyboardReceipt& result) {
    if (!event.backend_call_id) return;
    event.kind = AutoStopExecutionKind::BACKEND_RESULT; event.observed_at_ns = now_ns();
    event.receipt = result.disposition; event.datagram_sent = result.datagram_sent;
    event.backend_completed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(result.backend_completed_at.time_since_epoch()).count();
    event.protocol_ack_received_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(result.protocol_ack_received_at.time_since_epoch()).count();
    self.record(event);
}

void AutoStopWorker::Impl::RunContext::trace_input() {
    if (!self.diagnostics_enabled.load(std::memory_order_acquire)) return;
    auto event = make_event(AutoStopExecutionKind::INPUT_CHANGED, "monitor_snapshot");
    const auto generation = self.execution_generation.load(std::memory_order_relaxed);
    if (observed_input_generation != generation ||
        event.physical_wasd_mask != previous_input.physical_wasd_mask || event.input_valid != previous_input.input_valid ||
        event.input_status != previous_input.input_status || event.left_button_held != previous_input.left_button_held ||
        event.activation_held != previous_input.activation_held || event.release_held != previous_input.release_held ||
        event.end_held != previous_input.end_held) {
        self.record(event); previous_input = event; observed_input_generation = generation;
    }
}

void AutoStopWorker::Impl::RunContext::trace_wasd(const WasdEvent& input_event) {
    if (!self.diagnostics_enabled.load(std::memory_order_acquire)) return;
    const auto generation = self.execution_generation.load(std::memory_order_relaxed);
    if (observed_wasd_generation == generation && input_event.epoch == previous_wasd.input_epoch &&
        input_event.sequence <= previous_wasd.input_sequence) return;
    const bool gap = observed_wasd_generation == generation && input_event.epoch == previous_wasd.input_epoch &&
        input_event.sequence != previous_wasd.input_sequence + 1;
    if (observed_wasd_generation != generation || gap || input_event.held_mask != previous_wasd.event_wasd_mask ||
        input_event.state_valid != previous_wasd.event_valid || input_event.epoch != previous_wasd.input_epoch) {
        auto event = make_event(gap ? AutoStopExecutionKind::INPUT_GAP : AutoStopExecutionKind::INPUT_CHANGED, "wasd_event");
        event.input_epoch = input_event.epoch; event.input_sequence = input_event.sequence;
        event.input_received_ns = input_event.received_at_steady_ns;
        event.event_wasd_mask = input_event.held_mask; event.event_valid = input_event.state_valid;
        self.record(event); previous_wasd = event;
    }
    previous_wasd.input_epoch = input_event.epoch; previous_wasd.input_sequence = input_event.sequence;
    observed_wasd_generation = generation;
}

void AutoStopWorker::Impl::RunContext::report_block() {
    AutoStopSnapshot current;
    { std::lock_guard<std::mutex> lock(self.mutex); current = self.state; }
    if (self.diagnostics_enabled.load(std::memory_order_acquire)) {
        const auto generation = self.execution_generation.load(std::memory_order_relaxed);
        if (reported_block_generation != generation || reported_block_reason != current.block_reason || reported_status != current.status) {
            emit(AutoStopExecutionKind::BLOCK_CHANGED);
            reported_block_generation = generation; reported_block_reason = current.block_reason; reported_status = current.status;
        }
    }
    const auto now = Clock::now();
    if ((!have_block_log || current.block_reason != logged_reason) &&
        (!have_block_log || now - last_block_log >= std::chrono::milliseconds(500))) {
        if (current.block_reason == AutoStopBlockReason::WEAPON_CONTEXT) {
            LOG_DEBUG("auto_stop", "状态={}，阻断={}，请求={}", AutoStopStatusName(current.status),
                AutoStopBlockReasonName(current.block_reason), current.request_id);
        } else {
            LOG_INFO("auto_stop", "状态={}，阻断={}，请求={}", AutoStopStatusName(current.status),
                AutoStopBlockReasonName(current.block_reason), current.request_id);
        }
        logged_reason = current.block_reason; last_block_log = now; have_block_log = true;
    }
}

void AutoStopWorker::Impl::RunContext::release_reservation() {
    if (output.owns_lock()) output.unlock();
    self.arbiter->set_auxiliary_pending(false);
}

void AutoStopWorker::Impl::RunContext::mark_estimated() {
    if (estimated) return;
    report_hud();
    estimated = true;
    estimated_at = Clock::now();
    estimated_outside_since = {};
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.estimated_id = independent ? active_id : 0;
        self.estimated_generation = active_generation;
        ++self.state.completed; self.state.status = AutoStopStatus::ESTIMATED;
    }
    LOG_INFO("auto_stop", "请求{}反向释放及配置等待已完成，仅为估计资格", active_id);
    emit(AutoStopExecutionKind::ESTIMATED, "model_completion_only");
    release_reservation();
}

bool AutoStopWorker::Impl::RunContext::reserve() {
    if (output.owns_lock()) return true;
    self.arbiter->set_auxiliary_pending(true);
    const auto started = now_ns();
    const bool acquired = output.try_lock_until(Clock::now() + std::chrono::milliseconds(self.command_timeout_ms + 5));
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        ++self.state.arbiter_wait_samples;
        self.state.max_arbiter_wait_ns = std::max(self.state.max_arbiter_wait_ns, now_ns() - started);
    }
    if (!acquired) self.arbiter->set_auxiliary_pending(false);
    return acquired;
}

bool AutoStopWorker::Impl::RunContext::clean() {
    bool success = true;
    const bool had_debt = debt;
    if (debt) {
        success = reserve();
        if (success) {
            const auto started = now_ns();
            const auto trace = backend_begin(AutoStopBackendAction::CLEANUP, 0, 0, started);
            const auto result = self.mouse->cleanup_wasd_keyboard();
            backend_result(trace, result);
            self.receipt(result, started);
            success = result.disposition == KeyboardDisposition::ACKNOWLEDGED;
            std::lock_guard<std::mutex> lock(self.mutex);
            ++self.state.cleanup_attempts;
            if (!success) ++self.state.cleanup_failures;
        }
        if (success) {
            debt = false; software_mask = 0;
            std::lock_guard<std::mutex> lock(self.mutex);
            self.state.cleanup_unknown = false;
        }
    }
    if (!success) self.arbiter->latch_output_fault();
    release_reservation();
    if (!success) {
        LOG_WARN("auto_stop", "请求{}清理未确认，保留FAULT并阻止Aim发送", active_id);
        std::lock_guard<std::mutex> lock(self.mutex);
        self.fault = true;
        self.state.cleanup_unknown = true;
        self.state.status = AutoStopStatus::FAULT;
    }
    emit(success ? AutoStopExecutionKind::MOVEMENT_RETURNED : AutoStopExecutionKind::CLEANUP_UNKNOWN,
        success ? (had_debt ? "keyboard_cleanup_acknowledged" : "no_keyboard_debt") : "keyboard_cleanup_unconfirmed");
    return success;
}

bool AutoStopWorker::Impl::RunContext::normal_cancellation(bool target_only) {
    bool normal_change = false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        normal_change = active_id && independent && self.manual_fire_id.load() == 0 &&
            active_generation != self.cancel_generation.load() &&
            (self.normal_target_generation == self.cancel_generation.load() ||
             (!target_only && self.normal_weapon_generation == self.cancel_generation.load() &&
              self.state.weapon_context.session_trusted)) &&
            !self.state.recovery_pending && !self.fault;
    }
    InputSnapshot fresh;
    return normal_change && self.mouse->poll_input(fresh) && fresh.state_valid && fresh.status == InputMonitorStatus::READY &&
        intent.input_continuous && intent.epoch == active_input_epoch && held_wasd(fresh) == intent.held_mask &&
        !fresh.virtual_keys[0x23] && !self.release_key_held(fresh) && self.allowed && self.allowed() && self.source_permission() &&
        !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !self.arbiter->faulted_.load();
}

bool AutoStopWorker::Impl::RunContext::tracking_loss_hold(Clock::time_point check_now) {
    std::lock_guard<std::mutex> lock(self.mutex);
    return self.target_lost_since != Clock::time_point{} &&
        check_now < self.target_lost_since + kTrackingTargetHold &&
        self.manual_fire_id.load() == 0 && !self.state.recovery_pending && !self.fault;
}

void AutoStopWorker::Impl::RunContext::clear_cycle_state() {
    cycle_phase = CyclePhase::NONE;
    cycle_phase_request_id = 0;
    cycle_deadline = {};
    cycle_next_shot = {};
    cycle_profile = {};
    cycle_dir_mask = 0;
    cycle_from_resume = false;
    std::lock_guard<std::mutex> lock(self.mutex);
    self.state.cycle_phase = AutoStopCyclePhase::NONE;
    self.state.cycle_move_ms = self.state.cycle_counter_ms = self.state.cycle_wait_ms = self.state.recovery_wait_ms = 0;
    self.state.cycle_moving = false;
}

bool AutoStopWorker::Impl::RunContext::cancel_active(
    bool force_fault, const char* reason, bool normal_activation_release,
    bool cycle_resume, bool manual_finished, bool ordinary_transition,
    bool direction_transition, bool rescue_input) {
    // 定时制动归还期间也可能正常改向；逐条验证新输入并重建计划，不继承旧完成资格。
    direction_transition = direction_transition || (cycle_resume && self.config.use_counterpulse_timing && !force_fault);
    ordinary_transition = ordinary_transition || direction_transition;
    clear_cycle_state();
    const bool session_transition = !force_fault && normal_cancellation();
    if (!force_fault && !self.stopping.load() && independent && self.manual_fire_id.load() == 0 &&
        self.mouse->left_button_cleanup_required()) {
        // 松许可/End同样先撤销估计资格，等待Trigger确认UP；未知UP仍由共享故障处理。
        // 等待时不占仲裁器，否则会阻止负责UP的worker完成清理。
        { std::lock_guard<std::mutex> lock(self.mutex); self.estimated_id = 0; }
        observed_left_release_epoch = self.left_button_release_epoch.load(std::memory_order_acquire);
        report_hud();
        release_reservation();
        return false;
    }
    if (session_transition) {
        ordinary_transition = true; cycle_resume = false;
        // 发送前复核也可发现正常武器变化；不能遗留已撤销请求的连续持键锁存。
        target_consumed = false;
    }
    // 点射归还等待ACK时仍保留目标代际，避免中途丢失目标被误算成恢复失败。
    const bool track_cleanup = (cycle_resume || direction_transition) && independent && self.manual_fire_id.load() == 0 && !force_fault;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.estimated_id = 0; self.manual_fire_id = 0;
        if (!track_cleanup) self.tracked_request_id = 0;
    }
    AutoStopBlockReason block_reason;
    { std::lock_guard<std::mutex> lock(self.mutex); block_reason = self.state.block_reason; }
    LOG_INFO("auto_stop", "取消请求{}，原因={}，阻断={}", active_id, reason,
        AutoStopBlockReasonName(block_reason));
    emit(AutoStopExecutionKind::CANCELED, reason);
    // 正常松键或点射完成后的循环归还才承接受控输出模型；原始物理历史不补零事件。
    const bool can_resume = (normal_activation_release || cycle_resume) && independent && estimated && software_mask == 0 &&
        !force_fault && intent.input_continuous && (self.config.use_counterpulse_timing || intent.history_valid) && !intent.conflicting && intent.held_mask == held_wasd(input);
    const auto before_cleanup_cursor = cursor;
    if (active_id && !can_resume) controller.cancel(active_id, now_ns());
    const bool clean_ok = clean();
    const auto released_at = now_ns();
    bool resumed = false, rescue_continuous = false;
    if ((can_resume || ordinary_transition || rescue_input) && clean_ok) {
        InputSnapshot after_cleanup;
        WasdEventBatch after_events;
        auto after_cursor = cursor;
        bool continuous = self.mouse->poll_input(after_cleanup) && after_cleanup.state_valid &&
            after_cleanup.status == InputMonitorStatus::READY &&
            self.mouse->read_wasd_events(after_cursor, after_events) && after_events.subscribed && !after_events.gap &&
            after_cursor.epoch == before_cleanup_cursor.epoch &&
            (direction_transition || held_wasd(after_cleanup) == intent.held_mask);
        // 监听报告可重复同一键态；逐条验证连续性，不把新报告误当松键或改向。
        // 普通归还仅临时检查；换向重试在完整校验后推进真实游标，以最新方向建立新计划。
        auto checked_history = history;
        auto checked_sequence = before_cleanup_cursor.sequence;
        auto checked_intent = intent;
        for (std::size_t i = 0; continuous && i < after_events.count; ++i) {
            const auto& event = after_events.events[i];
            trace_wasd(event);
            continuous = event.state_valid && event.epoch == before_cleanup_cursor.epoch &&
                event.sequence > checked_sequence && event.sequence - checked_sequence == 1 &&
                (direction_transition || event.held_mask == intent.held_mask);
            if (!continuous) break;
            const auto checked = checked_history.observe(event.held_mask, event.epoch, event.sequence,
                event.received_at_steady_ns, event.state_valid);
            checked_intent = checked;
            continuous = checked.input_continuous && (direction_transition || ((self.config.use_counterpulse_timing || checked.history_valid) && !checked.conflicting));
            checked_sequence = event.sequence;
        }
        continuous = continuous && after_cursor.sequence == checked_sequence;
        if (direction_transition) {
            continuous = continuous && held_wasd(after_cleanup) == checked_intent.held_mask;
            if (continuous) { history = checked_history; intent = checked_intent; cursor = after_cursor; input = after_cleanup; }
        }
        // 武器可能在清理ACK期间变化；先刷新，再统一判定普通过渡，不能在分流后才读取。
        const bool cleanup_permission = (cycle_resume || direction_transition) && self.permission(after_cleanup);
        const bool preserve_corrected_cycle = cycle_resume && self.config.corrected_cycle_timing &&
            !normal_cancellation() && tracking_loss_hold();
        const bool session_valid = (can_resume || ordinary_transition) &&
            (self.session_permission(false) || preserve_corrected_cycle);
        const bool known_transition = track_cleanup && !preserve_corrected_cycle &&
            (normal_cancellation() || tracking_loss_hold());
        if (known_transition) {
            ordinary_transition = true;
            cycle_resume = false;
        }
        if (rescue_input) {
            self.weapon_permission();
            // GSI或调用方撤销只影响输出准入；不能把健康物理事件流改写为断流。
            rescue_continuous = continuous && intent.input_continuous &&
                self.allowed && self.allowed() && self.source_permission() &&
                !after_cleanup.virtual_keys[0x23] && !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !self.arbiter->faulted_.load();
            if (rescue_continuous) {
                // 救援后自动核验仍待条件恢复；只保存真实物理流，不承接旧制动资格。
                history = checked_history; intent = checked_intent; cursor = after_cursor; input = after_cleanup;
                controller = detail::StopDriver(self.config);
                if (self.config.experimental_hud_model) controller.restart_after_cleanup(intent, released_at);
            }
        }
        if (ordinary_transition) {
            const bool direction_permitted = !direction_transition ||
                ((cleanup_permission && session_valid && active_generation == self.cancel_generation.load()) ||
                 (known_transition && after_cleanup.virtual_keys[self.config.activation_virtual_key] &&
                  !self.release_key_held(after_cleanup)));
            if (continuous && direction_permitted &&
                self.allowed && self.allowed() && self.source_permission() &&
                !after_cleanup.virtual_keys[0x23] && !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !self.arbiter->faulted_.load())
            {
                const auto zero_ack = direction_transition && mask_only && masked_hold &&
                    !known_transition && !session_transition ? masked_zero_ack_ns : 0;
                resumed = controller.restart_after_cleanup(intent, released_at, zero_ack);
                if (!resumed && direction_transition && !intent.history_valid) {
                    // 当前仍冲突时只保留连续输入，之后重新核验方向，不伪造运动历史。
                    controller = detail::StopDriver(self.config);
                    resumed = true;
                }
            }
            if (!resumed) {
                std::lock_guard<std::mutex> lock(self.mutex);
                self.state.recovery_pending = true;
            }
        } else if (continuous && (cycle_resume ? cleanup_permission : !after_cleanup.virtual_keys[self.config.activation_virtual_key]) &&
            !after_cleanup.virtual_keys[0x23] && !self.release_key_held(after_cleanup) && self.allowed && self.allowed() &&
            !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !self.arbiter->faulted_.load() &&
            active_generation == self.cancel_generation.load() && session_valid)
            resumed = self.config.use_counterpulse_timing ? controller.restart_after_cleanup(intent, released_at) :
                controller.resume_after_masked_hold(intent, released_at);
        if (!resumed && active_id) controller.cancel(active_id, now_ns());
    } else if (can_resume && active_id) controller.cancel(active_id, now_ns());
    const bool retain_release = clean_ok && !force_fault && intent.input_continuous && (self.config.use_counterpulse_timing || intent.history_valid) && !intent.conflicting &&
        intent.held_mask == 0 && input.state_valid && input.status == InputMonitorStatus::READY && held_wasd(input) == 0;
    // HUD松键路径由下方归还入口接纳清理期间连续报告，避免先按普通单事件校验使模型失效。
    if (retain_release && !resumed && !(self.config.experimental_hud_model && manual_release))
        controller.observe(intent, now_ns());
    if (resumed) LOG_INFO("auto_stop", "键盘归还已确认；保留连续输入以支持再次急停");
    // 正常归还不破坏真实事件连续性；无法承接模型时，下次仅屏蔽，不伪造运动历史。
    // 未由方向过渡消费的清理期间事件留给正式游标，下一轮先验证再准入。
    // 撤销输出许可不等于真实输入断流；保留事实历史供归还后的自动核验。
    // 清理期间的新事件仍须由正式游标逐条验证，不能凭健康快照恢复连续性。
    const bool retain_input = (clean_ok && !force_fault && intent.input_continuous) || rescue_continuous;
    if (manual_release && !ordinary_transition) {
        // 松键动作结束后仅用真实当前输入建立下一计划，不承接软件反向期间的运动估算。
        if (self.config.experimental_hud_model && clean_ok && !force_fault)
            controller.restart_after_cleanup(intent, released_at);
        else {
            controller = detail::StopDriver(self.config);
            if (intent.history_valid) controller.observe(intent, now_ns());
        }
    }
    report_hud();
    std::lock_guard<std::mutex> lock(self.mutex);
    if (active_id && !(cycle_resume && resumed) && !manual_finished) ++self.state.canceled;
    if (!manual_release && !ordinary_transition && ((cycle_resume && !resumed) || (self.config.cycle_enabled && !normal_activation_release && !cycle_resume)))
        self.state.recovery_pending = true;
    if (cycle_resume && resumed) ++self.state.cycle_count;
    self.state.cycle_moving = cycle_resume && resumed;
    if (self.fault || force_fault || !clean_ok) { self.fault = true; self.state.status = AutoStopStatus::FAULT; }
    else self.state.status = self.paused.load() ? AutoStopStatus::PAUSED : AutoStopStatus::CANCELED;
    active_id = 0;
    self.tracked_request_id = 0;
    self.target_lost_since = {};
    manual_release = false;
    release_armed_mask = 0;
    independent = false;
    independent_acquired = false;
    estimated = false;
    estimated_at = {};
    estimated_outside_since = {};
    mask_only = masked_hold = false;
    masked_zero_ack_ns = 0;
    if (!retain_release && !resumed && !retain_input) { history.reset(); intent = {}; }
    return resumed;
}

bool AutoStopWorker::Impl::RunContext::resolve_cycle_timing(
    std::uint8_t dir_mask, AutoStopCycleTiming& output_timing) noexcept {
    if (dir_mask != 2 && dir_mask != 8) return false;
    AutoStopWeaponContext current;
    { std::lock_guard<std::mutex> lock(self.mutex); current = self.state.weapon_context; }
    const bool use_a = dir_mask == 2;
    if (use_a && current.cycle_timing_a_valid && valid_auto_stop_cycle_timing(current.cycle_timing_a)) {
        output_timing = current.cycle_timing_a; return true;
    }
    if (!use_a && current.cycle_timing_d_valid && valid_auto_stop_cycle_timing(current.cycle_timing_d)) {
        output_timing = current.cycle_timing_d; return true;
    }
    if (use_a && self.config.cycle_use_direction_a && valid_auto_stop_cycle_timing(self.config.cycle_timing_a)) {
        output_timing = self.config.cycle_timing_a; return true;
    }
    if (!use_a && self.config.cycle_use_direction_d && valid_auto_stop_cycle_timing(self.config.cycle_timing_d)) {
        output_timing = self.config.cycle_timing_d; return true;
    }
    if (!valid_auto_stop_cycle_timing(self.config.cycle_timing)) return false;
    output_timing = self.config.cycle_timing;
    return true;
}

void AutoStopWorker::Impl::RunContext::install_masks() {
    // 独立锁存覆盖全部WASD，避免完成后换方向键绕过屏蔽。
    const std::uint8_t mask_to_install = independent ? 15 : original_mask;
    for (std::uint8_t key = 1; key <= 8; key <<= 1) if (mask_to_install & key) {
        if (!self.mouse->poll_input(input) || !self.permission(input) ||
            (independent && !self.session_permission(false)) || (!independent && !mask_only && held_wasd(input) != original_mask) ||
            active_generation != self.cancel_generation.load() || Clock::now() >= lease_end) {
            cancel_active(false, "permission_changed_before_mask");
            break;
        }
        const auto started = now_ns();
        const auto trace = backend_begin(AutoStopBackendAction::MASK, key, 0, started);
        const auto result = self.mouse->set_wasd_mask(key, true);
        backend_result(trace, result);
        debt |= result.datagram_sent;
        self.receipt(result, started);
        if (result.disposition != KeyboardDisposition::ACKNOWLEDGED) { cancel_active(true, "mask_not_acknowledged"); break; }
    }
    if (active_id && independent) {
        // 逐键安装不是原子事务；先复核安装窗口，不能把积压的改向/缺口
        // 当成接管后的健康输入。临时游标不消费正式事件。
        const auto acquired_at = now_ns();
        auto acquisition_cursor = cursor;
        WasdEventBatch acquisition_events;
        auto acquisition_history = history;
        bool acquisition_continuous = self.mouse->read_wasd_events(acquisition_cursor, acquisition_events) &&
            acquisition_events.subscribed && !acquisition_events.gap &&
            acquisition_cursor.epoch == active_input_epoch &&
            acquisition_events.count < acquisition_events.events.size();
        bool direction_changed = false;
        auto acquisition_intent = intent;
        for (std::size_t i = 0; acquisition_continuous && i < acquisition_events.count; ++i) {
            const auto& event = acquisition_events.events[i];
            trace_wasd(event);
            acquisition_intent = acquisition_history.observe(event.held_mask, event.epoch,
                event.sequence, event.received_at_steady_ns, event.state_valid);
            acquisition_continuous = event.state_valid && event.epoch == active_input_epoch &&
                acquisition_intent.input_continuous;
            direction_changed |= !mask_only && event.received_at_steady_ns <= acquired_at &&
                event.held_mask != original_mask;
        }
        if (!acquisition_continuous) cancel_active(false, "input_changed_during_acquisition");
        else if (direction_changed) {
            // 部分屏蔽期间真实换向只撤销旧方向计划，完整ACK归还后重新核验目标和输入。
            history = acquisition_history; intent = acquisition_intent; cursor = acquisition_cursor;
            const bool retry_allowed = self.mouse->poll_input(input) && self.permission(input) && self.session_permission(false) &&
                held_wasd(input) == intent.held_mask && active_generation == self.cancel_generation.load();
            if (retry_allowed) {
                cancel_active(false, "direction_changed_during_acquisition", false, false, false, false, true);
                { std::lock_guard<std::mutex> lock(self.mutex); self.target_until = {}; self.tracking_target_until = {}; self.target_lost_since = {}; }
                target_consumed = false;
            } else cancel_active(false, "permission_changed_during_acquisition");
        } else {
            independent_acquired = true;
            LOG_INFO("auto_stop", "请求{}全部WASD屏蔽已确认，模式={}", active_id,
                mask_only ? "仅零报告保持，运动模型不可用" : "有限制动后保持至松键");
        }
    }
}

bool AutoStopWorker::Impl::RunContext::send_cycle_mask(std::uint8_t mask, Clock::time_point& ack_time) {
    if (!reserve() || !self.mouse->poll_input(input) || !self.permission(input) || !self.session_permission(false) ||
        !intent.input_continuous || intent.conflicting || intent.held_mask != original_mask ||
        held_wasd(input) != original_mask || active_generation != self.cancel_generation.load() ||
        Clock::now() >= lease_end) {
        cancel_active(false, "cycle_permission_before_report");
        return false;
    }
    const auto started = now_ns();
    if ((software_mask & static_cast<std::uint8_t>(~mask)) != 0) {
        std::lock_guard<std::mutex> lock(self.mutex);
        ++self.state.release_commands;
    }
    const auto trace = backend_begin(AutoStopBackendAction::KEYBOARD, mask, 0, started);
    const auto result = self.mouse->set_wasd_keyboard(mask);
    debt |= result.datagram_sent;
    self.receipt(result, started);
    const auto returned = now_ns();
    backend_result(trace, result);
    ack_time = result.protocol_ack_received_at;
    const auto ack_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        ack_time.time_since_epoch()).count();
    if (result.disposition != KeyboardDisposition::ACKNOWLEDGED ||
        ack_time == Clock::time_point{} || ack_ns < started || ack_ns > returned) {
        cancel_active(true, "cycle_keyboard_not_acknowledged");
        return false;
    }
    software_mask = mask;
    if (mask == 0) {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.state.counter_release_ack_ns = ack_ns;
    }
    release_reservation();
    return true;
}

void AutoStopWorker::Impl::RunContext::update_shadow(std::int64_t now, bool current_input) {
    const bool input_ready = input.state_valid &&
        input.status == InputMonitorStatus::READY;
    const bool blocked = self.movement_blocked();
    HudSpeedShadowContext shadow_context;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        shadow_context.input_valid = input_ready &&
            self.state.source_focused && !self.state.recovery_pending &&
            !blocked && !self.paused.load(std::memory_order_acquire) &&
            !self.stopping.load(std::memory_order_acquire) &&
            !self.state.cleanup_unknown && self.state.status != AutoStopStatus::FAULT &&
            intent.history_valid;
        shadow_context.weapon_valid = self.state.weapon_context.required &&
            self.state.weapon_context.valid && self.state.weapon_context.session_trusted;
        if (calibrated) {
            shadow_context.weapon = self.state.weapon_context;
            shadow_context.direction_current = current_input && !input.virtual_keys[0x23] &&
                !self.release_key_held(input) && intent.input_continuous &&
                intent.epoch == cursor.epoch && intent.sequence == cursor.sequence &&
                intent.held_mask == held_wasd(input) && (!active_id || intent.held_mask == original_mask);
        }
        shadow_context.walking = input.virtual_keys[0x10];
        shadow_context.ducking = input.virtual_keys[0x11];
        shadow_context.jump = input.virtual_keys[0x20];
        if (shadow_context.weapon_valid) {
            shadow_context.max_player_speed =
                weapon::max_player_speed(self.state.weapon_context.canonical_id);
            shadow_context.accurate_speed =
                weapon::accurate_speed(self.state.weapon_context.canonical_id);
        }
    }
    controller.update_speed_shadow(shadow_context, now);
    const auto shadow = controller.speed_shadow_telemetry();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.state.speed_shadow_enabled = shadow.enabled;
    self.state.speed_shadow_model_valid = shadow.model_valid;
    self.state.speed_shadow_mode_stable = shadow.mode_stable;
    self.state.speed_shadow_would_allow = shadow.would_allow;
    self.state.speed_shadow_horizontal_speed = shadow.horizontal_speed;
    self.state.speed_shadow_accurate_speed = shadow.accurate_speed;
    self.state.speed_shadow_input_sequence = input.sequence;
}
