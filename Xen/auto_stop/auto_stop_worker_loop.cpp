#include "auto_stop/auto_stop_worker_internal.h"

using namespace auto_stop_worker::detail;

bool AutoStopWorker::Impl::RunContext::handle_movement_blocked() {
    if (!self.movement_blocked()) return false;
    if (calibrated) update_shadow(now_ns(), false);
    std::uint64_t generation;
    { std::lock_guard lock(self.mutex); generation = self.movement_generation; }
    if (active_id || debt) cancel_active(false, "movement_suspended");
    clear_cycle_state();
    release_reservation();
    WasdEventBatch discarded;
    const bool drained = self.mouse->read_wasd_events(cursor, discarded) && discarded.subscribed &&
        !discarded.gap && discarded.count < discarded.events.size();
    history.reset(); intent = {}; release_armed_mask = 0;
    controller = detail::StopDriver(self.config); target_consumed = false;
    report_hud();
    {
        std::unique_lock lock(self.mutex);
        self.pending_id = self.estimated_id = self.resume_id = 0;
        self.target_until = {}; self.tracking_target_until = {}; self.target_lost_since = {}; self.tracked_request_id = 0;
        self.state.target_available = false; self.state.cycle_moving = false;
        self.trigger_idle = false; ++self.trigger_idle_generation;
        const bool quiescent = !active_id && !debt && !self.fault && !self.state.cleanup_unknown &&
            !self.arbiter->faulted_.load() && !output.owns_lock();
        if (generation == self.movement_generation) {
            self.movement_ready = self.movement_suspended.load() && quiescent;
            if (!self.movement_suspended.load() && quiescent && drained) {
                self.movement_transition.store(false, std::memory_order_release);
                self.state.recovery_pending = self.movement_prior_recovery_pending;
                self.state.status = self.paused.load() ? AutoStopStatus::PAUSED : AutoStopStatus::CANCELED;
            }
        }
        self.wake.wait_for(lock, std::chrono::milliseconds(1));
    }
    return true;
}

bool AutoStopWorker::Impl::RunContext::handle_weapon_without_stop() {
    // 每轮先刷新武器类别，避免武器切换后的第一轮仍按旧类别建立制动。
    self.weapon_permission();
    bool stop_required = true;
    { std::lock_guard<std::mutex> lock(self.mutex); stop_required = self.state.weapon_context.stop_required; }
    if (stop_required) return false;
    if (active_id || debt) cancel_active(false, "weapon_without_stop");
    clear_cycle_state();
    release_reservation();
    target_consumed = false;
    // 跑打期间仍消费真实WASD事件：保持环形历史连续，切回步枪/手枪时可直接恢复急停。
    WasdEventBatch skipped_events;
    const bool skipped_ok = self.mouse->read_wasd_events(cursor, skipped_events) &&
        skipped_events.subscribed && !skipped_events.gap;
    if (!skipped_ok) {
        history.reset(); intent = {};
    } else {
        for (std::size_t i = 0; i < skipped_events.count; ++i) {
            const auto& event = skipped_events.events[i];
            if (!event.state_valid) { history.reset(); intent = {}; break; }
            intent = history.observe(event.held_mask, event.epoch, event.sequence,
                event.received_at_steady_ns, event.state_valid);
            if (self.config.experimental_hud_model && self.config.calibrated_speed_shadow &&
                !estimated && !independent_acquired && !manual_release)
                controller.observe(intent, now_ns());
        }
    }
    if (self.config.experimental_hud_model && self.config.calibrated_speed_shadow) {
        (void)self.mouse->poll_input(input);
        (void)self.source_permission();
        if (calibrated) update_shadow(now_ns(), false);
    }
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.state.target_available = false; self.state.cycle_moving = false;
        if (!self.paused.load() && self.state.status != AutoStopStatus::FAULT) self.state.status = AutoStopStatus::READY;
    }
    std::unique_lock<std::mutex> lock(self.mutex);
    self.wake.wait_for(lock, std::chrono::milliseconds(1));
    return true;
}

bool AutoStopWorker::Impl::RunContext::handle_rescue_edge(RunStepState& step) {
    bool rescue_pressed = false, only_weapon_keys = true;
    std::string reported_release_keys;
    if (step.input_ok) for (const int key : self.config.release_virtual_keys) {
        if (key <= 0 || key >= 256) continue;
        const bool pressed = input.virtual_keys[key] && !previous_release_keys[key];
        rescue_pressed |= pressed;
        if (pressed) {
            if (!reported_release_keys.empty()) reported_release_keys += ',';
            reported_release_keys += std::to_string(key);
        }
        if (pressed && !((key >= 0x31 && key <= 0x35) || key == 0x51)) only_weapon_keys = false;
        previous_release_keys[key] = input.virtual_keys[key];
    }
    if (!rescue_pressed) return false;
    emit(AutoStopExecutionKind::RESCUE, "release_key_edge");
    self.weapon_permission();
    bool normal_switch = false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        normal_switch = only_weapon_keys && self.state.weapon_context.required &&
            self.state.weapon_context.session_trusted && self.state.weapon_context.trust_generation != 0 &&
            !self.state.recovery_pending && !self.fault && self.manual_fire_id.load() == 0;
    }
    normal_switch = normal_switch && step.input_ok && step.events_ok && intent.input_continuous &&
        self.allowed && self.allowed() && self.source_permission() && !input.virtual_keys[0x23] &&
        !self.movement_blocked() && !self.paused.load() && !self.arbiter->faulted_.load();
    bool has_keyboard_debt = (active_id != 0 || software_mask != 0 || debt);
    bool fault_or_manual = false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        if (!has_keyboard_debt) has_keyboard_debt = self.state.cleanup_unknown;
        fault_or_manual = self.fault || self.arbiter->faulted_.load() || self.manual_fire_id.load() != 0;
    }
    // 常规切枪（1-5/Q）在零键盘债务且无硬件故障/人工开火时，跳过冗余键盘清理与高频 INFO 刷屏；
    // 若非 normal_switch（如 GSI 会话失信），仍严格锁存 recovery_pending 等待自动重核验。
    if (only_weapon_keys && !has_keyboard_debt && !fault_or_manual &&
        step.input_ok && step.events_ok && !input.virtual_keys[0x23]) {
        self.cancel_generation.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lock(self.mutex);
            self.pending_id = 0;
            if (!normal_switch) {
                self.state.recovery_pending = true;
                self.state.block_reason = AutoStopBlockReason::RECOVERY_PENDING;
            }
            self.target_until = {};
            self.tracking_target_until = {};
            self.target_lost_since = {};
            ++self.state.rescue_attempts;
            ++self.state.rescue_succeeded;
        }
        target_consumed = false;
        LOG_DEBUG("auto_stop", "常规切枪无债务快速通过：vk={}，snapshot_seq={}，held={}，normal_switch={}",
            reported_release_keys, input.sequence, unsigned(intent.held_mask), normal_switch);
        emit(AutoStopExecutionKind::RESCUE, "cleanup_acknowledged");
        return true;
    }
    {
        std::lock_guard lock(self.mutex);
        LOG_INFO("auto_stop", "监听报告救援边沿：vk={}，snapshot_seq={}，wasd_epoch={}，wasd_seq={}，held={}，continuous={}，trusted={}，trust_generation={}，recovery_pending={}，only_weapon_keys={}，input_ok={}，events_ok={}，focused={}，allowed={}，fault={}，manual={}，normal_switch={}",
            reported_release_keys, input.sequence, intent.epoch, intent.sequence, unsigned(intent.held_mask),
            intent.input_continuous, self.state.weapon_context.session_trusted, self.state.weapon_context.trust_generation,
            self.state.recovery_pending, only_weapon_keys, step.input_ok, step.events_ok, self.state.source_focused,
            self.allowed && self.allowed(), self.fault || self.arbiter->faulted_.load(), self.manual_fire_id.load() != 0, normal_switch);
    }
    self.cancel_generation.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.pending_id = 0;
        if (!normal_switch) self.state.recovery_pending = true;
        self.target_until = {}; self.tracking_target_until = {}; self.target_lost_since = {};
        self.state.block_reason = AutoStopBlockReason::RECOVERY_PENDING;
        ++self.state.rescue_attempts;
    }
    // 即使普通许可/焦点/暂停/FAULT已阻断，也只走键盘债务清理，不发新DOWN。
    debt = true;
    cancel_active(false, normal_switch ? "weapon_switch_hotkey" : "release_hotkey",
        false, false, false, normal_switch, false, !normal_switch);
    target_consumed = false;
    bool acknowledged = false, fault_remains = false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        acknowledged = !self.state.cleanup_unknown;
        if (acknowledged) ++self.state.rescue_succeeded;
        else ++self.state.rescue_failed;
        fault_remains = self.fault;
    }
    LOG_INFO("auto_stop", "按键归还：急停键盘债务={}，共享故障锁存={}，恢复方式={}",
        acknowledged ? "归还已确认" : "清理未确认，释放救援键再按可重试",
        fault_remains ? "保留，需重启" : "未由本模块锁存",
        acknowledged && !fault_remains ? "安全条件恢复后自动重新核验" : "保持故障阻断");
    emit(AutoStopExecutionKind::RESCUE, acknowledged ? "cleanup_acknowledged" : "cleanup_unconfirmed");
    report_block();
    std::unique_lock<std::mutex> lock(self.mutex);
    self.wake.wait_for(lock, std::chrono::milliseconds(1));
    return true;
}

void AutoStopWorker::Impl::RunContext::handle_manual_release(RunStepState& step) {
    // 每个请求仅发布一次开始；不把后续等待轮询扩成逐毫秒日志。
    if (self.diagnostics_enabled.load(std::memory_order_acquire) && last_traced_request != active_id) {
        emit(AutoStopExecutionKind::REQUEST_STARTED, "manual_release"); last_traced_request = active_id;
    }
    const auto valid_manual = [&]() {
        return self.manual_permission(input) && step.input_ok && step.events_ok && !step.manual_input_changed &&
            intent.input_continuous && intent.epoch == active_input_epoch &&
            held_wasd(input) == original_mask && intent.held_mask == original_mask &&
            active_generation == self.cancel_generation.load() && Clock::now() < lease_end;
    };
    const auto reports_still_released = [&]() {
        // 等待输出事务后复核整个积压窗口；最终快照为零不能掩盖按下再松开。
        WasdEventBatch pending;
        if (!self.mouse->read_wasd_events(cursor, pending) || !pending.subscribed || pending.gap ||
            cursor.epoch != active_input_epoch || pending.count >= pending.events.size()) {
            step.events_ok = false; history.reset(); intent = {}; return false;
        }
        bool still_released = true;
        for (std::size_t i = 0; i < pending.count; ++i) {
            const auto& event = pending.events[i];
            trace_wasd(event);
            intent = history.observe(event.held_mask, event.epoch, event.sequence,
                event.received_at_steady_ns, event.state_valid);
            if (event.held_mask != 0) { still_released = false; step.manual_input_changed = true; }
            if (!event.state_valid || event.epoch != active_input_epoch || !intent.input_continuous || !intent.history_valid)
                step.events_ok = false;
        }
        // 正式消费动作拥有期间的事件，撤销后不能把该窗口重新解释为新一轮松键。
        return still_released && step.events_ok;
    };
    const auto cancel_manual = [&](const char* reason) {
        const auto new_press = intent.held_mask;
        const auto generation = active_generation;
        // 事件消费晚于快照；新按下既撤销旧动作，也可武装其后续真实释放。
        // 只重读当前状态核对已消费事实，不补事件、不改事件时间或HUD模型。
        if (new_press != 0 && step.events_ok)
            step.input_ok = self.mouse->poll_input(input) && input.state_valid && input.status == InputMonitorStatus::READY;
        const auto checked_at = now_ns();
        const bool may_rearm = step.input_ok && step.events_ok && intent.history_valid && intent.input_continuous &&
            intent.epoch == active_input_epoch && intent.epoch == cursor.epoch && intent.sequence == cursor.sequence &&
            intent.received_at_ns > 0 && checked_at >= intent.received_at_ns &&
            checked_at - intent.received_at_ns < 500'000'000 &&
            new_press != 0 && new_press == held_wasd(input) && self.manual_permission(input) &&
            active_generation == self.cancel_generation.load();
        cancel_active(false, reason);
        // 人工新按下已取消无屏蔽的反向输出；正常清理后允许其下一次真实全松。
        if (may_rearm && !debt && !self.fault && self.manual_permission(input) && generation == self.cancel_generation.load())
            release_armed_mask = new_press;
    };
    if (step.hotkey_priority || !valid_manual()) cancel_manual("manual_release_revoked");
    else {
        auto decision = controller.tick(now_ns());
        if (decision.phase == AutoStopPhase::WAITING_ACK) {
            if (!reserve() || !(step.input_ok = self.mouse->poll_input(input)) || !reports_still_released() || !valid_manual())
                cancel_manual("manual_permission_before_report");
            else {
                const auto started = now_ns();
                if (software_mask && decision.desired_mask == 0) {
                    std::lock_guard<std::mutex> lock(self.mutex);
                    ++self.state.release_commands;
                }
                const auto trace = backend_begin(AutoStopBackendAction::KEYBOARD, decision.desired_mask, decision.command_id, started);
                const auto result = self.mouse->set_wasd_keyboard(decision.desired_mask);
                debt |= result.datagram_sent; self.receipt(result, started);
                const auto returned = now_ns();
                backend_result(trace, result);
                const auto ack = std::chrono::duration_cast<std::chrono::nanoseconds>(result.protocol_ack_received_at.time_since_epoch()).count();
                const auto completed = std::chrono::duration_cast<std::chrono::nanoseconds>(result.backend_completed_at.time_since_epoch()).count();
                if (result.disposition != KeyboardDisposition::ACKNOWLEDGED || ack < started || ack > completed || completed > returned)
                    cancel_active(true, "manual_keyboard_not_acknowledged");
                else {
                    software_mask = decision.desired_mask;
                    decision = controller.acknowledge(active_id, decision.command_id, software_mask, ack);
                    step.hud_followup_ready = self.config.experimental_hud_model && software_mask == 0 &&
                        decision.phase == AutoStopPhase::WAITING_ACK && decision.desired_mask != 0;
                    report_hud();
                    if (decision.completion_ready_ns) {
                        std::lock_guard<std::mutex> lock(self.mutex);
                        self.state.counter_release_ack_ns = ack;
                        self.state.completion_ready_ns = decision.completion_ready_ns;
                    }
                }
            }
        }
        if (manual_release && decision.phase == AutoStopPhase::COMPLETE_ESTIMATED) {
            { std::lock_guard<std::mutex> lock(self.mutex); ++self.state.completed; }
            emit(AutoStopExecutionKind::ESTIMATED, "manual_model_completion_only");
            cancel_active(false, "manual_release_completed", false, false, true);
        } else if (manual_release && (decision.phase == AutoStopPhase::INVALID || decision.phase == AutoStopPhase::CANCELLED))
            cancel_active(false, "manual_controller_canceled");
    }
    release_reservation();
    std::unique_lock<std::mutex> lock(self.mutex);
    if (!step.hud_followup_ready) self.wake.wait_for(lock, std::chrono::milliseconds(1));
}

bool AutoStopWorker::Impl::RunContext::handle_cycle_resume(const RunStepState& step) {
    std::uint64_t requested_resume = 0, requested_resume_generation = 0;
    Clock::time_point requested_not_before;
    bool requested_resume_corrected = false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        requested_resume = self.resume_id; requested_resume_generation = self.resume_generation;
        requested_not_before = self.resume_not_before; self.resume_id = 0;
        requested_resume_corrected = self.resume_corrected_cycle;
        self.resume_corrected_cycle = false;
    }
    const bool recovering = cycle_phase == CyclePhase::RECOVERY_WAIT;
    if (recovering) {
        requested_resume = cycle_phase_request_id;
        requested_resume_generation = cycle_generation;
        requested_not_before = cycle_next_shot;
        requested_resume_corrected = true;
    }
    if (!(requested_resume && requested_resume == active_id && self.manual_fire_id.load() == 0)) return false;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        // 与人工接管线性化：接管先成功则丢弃归还，归还先认领则拒绝后来的接管。
        if (self.manual_fire_id.load() != 0) return true;
        self.estimated_id = 0;
        cycle_tracking_revision = self.tracking_revision;
    }
    const auto direction = intent.held_mask;
    AutoStopCycleTiming resolved_timing{};
    const bool corrected_timing_valid = requested_resume_corrected && self.config.corrected_cycle_timing &&
        !intent.conflicting && held_wasd(input) == direction && resolve_cycle_timing(direction, resolved_timing);
    // 立即归还物理键盘（recovery_wait_ms == 0，软件零输出）的纠正循环：
    // 大后坐力武器（如 Deagle）开火瞬间可能产生 1–2 帧枪口上抬瞬时脱框（处于 80ms tracking_loss_hold 保持期内），
    // 允许正常归还键盘进入 MOVING，避免 50ms 后目标框恢复时被普通急停立即刹死在原地；
    // 仍扣留键盘屏蔽的 RECOVERY_WAIT 期以及 MOVING 期满真正发起反向脉冲前，严格保持 session_permission(false)。
    const bool immediate_corrected_resume = corrected_timing_valid && !recovering &&
        resolved_timing.recovery_wait_ms == 0;
    const bool session_ok = self.session_permission(false) ||
        (immediate_corrected_resume && self.source_permission() && !step.recovery_pending && tracking_loss_hold());
    const bool may_resume = self.manual_fire_id.load() == 0 && self.config.cycle_enabled && independent && estimated && software_mask == 0 &&
        requested_resume_generation == active_generation && active_generation == self.cancel_generation.load() &&
        step.input_ok && step.events_ok && intent.input_continuous &&
        intent.epoch == active_input_epoch &&
        self.permission(input) && session_ok;
    // 恢复期间保留零输出所有权，每次唤醒重新验证输入和会话。
    if (requested_resume_corrected && self.config.corrected_cycle_timing) {
        const bool valid = may_resume && corrected_timing_valid;
        if (recovering && (!valid || direction != cycle_dir_mask)) {
            cancel_active(false, "recovery_revoked");
            return true;
        }
        if (!recovering && valid && resolved_timing.recovery_wait_ms > 0) {
            cycle_phase = CyclePhase::RECOVERY_WAIT;
            cycle_phase_request_id = requested_resume;
            cycle_generation = requested_resume_generation;
            cycle_dir_mask = direction;
            cycle_next_shot = requested_not_before;
            cycle_deadline = Clock::now() + std::chrono::milliseconds(resolved_timing.recovery_wait_ms);
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                self.state.cycle_phase = cycle_phase;
                self.state.recovery_wait_ms = resolved_timing.recovery_wait_ms;
                self.state.status = AutoStopStatus::MASKED;
                self.state.cycle_moving = false;
            }
        }
        if (cycle_phase == CyclePhase::RECOVERY_WAIT && Clock::now() < cycle_deadline) {
            std::unique_lock<std::mutex> lock(self.mutex);
            self.wake.wait_for(lock, std::chrono::milliseconds(1));
            return true;
        }
    }
    // 仅因目标在归还窗口内正常消失导致 session_permission 失效时，走普通目标过渡清理，
    // 不把正常脱靶误判成需要重新核验的 recovery_pending。
    const bool resume_target_lost = !may_resume && self.manual_fire_id.load() == 0 && self.config.cycle_enabled &&
        independent && estimated && software_mask == 0 &&
        step.input_ok && step.events_ok && intent.input_continuous &&
        intent.epoch == active_input_epoch &&
        self.permission(input) && self.source_permission() &&
        (tracking_loss_hold() || normal_cancellation(true));
    const bool resumed = cancel_active(false, "cycle_resume", false, may_resume, false, resume_target_lost);
    if (resumed) {
        target_consumed = false;
        if (may_resume && requested_resume_corrected && self.config.corrected_cycle_timing) {
            AutoStopCycleTiming timing;
            const auto direction = intent.held_mask;
            std::uint64_t cycles = 0;
            { std::lock_guard<std::mutex> lock(self.mutex); cycles = self.state.cycle_count; }
            if ((direction == 2 || direction == 8) && intent.input_continuous && !intent.conflicting &&
                held_wasd(input) == direction && resolve_cycle_timing(direction, timing)) {
                const bool first = requested_resume != cycle_brake_id;
                cycle_profile = timing;
                cycle_dir_mask = direction;
                cycle_phase_request_id = 0;
                cycle_next_shot = requested_not_before;
                const int move_ms = first ? timing.first_move_ms : timing.cycle_move_ms;
                cycle_deadline = Clock::now() + std::chrono::milliseconds(move_ms);
                cycle_phase = CyclePhase::MOVING;
                self.movement_not_before = {};
                cycle_generation = requested_resume_generation;
                cycle_first_transition = first;
                cycle_from_resume = true;
                const int counter_ms = first ? timing.first_counter_ms : timing.cycle_counter_ms;
                const int wait_ms = first ? timing.first_delay_ms : timing.cycle_delay_ms;
                {
                    std::lock_guard<std::mutex> lock(self.mutex);
                    self.state.cycle_phase = AutoStopCyclePhase::MOVING;
                    self.state.cycle_move_ms = move_ms;
                    self.state.cycle_counter_ms = counter_ms;
                    self.state.cycle_wait_ms = wait_ms;
                    self.state.cycle_moving = true;
                    self.state.status = self.paused.load() ? AutoStopStatus::PAUSED : AutoStopStatus::READY;
                }
                LOG_INFO("auto_stop", "纠正时序循环进入横移：方向mask={}，{}段轮次={}，横移{}ms，反向{}ms，等待{}ms，下一发起始{}ms后",
                    unsigned(direction), first ? "首" : "循环", cycles, move_ms, counter_ms, wait_ms,
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        requested_not_before - Clock::now()).count());
            } else {
                // 非纯A/D横移无法映射纠正时序：安全退回既有目标急停路径，不猜测方向。
                self.movement_not_before = Clock::now();
            }
        } else if (may_resume) {
            self.movement_not_before = std::max(requested_not_before, Clock::now() + std::chrono::milliseconds(1));
        }
    } else if (!resumed && !active_id) {
        // active_id仍在表示等待Trigger确认UP，不是清理失败。
        std::lock_guard<std::mutex> lock(self.mutex);
        self.state.recovery_pending = true;
    }
    // 本轮准入条件在归还前取得，下一轮重新读取输入和期限。
    return true;
}

bool AutoStopWorker::Impl::RunContext::handle_cycle_moving(RunStepState& step) {
    if (!(cycle_phase == CyclePhase::MOVING && !active_id)) return false;
    bool safe = step.input_ok && step.events_ok && !step.moving_direction_changed && !step.latched_fault && !self.fault &&
        !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !step.recovery_pending &&
        cycle_generation == self.cancel_generation.load() &&
        (cycle_dir_mask == 2 || cycle_dir_mask == 8) &&
        intent.input_continuous && !intent.conflicting && intent.held_mask == cycle_dir_mask &&
        held_wasd(input) == cycle_dir_mask && intent.epoch == cursor.epoch &&
        intent.sequence == cursor.sequence && !input.virtual_keys[0x23] && !self.release_key_held(input);
    // 开火后归还的循环横移（cycle_from_resume）已完全归还键盘（软件零输出）：
    // 中途仅校输入连续性、许可键、源焦点与取消代际，不因大后坐力武器（如 Deagle）开火瞬间的
    // 1–2 帧枪口上抬脱框提前掐断横移；目标在场性留待横移期满准备发起反向急停时严格复核。
    // 站定首移（cycle_from_resume == false）保持原有全程跟踪断点校验契约。
    if (safe) safe = self.permission(input) && (cycle_from_resume ? self.source_permission() : self.session_permission(false));
    if (safe) {
        std::lock_guard lock(self.mutex);
        safe = cycle_generation == self.cancel_generation.load() &&
            (cycle_from_resume || cycle_tracking_revision == self.tracking_revision);
    }
    if (!safe) {
        clear_cycle_state();
        return false;
    }
    if (Clock::now() < cycle_deadline) {
        {
            std::lock_guard<std::mutex> lock(self.mutex);
            self.state.status = self.paused.load() ? AutoStopStatus::PAUSED : AutoStopStatus::READY;
            self.state.cycle_moving = true;
        }
        release_reservation();
        report_block();
        std::unique_lock<std::mutex> lock(self.mutex);
        self.wake.wait_for(lock, std::chrono::milliseconds(1));
        return true;
    }
    if (!self.session_permission(false)) {
        clear_cycle_state();
        return false;
    }
    std::uint64_t alloc_tracking_revision = cycle_tracking_revision;
    if (cycle_from_resume) {
        std::lock_guard lock(self.mutex);
        alloc_tracking_revision = self.tracking_revision;
    }
    const auto id = self.allocate_request();
    std::unique_lock transition(self.mutex);
    if (!id || id <= self.last_request_id || alloc_tracking_revision != self.tracking_revision ||
        cycle_generation != self.cancel_generation.load() || Clock::now() >= self.tracking_target_until ||
        !self.state.target_available) {
        transition.unlock();
        clear_cycle_state();
        return false;
    }
    active_id = self.last_request_id = id;
    cycle_brake_id = id;
    active_generation = cycle_generation;
    active_input_epoch = intent.epoch;
    original_mask = cycle_dir_mask;
    independent = true; independent_acquired = false; estimated = false;
    mask_only = false; masked_hold = false; target_consumed = true; manual_release = false;
    cycle_phase_request_id = id;
    const auto now = Clock::now();
    const auto horizon = cycle_next_shot + std::chrono::seconds(1);
    lease_end = std::min(std::max(now + std::chrono::seconds(1), horizon),
        now + std::chrono::seconds(10));
    const bool first = cycle_first_transition;
    const int counter_ms = first ? cycle_profile.first_counter_ms : cycle_profile.cycle_counter_ms;
    const int wait_ms = first ? cycle_profile.first_delay_ms : cycle_profile.cycle_delay_ms;
    // 将分配期间的断点复核与新请求登记放在同一临界区。
    self.state.request_id = self.tracked_request_id = id;
    self.submitted_generation = active_generation;
    active_target_evidence = self.target_evidence;
    ++self.state.requests;
    self.state.status = AutoStopStatus::BRAKING;
    self.state.counter_release_ack_ns = self.state.completion_ready_ns = 0;
    self.state.cycle_phase = AutoStopCyclePhase::COUNTER;
    self.state.cycle_move_ms = first ? cycle_profile.first_move_ms : cycle_profile.cycle_move_ms;
    self.state.cycle_counter_ms = counter_ms;
    self.state.cycle_wait_ms = wait_ms;
    self.state.cycle_moving = false;
    self.state.ak47_target_speed = 0;
    self.state.ak47_threshold_used = false;
    transition.unlock();
    const std::uint8_t counter_mask = cycle_dir_mask == 2 ? 8 : 2;
    Clock::time_point ack{};
    if (!reserve()) cancel_active(false, "cycle_arbiter_unavailable");
    else install_masks();
    if (active_id && independent_acquired && send_cycle_mask(counter_mask, ack)) {
        cycle_phase = CyclePhase::COUNTER;
        cycle_deadline = ack + std::chrono::milliseconds(counter_ms);
        std::lock_guard<std::mutex> lock(self.mutex);
        self.state.cycle_phase = AutoStopCyclePhase::COUNTER;
    }
    release_reservation();
    report_block();
    std::unique_lock<std::mutex> lock(self.mutex);
    self.wake.wait_for(lock, std::chrono::milliseconds(1));
    return true;
}

void AutoStopWorker::Impl::RunContext::handle_new_request(const RunStepState& step) {
    std::uint64_t requested = 0;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        // 准星范围只约束新准入；跟踪人物期限持续约束已接管的键盘责任。
        if (!self.pending_id && !target_consumed && step.request_eligible && step.events_ok &&
            intent.input_continuous && intent.held_mask != 0 &&
            self.state.status == AutoStopStatus::READY &&
            !(self.config.experimental_hud_model && !intent.conflicting &&
              controller.defer_target_brake(now_ns()))) {
            const auto id = self.allocate_request();
            if (id > self.last_request_id) {
                self.pending_id = self.last_request_id = id;
                self.submitted_at = Clock::now();
                self.submitted_generation = self.cancel_generation.load();
                self.state.request_id = self.tracked_request_id = id;
                ++self.state.requests;
                self.state.status = AutoStopStatus::BRAKING;
                independent = true;
                target_consumed = true;
            }
        }
        requested = self.pending_id;
        if (requested) {
            self.pending_id = 0;
            active_generation = self.submitted_generation;
            lease_end = self.submitted_at + std::chrono::milliseconds(500);
            active_target_evidence = self.target_evidence;
        }
    }
    if (requested) {
        active_id = requested;
        { std::lock_guard<std::mutex> lock(self.mutex); self.state.cycle_moving = false; }
        if (self.config.use_counterpulse_timing) {
            std::lock_guard<std::mutex> lock(self.mutex);
            self.state.counter_release_ack_ns = self.state.completion_ready_ns = 0;
        }
        active_input_epoch = intent.epoch;
        original_mask = intent.held_mask;
        emit(AutoStopExecutionKind::REQUEST_STARTED, independent ? "target" : "explicit_request");
        estimated = false;
        masked_hold = false;
        mask_only = independent && ((!self.config.use_counterpulse_timing && !intent.history_valid) || intent.conflicting);
        if (!step.input_ok || !step.events_ok || (independent ? !intent.input_continuous : !intent.history_valid) || !self.permission(input) ||
            (independent && !self.session_permission(false)) ||
            active_generation != self.cancel_generation.load() || Clock::now() >= lease_end) {
            cancel_active(false, "request_not_eligible");
        } else {
            const auto decision = mask_only ? AutoStopDecision{} : controller.request(active_id, now_ns());
            const bool plan_valid = decision.phase == AutoStopPhase::WAITING_ACK && decision.request_id == active_id;
            // 归还窗口等情况也可能只保留原始历史，没有可继续使用的运动模型。
            if (independent && !plan_valid) mask_only = true;
            if ((!mask_only && !plan_valid) || !reserve()) {
                cancel_active(false, "controller_or_arbiter_unavailable");
            } else {
                self.publish(AutoStopStatus::BRAKING);
                LOG_INFO("auto_stop", "开始请求{}，来源={}，物理方向mask={}", active_id,
                    independent ? "目标识别" : "显式调用", original_mask);
                if (self.config.experimental_hud_model) {
                    const auto model = controller.hud_telemetry();
                    LOG_INFO("auto_stop", "HUD实验请求{}：归一模型纵横=({:.6f},{:.6f})，保守重建={}",
                        active_id, model.velocity[0], model.velocity[1], model.seeded);
                }
                install_masks();
            }
        }
    } else if (!self.fault) {
        self.publish(self.config.activation_virtual_key == 0 ? AutoStopStatus::UNBOUND : self.paused.load() ? AutoStopStatus::PAUSED :
            (step.input_ok && step.events_ok && (self.allocate_request ? intent.input_continuous : intent.history_valid)
                ? AutoStopStatus::READY : AutoStopStatus::WAITING_INPUT));
    }
}

void AutoStopWorker::Impl::RunContext::handle_cycle_counter_wait() {
    const auto now = Clock::now();
    if (cycle_phase == CyclePhase::COUNTER && now >= cycle_deadline) {
        Clock::time_point ack{};
        if (send_cycle_mask(0, ack)) {
            const int wait_ms = cycle_first_transition ?
                cycle_profile.first_delay_ms : cycle_profile.cycle_delay_ms;
            cycle_phase = CyclePhase::ZERO_WAIT;
            cycle_deadline = ack + std::chrono::milliseconds(wait_ms);
            std::lock_guard<std::mutex> lock(self.mutex);
            self.state.cycle_phase = AutoStopCyclePhase::ZERO_WAIT;
        }
    } else if (cycle_phase == CyclePhase::ZERO_WAIT && now >= cycle_deadline) {
        const auto now_count = now_ns();
        const auto target_count = std::chrono::duration_cast<std::chrono::nanoseconds>(
            cycle_next_shot.time_since_epoch()).count();
        const auto overrun = std::max<std::int64_t>(0, now_count - target_count);
        mark_estimated();
        if (active_id) {
            cycle_phase = CyclePhase::NONE;
            cycle_phase_request_id = 0;
            cycle_deadline = {};
            cycle_next_shot = {};
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                self.state.cycle_phase = AutoStopCyclePhase::NONE;
                self.state.cycle_moving = false;
                self.state.cycle_last_overrun_ns = overrun;
            }
            LOG_INFO("auto_stop", "纠正时序循环急停完成{}：方向mask={}，迟到{}ms，等待扳机按武器间隔开火",
                active_id, unsigned(cycle_dir_mask),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::nanoseconds(overrun)).count());
        }
    }
    release_reservation();
    report_block();
    std::unique_lock<std::mutex> lock(self.mutex);
    self.wake.wait_for(lock, std::chrono::milliseconds(1));
}

void AutoStopWorker::Impl::RunContext::handle_active_execution(RunStepState& step) {
    if (active_mode() == AutoStopRunMode::MASK_ONLY) {
        if (!masked_hold) {
            if (!reserve() || !self.mouse->poll_input(input) || !self.permission(input) || !self.session_permission(false) ||
                active_generation != self.cancel_generation.load() || Clock::now() >= lease_end) {
                cancel_active(false, "permission_changed_before_zero");
            } else {
                const auto started = now_ns();
                const auto trace = backend_begin(AutoStopBackendAction::KEYBOARD, 0, 0, started);
                const auto result = self.mouse->set_wasd_keyboard(0);
                backend_result(trace, result);
                debt |= result.datagram_sent;
                self.receipt(result, started);
                if (result.disposition != KeyboardDisposition::ACKNOWLEDGED) cancel_active(true, "zero_not_acknowledged");
                else {
                    software_mask = 0;
                    masked_hold = true;
                    const auto ack = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        result.protocol_ack_received_at.time_since_epoch()).count();
                    if (ack >= started && result.protocol_ack_received_at <= result.backend_completed_at &&
                        result.backend_completed_at <= Clock::now()) masked_zero_ack_ns = ack;
                    self.publish(AutoStopStatus::MASKED);
                    LOG_INFO("auto_stop", "请求{}零软件报告已确认，仅屏蔽保持至松键；未估算停稳，未授予开火", active_id);
                    release_reservation();
                }
            }
        }
        return;
    }

    if (calibrated) {
        // tick 前先读取最新输入并刷新影子，防止事件读取后到 tick 之间发生的模式键/方向变化被旧快照掩盖。
        step.input_ok = self.mouse->poll_input(input) && input.state_valid &&
            input.status == InputMonitorStatus::READY;
        update_shadow(now_ns(), step.input_ok && step.events_ok);
    }
    const auto previous = controller.decision();
    const auto decision = controller.tick(now_ns());
    if (decision.phase == AutoStopPhase::INVALID || decision.phase == AutoStopPhase::CANCELLED) cancel_active(false, "controller_canceled");
    else if (decision.phase == AutoStopPhase::WAITING_ACK) {
        if (!reserve() || !self.mouse->poll_input(input) || !self.permission(input) ||
            (independent && !self.session_permission(false)) ||
            (!independent_acquired && held_wasd(input) != original_mask) ||
            active_generation != self.cancel_generation.load() || Clock::now() >= lease_end) cancel_active(false, "permission_changed_before_report");
        else {
            const auto started = now_ns();
            if ((software_mask & ~decision.desired_mask) != 0) {
                std::int64_t due = started;
                for (const auto deadline : previous.axis_deadline_ns) if (deadline > 0 && deadline <= started) due = std::min(due, deadline);
                std::lock_guard<std::mutex> lock(self.mutex);
                ++self.state.release_commands;
                // 这里只测释放调用开始相对模型deadline的迟到，绝非设备已释放时刻。
                self.state.max_release_overshoot_ns = std::max(self.state.max_release_overshoot_ns, started - due);
            }
            const auto trace = backend_begin(AutoStopBackendAction::KEYBOARD, decision.desired_mask, decision.command_id, started);
            const auto result = self.mouse->set_wasd_keyboard(decision.desired_mask);
            debt |= result.datagram_sent;
            self.receipt(result, started);
            const auto returned = now_ns();
            backend_result(trace, result);
            const auto ack_time = std::chrono::duration_cast<std::chrono::nanoseconds>(
                result.protocol_ack_received_at.time_since_epoch()).count();
            const auto backend_time = std::chrono::duration_cast<std::chrono::nanoseconds>(
                result.backend_completed_at.time_since_epoch()).count();
            const bool ack_valid = !self.config.use_counterpulse_timing ||
                (ack_time >= started && ack_time <= backend_time && backend_time <= returned);
            if (result.disposition != KeyboardDisposition::ACKNOWLEDGED || !ack_valid)
                cancel_active(true, "keyboard_not_acknowledged");
            else {
                software_mask = decision.desired_mask;
                if (calibrated) {
                    // 发送窗口可能改变模式键、物理方向或输入健康；在应答锚点前重新读取当前输入，
                    // 避免把发送前快照回填到 ACK 后误跳过反向。
                    step.input_ok = self.mouse->poll_input(input) && input.state_valid &&
                        input.status == InputMonitorStatus::READY;
                }
                // 用应答前的有效方向积分到应答，不能把新软件方向回填到此前的时段。
                if (calibrated) update_shadow(ack_time, step.input_ok && step.events_ok);
                const auto completed = controller.acknowledge(active_id, decision.command_id, software_mask,
                    self.config.use_counterpulse_timing ? ack_time : returned);
                step.hud_followup_ready = self.config.experimental_hud_model && software_mask == 0 &&
                    completed.phase == AutoStopPhase::WAITING_ACK && completed.desired_mask != 0;
                report_hud();
                if (self.config.experimental_hud_model) {
                    const auto model = controller.hud_telemetry();
                    LOG_INFO("auto_stop", "HUD实验请求{}命令{}：mask={} ACK={}，纵横计划ms=({:.3f},{:.3f})，模型=({:.6f},{:.6f})",
                        active_id, decision.command_id, unsigned(software_mask), ack_time,
                        model.planned_ms[0], model.planned_ms[1], model.velocity[0], model.velocity[1]);
                }
                if (self.config.use_counterpulse_timing && completed.completion_ready_ns != 0) {
                    std::lock_guard<std::mutex> lock(self.mutex);
                    self.state.counter_release_ack_ns = ack_time;
                    self.state.completion_ready_ns = completed.completion_ready_ns;
                }
                if (completed.phase == AutoStopPhase::COMPLETE_ESTIMATED) mark_estimated();
                else if (completed.phase == AutoStopPhase::INVALID || completed.phase == AutoStopPhase::CANCELLED)
                    cancel_active(false, "controller_canceled");
            }
        }
    } else if (decision.phase == AutoStopPhase::COMPLETE_ESTIMATED) {
        mark_estimated();
        self.publish(AutoStopStatus::ESTIMATED);
    }
}

void AutoStopWorker::Impl::RunContext::run_loop() noexcept {
    const CycleTimerPeriod timer_period(self.config.corrected_cycle_timing);
    try {
        while (!self.stopping.load(std::memory_order_acquire)) {
            RunStepState step{};
            // 原策略仍按上轮快照更新影子。标定路径在消费本轮输入后积分。
            if (!calibrated && self.config.experimental_hud_model && self.config.calibrated_speed_shadow)
                update_shadow(now_ns(), true);
            if (handle_movement_blocked()) continue;
            if (handle_weapon_without_stop()) continue;
            step.input_ok = self.mouse->poll_input(input) && input.state_valid && input.status == InputMonitorStatus::READY;
            trace_input();
            const bool observe_manual_edges = !active_id && !debt && step.input_ok && self.manual_permission(input);
            if (!observe_manual_edges) release_armed_mask = 0;
            WasdEventBatch batch;
            step.before_batch = cursor.sequence;
            step.events_ok = self.mouse->read_wasd_events(cursor, batch) && batch.subscribed && !batch.gap;
            if (!step.events_ok && self.diagnostics_enabled.load(std::memory_order_acquire)) {
                const auto generation = self.execution_generation.load(std::memory_order_relaxed);
                if (!previous_input_gap || reported_gap_generation != generation)
                    emit(AutoStopExecutionKind::INPUT_GAP, "wasd_history_unavailable");
                reported_gap_generation = generation;
            }
            previous_input_gap = !step.events_ok;
            if (!step.events_ok) { history.reset(); intent = {}; release_armed_mask = 0; }
            step.clean_first_edge = self.config.corrected_cycle_timing && batch.count > 0 &&
                batch.count < batch.events.size() &&
                intent.input_continuous && intent.held_mask == 0;
            if (step.events_ok) for (std::size_t i = 0; i < batch.count; ++i) {
                const auto& event = batch.events[i];
                trace_wasd(event);
                if (!event.state_valid) { step.events_ok = false; history.reset(); intent = {}; break; }
                const auto previous_intent = intent;
                intent = history.observe(event.held_mask, event.epoch, event.sequence, event.received_at_steady_ns, event.state_valid);
                if (self.config.corrected_cycle_timing && !step.edge_mask && event.held_mask) {
                    step.edge_mask = event.held_mask;
                    step.first_edge_ns = event.received_at_steady_ns;
                }
                step.clean_first_edge = step.clean_first_edge && event.held_mask == step.edge_mask &&
                    event.sequence == step.before_batch + i + 1 && event.epoch == cursor.epoch;
                if (cycle_phase == CyclePhase::MOVING && event.held_mask != cycle_dir_mask)
                    step.moving_direction_changed = true;
                if (manual_release && event.held_mask != original_mask) step.manual_input_changed = true;
                // 只接纳无人接管期间真实的新按下和释放。重复报告不重新武装，清理后不补发旧释放。
                if (observe_manual_edges && intent.history_valid && previous_intent.history_valid &&
                    intent.input_continuous && intent.epoch == previous_intent.epoch) {
                    const auto released = WasdReleasedAxes(previous_intent, intent) & release_armed_mask;
                    // 只保留最后一次全松边沿，不累计组合键中较早释放的方向。
                    if (released) step.released_axes = static_cast<std::uint8_t>(released);
                    if (released) step.release_event_ns = intent.received_at_ns;
                    release_armed_mask = static_cast<std::uint8_t>((release_armed_mask |
                        (intent.held_mask & ~previous_intent.held_mask)) & intent.held_mask);
                } else { release_armed_mask = 0; step.released_axes = 0; }
                // 活动会话逐事件锁定缺口/代际/时间故障，同批后续全松不能洗掉撤销。
                if (active_id && (independent || manual_release) && (!intent.input_continuous || event.epoch != active_input_epoch)) {
                    step.events_ok = false;
                    history.reset(); intent = {};
                    break;
                }
                // 全部屏蔽确认后，物理改向不再是施加给游戏的输入；制动沿原ACK模型推进。
                if (!estimated && !independent_acquired && !manual_release)
                    controller.observe(intent, self.config.experimental_hud_model ? now_ns() : event.received_at_steady_ns);
            }
            const bool late_direction = self.config.corrected_cycle_timing && step.input_ok && !active_id && !debt &&
                step.clean_first_edge && (step.edge_mask == 2 || step.edge_mask == 8) && held_wasd(input) == 0 &&
                intent.held_mask == step.edge_mask && intent.sequence == cursor.sequence &&
                !input.virtual_keys[1] && !input.virtual_keys[0x23] && !self.release_key_held(input) &&
                self.config.activation_virtual_key > 0 && self.config.activation_virtual_key < 256 &&
                input.virtual_keys[self.config.activation_virtual_key];
            if (step.events_ok && (late_direction ||
                (step.released_axes && intent.held_mask == 0 && held_wasd(input) != 0)))
                step.input_ok = self.mouse->poll_input(input) && input.state_valid && input.status == InputMonitorStatus::READY;
            if (handle_rescue_edge(step)) continue;
            { std::lock_guard<std::mutex> lock(self.mutex); step.latched_fault = self.fault; }
            if (!step.latched_fault && self.arbiter->faulted_.load(std::memory_order_acquire)) {
                if (active_id || debt) cancel_active(true, "shared_output_fault");
                std::lock_guard<std::mutex> lock(self.mutex);
                self.fault = step.latched_fault = true;
                self.state.status = AutoStopStatus::FAULT;
            }
            step.weapon_ready = self.weapon_permission();
            step.session_ready = self.allocate_request && self.session_permission(!independent);
            if (calibrated) update_shadow(now_ns(), step.input_ok && step.events_ok && step.weapon_ready);
            const auto recovery_generation = self.cancel_generation.load();
            const bool recovery_ready = !active_id && !debt && !step.latched_fault &&
                self.manual_fire_id.load() == 0 && step.input_ok && step.events_ok && intent.input_continuous &&
                !intent.conflicting && intent.epoch == cursor.epoch && intent.sequence == cursor.sequence &&
                intent.held_mask == held_wasd(input) && step.weapon_ready &&
                (!self.allocate_request || (self.source_permission())) && self.allowed && self.allowed() &&
                !self.release_key_held(input) && !input.virtual_keys[0x23] &&
                !self.movement_blocked() && !self.paused.load() && !self.stopping.load() && !self.arbiter->faulted_.load() &&
                !self.mouse->left_button_cleanup_required();
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                if (self.state.recovery_pending && recovery_ready && !self.state.cleanup_unknown && !self.fault &&
                    recovery_generation == self.cancel_generation.load()) {
                    // 必须完成旧责任归还；恢复只接纳后续新目标、新请求，不复活旧资格或旧释放边沿。
                    self.cancel_generation.fetch_add(1, std::memory_order_acq_rel);
                    self.pending_id = self.estimated_id = self.resume_id = 0;
                    self.normal_weapon_generation = self.normal_target_generation = self.tracked_request_id = 0;
                    self.target_until = {}; self.tracking_target_until = {}; self.target_lost_since = {};
                    self.state.target_available = false;
                    self.trigger_idle = false; ++self.trigger_idle_generation;
                    target_consumed = false; step.released_axes = release_armed_mask = 0;
                    controller = detail::StopDriver(self.config);
                    if (self.config.use_counterpulse_timing) controller.restart_after_cleanup(intent, now_ns());
                    else controller.observe(intent, now_ns());
                    self.state.recovery_pending = false;
                    LOG_INFO("auto_stop", "自动重新核验通过：epoch={}，sequence={}，held={}，generation={}；等待新目标完整制动",
                        intent.epoch, intent.sequence, unsigned(intent.held_mask), self.cancel_generation.load());
                }
                step.recovery_pending = self.state.recovery_pending;
            }
            bool request_stop_required = true;
            { std::lock_guard<std::mutex> lock(self.mutex); request_stop_required = self.state.weapon_context.stop_required; }
            step.request_eligible = request_stop_required && step.session_ready && !step.recovery_pending &&
                step.input_ok && self.permission(input) && Clock::now() >= self.movement_not_before;
            if (!step.request_eligible) target_consumed = false;
            bool queued_request = false;
            { std::lock_guard<std::mutex> lock(self.mutex); queued_request = self.pending_id != 0; }
            step.hotkey_priority = queued_request || (step.request_eligible && !target_consumed && intent.held_mask != 0);
            if (!active_id && !debt && step.released_axes && !step.hotkey_priority && !step.latched_fault &&
                step.input_ok && step.events_ok && intent.history_valid && intent.held_mask == 0 && held_wasd(input) == 0 &&
                step.release_event_ns > 0 && now_ns() >= step.release_event_ns &&
                now_ns() - step.release_event_ns < 500'000'000 && step.weapon_ready && self.manual_permission(input)) {
                const auto id = self.allocate_request();
                std::lock_guard<std::mutex> lock(self.mutex);
                if (id > self.last_request_id && !self.pending_id) {
                    // 全松是本次真实事件；独立建立固定时序计划，无需沿用上一次运动模型。
                    if (!self.config.experimental_hud_model) controller = detail::StopDriver(self.config);
                    controller.observe(intent, now_ns());
                    const auto decision = controller.request_manual_release(id, step.released_axes, now_ns());
                    if (decision.phase == AutoStopPhase::WAITING_ACK && decision.request_id == id) {
                        active_id = self.last_request_id = id;
                        active_target_evidence = {};
                        active_generation = self.cancel_generation.load(); active_input_epoch = intent.epoch;
                        original_mask = intent.held_mask;
                        lease_end = Clock::now() + std::chrono::milliseconds(500);
                        manual_release = true; release_armed_mask = 0;
                        self.state.request_id = id; ++self.state.requests; self.state.status = AutoStopStatus::BRAKING;
                        self.state.block_reason = AutoStopBlockReason::NONE;
                        self.state.counter_release_ack_ns = self.state.completion_ready_ns = 0;
                        self.state.cycle_moving = false;
                        LOG_INFO("auto_stop", "开始松键急停{}，释放方向mask={}，保留物理方向mask={}", id, step.released_axes, original_mask);
                    }
                }
            }
            if (active_mode() == AutoStopRunMode::MANUAL_RELEASE) {
                handle_manual_release(step);
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                if (step.latched_fault || !step.weapon_ready || step.recovery_pending || !step.input_ok || !step.events_ok ||
                    self.movement_blocked() || self.paused.load() || self.config.activation_virtual_key <= 0 || self.config.activation_virtual_key >= 256 ||
                    !input.virtual_keys[self.config.activation_virtual_key] ||
                    !self.state.source_focused || !self.allowed || !self.allowed()) self.state.cycle_moving = false;
                self.state.block_reason = step.latched_fault ? AutoStopBlockReason::OUTPUT_FAULT :
                    self.allocate_request && !self.state.source_focused ? AutoStopBlockReason::SOURCE_FOCUS :
                    !step.weapon_ready ? AutoStopBlockReason::WEAPON_CONTEXT :
                    step.recovery_pending ? AutoStopBlockReason::RECOVERY_PENDING :
                    !step.input_ok ? AutoStopBlockReason::INPUT_UNAVAILABLE :
                    !step.events_ok || (self.allocate_request ? !intent.input_continuous : !intent.history_valid) ? AutoStopBlockReason::INPUT_HISTORY :
                    self.paused.load() ? AutoStopBlockReason::PAUSED :
                    self.config.activation_virtual_key <= 0 || self.config.activation_virtual_key >= 256 ||
                        !input.virtual_keys[self.config.activation_virtual_key] ? AutoStopBlockReason::ACTIVATION_NOT_HELD :
                    !self.allowed || !self.allowed() || input.virtual_keys[0x23] ? AutoStopBlockReason::SAFETY_PERMISSION :
                    active_id && independent_acquired ? AutoStopBlockReason::NONE :
                    self.allocate_request && !self.state.target_available ?
                        (self.target_until != Clock::time_point{} ? AutoStopBlockReason::TARGET_STALE : self.target_reason) :
                    !intent.held_mask || (!self.allocate_request && intent.conflicting) ? AutoStopBlockReason::MOTION_UNAVAILABLE :
                    !active_id && target_consumed ? AutoStopBlockReason::CONTINUOUS_REQUEST_CONSUMED : AutoStopBlockReason::NONE;
            }
            bool normal_weapon_change = false;
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                normal_weapon_change = active_id && self.manual_fire_id.load() == 0 && active_generation != self.cancel_generation.load() &&
                    self.normal_weapon_generation == self.cancel_generation.load() && !self.state.recovery_pending &&
                    self.state.weapon_context.session_trusted;
            }
            if (normal_weapon_change && step.input_ok && step.events_ok && intent.input_continuous &&
                intent.epoch == active_input_epoch && self.allowed && self.allowed() && self.source_permission() &&
                !input.virtual_keys[0x23] && !self.release_key_held(input) && !self.movement_blocked() && !self.paused.load() && !step.latched_fault) {
                cancel_active(false, "normal_weapon_transition", false, false, false, true);
                target_consumed = false;
                continue;
            }
            const auto tracking_now = Clock::now();
            {
                // 目标期限每轮处理：活跃请求的自然过期不等到下一条命令才撤销；
                // 统一使用同一时刻判定到期与保持窗口，避免两次读取时钟跨过 80ms 边界误落入 source_or_target_revoked。
                std::lock_guard<std::mutex> lock(self.mutex);
                self.invalidate_tracking_locked(tracking_now);
            }
            if (normal_cancellation(true)) {
                cancel_active(false, "tracking_target_lost", false, false, false, true);
                target_consumed = false;
                std::unique_lock<std::mutex> lock(self.mutex);
                self.wake.wait_for(lock, std::chrono::milliseconds(1));
                continue;
            }
            // 目标丢失窗口内保留活跃请求；来源撤销或恢复待办仍走原撤销路径。
            if (active_id && independent && !step.session_ready && !tracking_loss_hold(tracking_now))
                cancel_active(false, "source_or_target_revoked");
            if (handle_cycle_resume(step)) continue;
            // 循环急停模式下，制动停稳后若准星持续离开目标准入范围达 220ms 仍未开火，
            // 正常归还 WASD 释放控制权（避免准星偏离后长期锁死玩家移动）；
            // 站桩锁存模式（cycle_enabled=false）及准星在目标内时保持既有锁存与复用策略。
            if (self.config.cycle_enabled && active_id && independent && estimated && software_mask == 0 &&
                self.manual_fire_id.load() == 0 && cycle_phase == CyclePhase::NONE &&
                !self.mouse->left_button_cleanup_required()) {
                bool admission_now = false;
                { std::lock_guard<std::mutex> lock(self.mutex); admission_now = self.state.target_available; }
                if (!admission_now) {
                    if (estimated_outside_since == Clock::time_point{}) estimated_outside_since = tracking_now;
                } else {
                    estimated_outside_since = {};
                }
                if (estimated_outside_since != Clock::time_point{} &&
                    tracking_now - estimated_outside_since >= std::chrono::milliseconds(220)) {
                    cancel_active(false, "estimated_wait_outside_target",
                        false, false, false, true);
                    target_consumed = false;
                    std::unique_lock<std::mutex> lock(self.mutex);
                    self.wake.wait_for(lock, std::chrono::milliseconds(1));
                    continue;
                }
            }
            if (active_id && (!step.input_ok || !step.events_ok ||
                (independent && (!intent.input_continuous || intent.epoch != active_input_epoch)) ||
                (!independent_acquired && !mask_only && !intent.history_valid) || !self.permission(input) ||
                (!independent_acquired && !mask_only && held_wasd(input) != original_mask) || active_generation != self.cancel_generation.load() ||
                ((cycle_phase == CyclePhase::COUNTER || cycle_phase == CyclePhase::ZERO_WAIT) &&
                 (intent.held_mask != original_mask || held_wasd(input) != original_mask)) ||
                ((!independent || (!estimated && !masked_hold) || software_mask != 0) && Clock::now() >= lease_end))) {
                const bool normal_release = self.manual_fire_id.load() == 0 && independent && (estimated || masked_hold) && step.input_ok && step.events_ok &&
                    intent.input_continuous && intent.epoch == active_input_epoch &&
                    !input.virtual_keys[self.config.activation_virtual_key] && !input.virtual_keys[0x23] &&
                    !self.release_key_held(input) && !self.movement_blocked() && !self.paused.load() && !self.stopping.load() &&
                    active_generation == self.cancel_generation.load() && self.allowed && self.allowed() &&
                    !step.recovery_pending && self.session_permission(false);
                const char* reason = !step.input_ok ? "input_invalid" : !step.events_ok ? "input_gap" :
                    independent && (!intent.input_continuous || intent.epoch != active_input_epoch) ? "input_history_discontinuous" :
                    !independent_acquired && !mask_only && !intent.history_valid ? "history_invalid" : self.paused.load() ? "paused" :
                    !self.permission(input) ? (normal_release ? "activation_released" : "permission_revoked") :
                    !independent_acquired && held_wasd(input) != original_mask ? "direction_changed" :
                    (cycle_phase == CyclePhase::COUNTER || cycle_phase == CyclePhase::ZERO_WAIT) &&
                        (intent.held_mask != original_mask || held_wasd(input) != original_mask) ? "cycle_direction_released" :
                    active_generation != self.cancel_generation.load()
                        ? (normal_cancellation(true) ? "tracking_target_lost"
                           : (normal_cancellation(false) ? "normal_weapon_transition" : "caller_canceled"))
                        : "lease_expired";
                cancel_active(false, reason, normal_release);
            }
            // 冲突解除后先归还旧屏蔽责任，再以当前可信方向创建完整制动请求。
            if (active_id && independent && mask_only && masked_hold && self.config.use_counterpulse_timing &&
                self.manual_fire_id.load() == 0 && step.input_ok && step.events_ok && intent.input_continuous &&
                intent.epoch == active_input_epoch && !intent.conflicting && intent.held_mask != 0 &&
                held_wasd(input) == intent.held_mask) {
                cancel_active(false, "masked_direction_resolved", false, false, false, true, true);
                target_consumed = false;
                continue;
            }
            // 仅屏蔽没有制动完成资格；真实方向键全松后清理屏蔽，交回原地几何扳机。
            if (active_id && independent && masked_hold && self.manual_fire_id.load() == 0 &&
                step.input_ok && step.events_ok && intent.input_continuous && intent.epoch == active_input_epoch &&
                intent.held_mask == 0 && held_wasd(input) == 0) {
                cancel_active(false, "masked_directions_released", true);
                target_consumed = false;
            }
            if (step.latched_fault) {
                clear_cycle_state();
                report_block();
                std::unique_lock<std::mutex> lock(self.mutex);
                self.wake.wait_for(lock, std::chrono::milliseconds(1));
                continue;
            }
            if (self.config.corrected_cycle_timing && self.config.cycle_enabled) {
                Clock::time_point up{}, next{};
                std::uint64_t generation = 0;
                {
                    std::lock_guard lock(self.mutex);
                    if (self.stationary_up != Clock::time_point{}) {
                        const bool ready = !active_id && !debt && !self.pending_id && !target_consumed &&
                            cycle_phase == CyclePhase::NONE && step.request_eligible && !step.latched_fault &&
                            step.events_ok && intent.input_continuous && !intent.conflicting &&
                            self.stationary_generation == self.cancel_generation.load() &&
                            self.stationary_cursor.epoch == cursor.epoch && self.stationary_cursor.sequence == step.before_batch &&
                            !input.virtual_keys[1] && !self.state.cleanup_unknown && Clock::now() < self.stationary_next;
                        if (ready && step.clean_first_edge && (step.edge_mask == 2 || step.edge_mask == 8) &&
                            intent.held_mask == step.edge_mask && held_wasd(input) == step.edge_mask) {
                            up = self.stationary_up; next = self.stationary_next; generation = self.stationary_generation;
                            cycle_tracking_revision = self.tracking_revision;
                        }
                        if (!ready || step.edge_mask || intent.held_mask || held_wasd(input)) self.stationary_up = {};
                        else self.stationary_cursor = cursor;
                    }
                }
                AutoStopCycleTiming timing;
                if (up != Clock::time_point{} && resolve_cycle_timing(step.edge_mask, timing)) {
                    // 物理键已直通，恢复期过早按下不能靠延后计时伪装成站定。退回普通制动。
                    const auto edge = Clock::time_point(std::chrono::duration_cast<Clock::duration>(
                        std::chrono::nanoseconds(step.first_edge_ns)));
                    if (edge >= up + std::chrono::milliseconds(timing.recovery_wait_ms) &&
                        edge <= Clock::now() && edge < next && generation == self.cancel_generation.load()) {
                        cycle_generation = generation; cycle_profile = timing; cycle_dir_mask = step.edge_mask;
                        cycle_first_transition = true; cycle_from_resume = false; cycle_next_shot = next;
                        cycle_deadline = edge + std::chrono::milliseconds(timing.first_move_ms);
                        cycle_phase = CyclePhase::MOVING;
                        std::lock_guard lock(self.mutex);
                        self.state.cycle_phase = cycle_phase; self.state.cycle_moving = true;
                        self.state.cycle_move_ms = timing.first_move_ms; self.state.cycle_counter_ms = timing.first_counter_ms;
                        self.state.cycle_wait_ms = timing.first_delay_ms;
                        self.trigger_idle = false; ++self.trigger_idle_generation;
                    }
                }
            }
            if (handle_cycle_moving(step)) continue;
            if (!active_id && cycle_phase == CyclePhase::NONE) handle_new_request(step);
            if (active_id && (active_mode() == AutoStopRunMode::CORRECTED_CYCLE &&
                (cycle_phase == CyclePhase::COUNTER || cycle_phase == CyclePhase::ZERO_WAIT))) {
                handle_cycle_counter_wait();
                continue;
            }
            if (active_id) handle_active_execution(step);
            // 只串行本轮实际后端事务；反向持有与释放后等待期间允许Aim进入。
            release_reservation();
            report_block();
            std::unique_lock<std::mutex> lock(self.mutex);
            const bool idle = step.input_ok && step.events_ok && intent.input_continuous && intent.held_mask == 0 &&
                held_wasd(input) == 0 && !active_id && !self.pending_id && !debt && !self.fault && !self.state.cleanup_unknown &&
                controller.idle_for_trigger(now_ns());
            if (self.trigger_idle != idle) ++self.trigger_idle_generation;
            self.trigger_idle = idle;
            if (self.trigger_idle) self.trigger_idle_cursor = cursor;
            // 初始零ACK生成反向命令后立即重进完整输入/许可检查；Trigger 显式释放通知也可立即唤醒。
            if (!step.hud_followup_ready) {
                const auto wait_epoch = observed_left_release_epoch;
                self.wake.wait_for(lock, std::chrono::milliseconds(1), [&] {
                    return self.stopping.load(std::memory_order_acquire) ||
                        self.left_button_release_epoch.load(std::memory_order_acquire) != wait_epoch;
                });
                observed_left_release_epoch = self.left_button_release_epoch.load(std::memory_order_acquire);
            }
        }
        if (active_id || debt) cancel_active(false, "worker_stopped");
    } catch (...) {
        cancel_active(true, "worker_exception");
    }
    self.mouse->set_wasd_event_subscription(false);
    release_reservation();
    emit(AutoStopExecutionKind::WORKER_STOPPED);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.running = false;
    self.pending_id = 0;
    if (!self.fault) self.state.status = AutoStopStatus::DISABLED;
}

void AutoStopWorker::Impl::run() noexcept {
    RunContext context(*this);
    context.run_loop();
}
