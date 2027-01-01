#include "trigger/trigger_worker.h"
#include "common/timing.h"
#include "log/log.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <algorithm>
#include <array>
#include <limits>

class TriggerWorker::Impl {
public:
    std::shared_ptr<IMouseController> mouse;
    std::shared_ptr<AutoStopOutputArbiter> arbiter;
    std::function<bool()> permission, focused;
    std::function<std::uint64_t()> next_id;
    std::function<bool(std::uint64_t)> request_stop;
    std::function<void(std::uint64_t)> cancel_stop;
    std::function<TriggerContext()> context;
    std::function<std::uint64_t()> estimated_stop;
    std::function<bool(const InputSnapshot&)> stop_idle;
    std::function<bool()> speed_gate;
    std::function<void(TriggerTime, TriggerTime, const TriggerContext&)> stationary_up;
    std::function<void()> on_left_button_released;
    bool stationary_down = false;
    TriggerTime next_deadline{};
    // 只在本次LEFT UP确认后通知键盘owner归还；绝不由扳机线程直接操作WASD。
    std::function<void(std::uint64_t, TriggerTime)> resume_movement;
    std::function<bool(std::uint64_t)> retain_manual_stop;
    std::uint64_t manual_stop_id = 0;
    std::uint64_t cycle_stop_id = 0, consumed_cycle_stop_id = 0;
    TriggerTime cycle_next_down{};
    TriggerConfig config;
    TriggerController controller;
    std::atomic<std::shared_ptr<const TriggerObservation>> latest;
    std::shared_ptr<const TriggerObservation> evaluated_observation;
    std::optional<TriggerDecision> deferred_down;
    std::atomic<bool> stopping{false}, canceled{false};
    mutable std::mutex mutex;
    // 发布不与执行日志复制争锁。状态先原子发布，再与检查谓词、进入等待的窗口同步。
    std::mutex wait_mutex;
    std::condition_variable wake;
    void notify_worker() noexcept {
        std::lock_guard lock(wait_mutex);
        wake.notify_one();
    }
    std::thread thread;
    TriggerSnapshot state;
    TriggerFiringSignal firing;
    std::uint64_t reserved_stop_id = 0, deferred_cancel_id = 0;
    unsigned cleanup_attempts = 0;
    TriggerTime cleanup_due{}, cleanup_deadline{};
    bool cleanup_active = false, cleanup_exhausted = false;
    std::array<TriggerExecutionEvent, 2048> events{};
    std::size_t event_begin = 0, event_count = 0;
    std::uint64_t event_sequence = 0, dropped_count = 0;
    int cleanup_budget_ms = 1000;
    void record(TriggerExecutionEvent event) {
        std::lock_guard lock(mutex);
        if (event_sequence == std::numeric_limits<std::uint64_t>::max()) {
            if (dropped_count != std::numeric_limits<std::uint64_t>::max()) ++dropped_count;
            return;
        }
        event.sequence = ++event_sequence;
        if (event_count == events.size()) {
            event_begin = (event_begin + 1) % events.size();
            --event_count;
            if (dropped_count != std::numeric_limits<std::uint64_t>::max()) ++dropped_count;
        }
        events[(event_begin + event_count++) % events.size()] = event;
    }
    void begin_cleanup(TriggerTime now) {
        if (cleanup_active) return;
        cleanup_active = true;
        cleanup_exhausted = false;
        cleanup_attempts = 0;
        cleanup_due = now;
        cleanup_deadline = now + std::chrono::milliseconds(cleanup_budget_ms);
    }
    void check_cleanup_budget(TriggerTime now) {
        if (!cleanup_active || cleanup_exhausted ||
            (cleanup_attempts < 3 && now < cleanup_deadline)) return;
        cleanup_exhausted = true;
        arbiter->latch_output_fault();
        TriggerExecutionEvent event;
        event.snapshot = controller.snapshot();
        event.snapshot.faulted = true;
        event.snapshot.phase = TriggerPhase::FAULT;
        event.snapshot.reason = TriggerReason::UNKNOWN_RECEIPT;
        event.rejection_reason = cleanup_attempts >= 3 ? "cleanup_attempts_exhausted" : "cleanup_deadline_expired";
        event.observed_at = now;
        record(event);
    }
    TriggerPermit permit(bool allocate_stop_id = false) {
        TriggerPermit p;
        InputSnapshot input;
        const bool polled = mouse->poll_input(input);
        p.enabled = config.enabled && !stopping.load();
        p.healthy = polled && input.state_valid && input.status == InputMonitorStatus::READY;
        p.held = config.hold_virtual_key > 0 && input.virtual_keys[config.hold_virtual_key];
        p.physical_left_down = input.virtual_keys[1];
        p.armed = permission() && !stopping.load();
        p.focused = focused();
        p.speed_gate_allow = config.calibrated_speed_allow ? (speed_gate && speed_gate()) : true;
        if (context) p.context = context();
        const auto current = controller.snapshot();
        if (config.require_stop && config.allow_estimated_stop && estimated_stop) {
            p.estimated_stop_request_id = estimated_stop();
            p.stop_estimated_qualified = p.estimated_stop_request_id != 0 &&
                (!resume_movement || p.estimated_stop_request_id != consumed_cycle_stop_id);
            // 原地无需独立急停编号；由键盘owner确认松键事实已消费且制动/清理均结束。
            // 冲锋枪/霰弹枪/机枪跑打：目标有效即可直接开火，不等待急停。
            const bool run_and_gun = p.context.weapon_class == weapon::WeaponClass::SMG ||
                p.context.weapon_class == weapon::WeaponClass::SHOTGUN ||
                p.context.weapon_class == weapon::WeaponClass::HEAVY;
            p.stop_not_needed = p.healthy && p.estimated_stop_request_id == 0 &&
                (run_and_gun || ((!input.virtual_keys['W'] && !input.virtual_keys['A'] &&
                    !input.virtual_keys['S'] && !input.virtual_keys['D']) && stop_idle && stop_idle(input)));
        }
        if (allocate_stop_id && config.require_stop && !config.allow_estimated_stop && current.region != TriggerRegion::NONE &&
            current.stop_request_id == 0 && reserved_stop_id == 0 && p.enabled && p.healthy &&
            p.held && p.armed && p.focused && !p.physical_left_down && !current.faulted)
            reserved_stop_id = next_id();
        p.next_stop_request_id = reserved_stop_id;
        // 估计与观察分别传递；估计策略不占用显式急停租约。
        return p;
    }
    bool observation_still_current(const TriggerDecision& decision, TriggerTime now) {
        const auto value = latest.load();
        if (!value || value != evaluated_observation || !value->valid || !value->timing_valid || value->observed_at == TriggerTime{} ||
            value->observed_at > now || value->uncertainty.count() < 0 ||
            value->epoch != decision.snapshot.observation_epoch ||
            value->sequence != decision.snapshot.observation_sequence) return false;
        const auto age_limit = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::milliseconds(config.max_observation_age_ms));
        return value->uncertainty < age_limit && now - value->observed_at < age_limit - value->uncertainty;
    }
    void execute(TriggerDecision decision) {
        next_deadline = decision.next_deadline;
        for (int chain = 0; chain < 4; ++chain) {
            next_deadline = decision.next_deadline;
            // 待发DOWN从未接触后端；撤销它不能伪造UP，也不能启动实际按钮清理预算。
            if (decision.button_action == TriggerButtonAction::UP && deferred_down &&
                controller.withdraw_unsent(deferred_down->command_id, TriggerClock::now())) {
                TriggerExecutionEvent withdrawn;
                withdrawn.snapshot = deferred_down->snapshot;
                withdrawn.button_action = TriggerButtonAction::DOWN;
                withdrawn.receipt_status = TriggerReceiptStatus::NOT_SENT;
                withdrawn.rejection_reason = "deferred_down_canceled";
                withdrawn.planned_at = withdrawn.observed_at = TriggerClock::now();
                record(withdrawn);
                deferred_down.reset();
                decision.button_action = TriggerButtonAction::NONE;
                decision.snapshot = controller.snapshot();
            }
            TriggerExecutionEvent event;
            event.snapshot = decision.snapshot;
            event.button_action = decision.button_action;
            event.stop_action = decision.stop_action;
            event.stop_request_id = decision.stop_request_id;
            // 诊断采样：执行时刻的许可键与公共许可，不参与任何决策。
            const auto diagnostic_permit = permit();
            event.activation_held = diagnostic_permit.held;
            event.permit_healthy = diagnostic_permit.healthy;
            event.permit_armed = diagnostic_permit.armed;
            event.permit_focused = diagnostic_permit.focused;
            event.planned_at = TriggerClock::now();
            if (evaluated_observation) event.source_observed_at = evaluated_observation->observed_at;
            if (decision.stop_action == TriggerStopAction::REQUEST) {
                reserved_stop_id = 0;
                if (!request_stop(decision.stop_request_id)) {
                    event.rejection_reason = "stop_request_rejected";
                    event.observed_at = TriggerClock::now(); record(event);
                    decision = controller.cancel(TriggerReason::STOP_UNVERIFIED, event.observed_at);
                    continue;
                }
            } else if (decision.stop_action == TriggerStopAction::CANCEL) {
                // 先确认左键归零，再通知急停归还；未知释放只留下lease负责兜底。
                if (decision.snapshot.button_may_be_down) deferred_cancel_id = decision.stop_request_id;
                else cancel_stop(decision.stop_request_id);
            }
            if (decision.button_action == TriggerButtonAction::NONE) {
                bool changed;
                { std::lock_guard lock(mutex); changed = decision.snapshot.reason != state.reason ||
                    decision.snapshot.phase != state.phase || decision.snapshot.command_id != state.command_id; }
                if (changed || decision.stop_action != TriggerStopAction::NONE) {
                    event.observed_at = TriggerClock::now(); record(event);
                }
                break;
            }
            const bool down = decision.button_action == TriggerButtonAction::DOWN;
            if (!down) {
                begin_cleanup(event.planned_at);
                check_cleanup_budget(event.planned_at);
                if (cleanup_exhausted || event.planned_at < cleanup_due) break;
            }
            OutputArbiterRejection rejection = OutputArbiterRejection::NONE;
            // DOWN 有限等待正在发送的短 Aim 事务（典型 <1ms），避免 0ms 撞锁退入 deferred_down 延迟或被新帧撤单；
            // 若在途有辅助键盘动作（auxiliary_pending），enter_aim_until 会让位并在超时后按原逻辑处理。
            auto lock = [&]() {
                if (down) {
                    return arbiter->enter_aim_until(event.planned_at + std::chrono::milliseconds(3),
                        &rejection, OutputArbiterSource::TRIGGER);
                }
                const auto remaining = cleanup_deadline > event.planned_at
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(cleanup_deadline - event.planned_at)
                    : std::chrono::milliseconds(1);
                const auto bounded = std::clamp(
                    std::chrono::milliseconds(remaining.count() / 4),
                    std::chrono::milliseconds(1),
                    std::chrono::milliseconds(50));
                return arbiter->try_enter_cleanup(bounded);
            }();
            if (down && !lock.owns_lock() && (rejection == OutputArbiterRejection::LOCK_BUSY ||
                rejection == OutputArbiterRejection::AUXILIARY_PENDING)) {
                if (!deferred_down) {
                    event.rejection_reason = rejection == OutputArbiterRejection::LOCK_BUSY ?
                        "arbiter_lock_busy" : "arbiter_auxiliary_pending";
                    event.observed_at = TriggerClock::now();
                    event.receipt_status = TriggerReceiptStatus::NOT_SENT;
                    record(event);
                }
                deferred_down = decision;
                break;
            }
            if (down) deferred_down.reset();
            TriggerReceipt receipt;
            receipt.command_id = decision.command_id;
            receipt.action = decision.button_action;
            receipt.status = TriggerReceiptStatus::NOT_SENT;
            bool context_changed = false;
            std::optional<TriggerPermit> rejected_permit;
            event.rejection_reason = "arbiter_unavailable";
            if (rejection == OutputArbiterRejection::LOCK_BUSY) event.rejection_reason = "arbiter_lock_busy";
            else if (rejection == OutputArbiterRejection::AUXILIARY_PENDING) event.rejection_reason = "arbiter_auxiliary_pending";
            else if (rejection == OutputArbiterRejection::OUTPUT_FAULT) event.rejection_reason = "arbiter_output_fault";
            if (lock.owns_lock()) {
                const auto check_at = TriggerClock::now();
                bool eligible = !down && check_at < cleanup_deadline;
                if (down) {
                    const auto fresh = permit();
                    const auto revalidated_at = TriggerClock::now();
                    const auto& decided_context = decision.snapshot.context;
                    const bool timing_valid = config.fire_mode != TriggerFireMode::SINGLE ||
                        (fresh.context.timing_required == decided_context.timing_required &&
                         (!fresh.context.timing_required || (fresh.context.timing_valid && decided_context.timing_valid &&
                          fresh.context.generation == decided_context.generation &&
                          fresh.context.shot_hold_ms == decided_context.shot_hold_ms &&
                          fresh.context.fire_interval_ms == decided_context.fire_interval_ms)));
                    const bool team_valid = fresh.context.team_filter_required == decided_context.team_filter_required &&
                        (!fresh.context.team_filter_required || (fresh.context.team_filter_valid &&
                         decided_context.team_filter_valid && fresh.context.team_epoch != 0 &&
                         fresh.context.team_epoch == decided_context.team_epoch && evaluated_observation &&
                         evaluated_observation->team_epoch == fresh.context.team_epoch));
                    const bool context_valid = team_valid &&
                        fresh.context.source_context_epoch == decided_context.source_context_epoch &&
                        fresh.context.required == decided_context.required &&
                        timing_valid &&
                        (!fresh.context.required || (fresh.context.valid && decided_context.valid &&
                            fresh.context.generation != 0 && fresh.context.generation == decided_context.generation &&
                            fresh.context.trust_generation == decided_context.trust_generation &&
                            fresh.context.session_trusted == decided_context.session_trusted));
                    context_changed = !context_valid;
                    if (context_changed || !fresh.enabled || !fresh.healthy || !fresh.armed ||
                        !fresh.focused || fresh.physical_left_down || !fresh.held ||
                        (config.calibrated_speed_allow && !fresh.speed_gate_allow)) rejected_permit = fresh;
                    const bool stop_valid = !config.require_stop || (config.allow_estimated_stop ?
                        (decision.snapshot.stop_not_needed ? fresh.stop_not_needed :
                         (fresh.stop_estimated_qualified && fresh.estimated_stop_request_id != 0 &&
                          fresh.estimated_stop_request_id == decision.snapshot.estimated_stop_request_id)) :
                        (fresh.stop_observed_qualified &&
                        fresh.stop_request_id == decision.snapshot.stop_request_id &&
                        fresh.stop_observation_epoch == decision.snapshot.observation_epoch &&
                        fresh.stop_expires_at > revalidated_at && fresh.stop_release_deadline > revalidated_at));
                    const bool speed_gate_valid = !config.calibrated_speed_allow || fresh.speed_gate_allow;
                    eligible = config.fire_enabled && fresh.enabled && fresh.armed && fresh.healthy && fresh.held && fresh.focused &&
                        !fresh.physical_left_down && !canceled.load() && !stopping.load() &&
                        context_valid && stop_valid && speed_gate_valid &&
                        observation_still_current(decision, revalidated_at);
                    event.rejection_reason = !config.fire_enabled ? "fire_disabled" : !context_valid ? "context_changed" :
                        !stop_valid ? "stop_unverified" : !speed_gate_valid ? "speed_gate" :
                        "permission_or_observation_changed";
                } else event.rejection_reason = "cleanup_deadline_expired";
                if (eligible) {
                    event.backend_called = true;
                    event.call_started_at = TriggerClock::now();
                    receipt.submitted_at = event.call_started_at;
                    if (!down) ++cleanup_attempts;
                    const auto result = mouse->set_left_button(down);
                    event.observed_at = TriggerClock::now();
                    event.backend_completed_at = result.backend_completed_at;
                    event.protocol_ack_received_at = result.protocol_ack_received_at;
                    receipt.protocol_ack_received_at = result.protocol_ack_received_at;
                    const bool valid_time = result.backend_completed_at != TriggerTime{} &&
                        result.backend_completed_at >= event.call_started_at && result.backend_completed_at <= event.observed_at &&
                        result.protocol_ack_received_at != TriggerTime{} &&
                        result.protocol_ack_received_at >= event.call_started_at &&
                        result.protocol_ack_received_at <= result.backend_completed_at;
                    receipt.status = result.disposition == ButtonDisposition::ACKNOWLEDGED && valid_time
                        ? TriggerReceiptStatus::ACKNOWLEDGED
                        : result.disposition == ButtonDisposition::ACKNOWLEDGED ||
                          result.disposition == ButtonDisposition::APPLICATION_UNKNOWN || result.cleanup_required
                            ? TriggerReceiptStatus::UNKNOWN : TriggerReceiptStatus::NOT_SENT;
                    event.rejection_reason = receipt.status == TriggerReceiptStatus::ACKNOWLEDGED ? "none" :
                        result.disposition == ButtonDisposition::ACKNOWLEDGED && !valid_time ? "invalid_receipt_time" :
                        receipt.status == TriggerReceiptStatus::UNKNOWN ? "unknown_receipt" : "backend_not_sent";
                    receipt.completed_at = result.backend_completed_at;
                    if (receipt.status == TriggerReceiptStatus::UNKNOWN) arbiter->latch_output_fault();
                    // 在归还输出门之前发布按钮结果，避免压枪读到已释放的旧DOWN。
                    std::lock_guard state_lock(mutex);
                    if (!down && receipt.status != TriggerReceiptStatus::NOT_SENT) firing.confirmed_down = false;
                    if (down && receipt.status == TriggerReceiptStatus::ACKNOWLEDGED && !stopping.load() && !canceled.load())
                        firing = {true, receipt.command_id, receipt.completed_at, event.call_started_at,
                            event.backend_completed_at, event.protocol_ack_received_at, event.observed_at,
                            std::chrono::duration_cast<std::chrono::nanoseconds>(event.backend_completed_at - event.call_started_at)};
                }
                lock.unlock();
            }
            if (event.observed_at == TriggerTime{}) event.observed_at = TriggerClock::now();
            // 未调用/明确未发送只有本机拒绝时刻；绝不补造成功后端时间。
            if (receipt.status == TriggerReceiptStatus::NOT_SENT) receipt.completed_at = event.observed_at;
            event.receipt_status = receipt.status;
            record(event);
            if (down && receipt.status == TriggerReceiptStatus::ACKNOWLEDGED) {
                const auto& timing = event.snapshot.firing_context;
                const int effective_interval = timing.timing_required ? timing.fire_interval_ms : config.shot_interval_ms;
                const int effective_hold = timing.timing_required ? timing.shot_hold_ms : config.press_duration_ms;
                const auto rtt_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    event.backend_completed_at - event.call_started_at).count();
                LOG_INFO("trigger", "开火DOWN确认：cmd={}，武器={}，间隔={}ms，按住={}ms，急停请求={}，静止={}，rtt={}us",
                    receipt.command_id,
                    timing.timing_weapon_id.empty() ? "unknown" : timing.timing_weapon_id,
                    effective_interval, effective_hold,
                    event.snapshot.estimated_stop_request_id,
                    event.snapshot.stop_not_needed, rtt_us);
            }
            if (resume_movement && down && receipt.status == TriggerReceiptStatus::ACKNOWLEDGED) {
                cycle_stop_id = event.snapshot.estimated_stop_request_id;
                stationary_down = config.cycle_resume_each_shot && !cycle_stop_id && event.snapshot.stop_not_needed;
                const auto& timing = event.snapshot.firing_context;
                cycle_next_down = receipt.submitted_at + std::chrono::milliseconds(
                    timing.timing_required ? timing.fire_interval_ms : config.shot_interval_ms);
            }
            decision = controller.acknowledge(receipt, event.observed_at);
            if (rejected_permit) {
                reserved_stop_id = 0;
                // 使用造成拒绝的那份快照，短暂信任断点不能被二次采样吞掉。
                auto cancellation = controller.tick(*rejected_permit, event.observed_at);
                // NOT_SENT 已清按钮责任，但其返回的急停 CANCEL 仍须执行，不能被新取消覆盖。
                if (cancellation.stop_action == TriggerStopAction::NONE) {
                    cancellation.stop_action = decision.stop_action;
                    cancellation.stop_request_id = decision.stop_request_id;
                }
                decision = cancellation;
            }
            if (!down) {
                cleanup_due = event.observed_at + std::chrono::milliseconds(2);
                if (receipt.status == TriggerReceiptStatus::ACKNOWLEDGED) {
                    cleanup_active = false;
                    if (config.random_timing_enabled) {
                        // UP确认后立即归还方向；只把下一次制动的最早时间
                        // 对齐到本发已锁存的松开间隔，不改HUD制动或清理时序。
                        cycle_next_down = std::max(cycle_next_down,
                            receipt.completed_at + std::chrono::milliseconds(
                                event.snapshot.sampled_release_interval_ms));
                    }
                    if (stationary_down) {
                        stationary_down = false;
                        const auto& shot = event.snapshot.firing_context;
                        if (stationary_up && event.snapshot.reason == TriggerReason::RELEASED &&
                            event.snapshot.firing_context_available && shot.required && shot.valid &&
                            shot.timing_required && shot.timing_valid && shot.session_trusted && shot.trust_generation &&
                            (shot.weapon_class == weapon::WeaponClass::RIFLE || shot.weapon_class == weapon::WeaponClass::PISTOL)) {
                            const auto fresh = permit();
                            const auto& current = fresh.context;
                            if (fresh.enabled && fresh.healthy && fresh.armed && fresh.held && fresh.focused &&
                                !fresh.physical_left_down && fresh.stop_not_needed && fresh.speed_gate_allow &&
                                current.required && current.valid && current.session_trusted &&
                                current.generation == shot.generation && current.trust_generation == shot.trust_generation &&
                                current.source_context_epoch == shot.source_context_epoch &&
                                current.team_filter_required == shot.team_filter_required &&
                                (!current.team_filter_required || (current.team_filter_valid && current.team_epoch == shot.team_epoch)) &&
                                current.timing_weapon_id == shot.timing_weapon_id && !controller.snapshot().faulted &&
                                !stopping.load() && !canceled.load())
                                stationary_up(receipt.completed_at, cycle_next_down, shot);
                        }
                    }
                    if (resume_movement && cycle_stop_id) {
                        const auto id = cycle_stop_id;
                        cycle_stop_id = 0;
                        consumed_cycle_stop_id = id;
                        const auto fresh = permit();
                        const auto& firing_context = event.snapshot.firing_context;
                        const bool same_context = fresh.context.source_context_epoch == firing_context.source_context_epoch &&
                            fresh.context.required == firing_context.required &&
                            (!fresh.context.required || (fresh.context.valid && firing_context.valid &&
                                fresh.context.generation == firing_context.generation));
                        // 候选丢失或变化只中止本发：确认UP且会话仍安全后归还移动，下一发重新取得候选和急停资格。
                        // 显式取消、失焦和未知回执仍撤销；图像局部失效不越权归还独立急停。
                        const bool recoverable = event.snapshot.reason == TriggerReason::RELEASED ||
                            event.snapshot.reason == TriggerReason::NO_CANDIDATE ||
                            event.snapshot.reason == TriggerReason::TARGET_CHANGED;
                        const bool session_safe = fresh.enabled && fresh.healthy && fresh.armed &&
                            fresh.focused && same_context && !stopping.load() && !canceled.load() &&
                            !controller.snapshot().faulted;
                        const bool observation_released = event.snapshot.reason == TriggerReason::INVALID_OBSERVATION ||
                            event.snapshot.reason == TriggerReason::TIMING_UNAVAILABLE ||
                            event.snapshot.reason == TriggerReason::STALE ||
                            event.snapshot.reason == TriggerReason::TARGET_CHANGED;
                        const bool manual_retained = retain_manual_stop && fresh.enabled && fresh.healthy &&
                            fresh.armed && fresh.focused && fresh.physical_left_down && same_context &&
                            !stopping.load() && !canceled.load() && !controller.snapshot().faulted && retain_manual_stop(id);
                        // 普通循环的两把点射步枪在本发 UP 确认后归还方向，下一发仍需新急停和原冷却。
                        const auto weapon_id = firing_context.timing_weapon_id;
                        const bool per_shot_rifle = weapon_id == "ak47" || weapon_id == "m4a1_s";
                        const bool burst_retain = !config.cycle_resume_each_shot && !per_shot_rifle &&
                            firing_context.timing_required && firing_context.fire_interval_ms > 0 &&
                            firing_context.fire_interval_ms <= 400;
                        if (manual_retained) manual_stop_id = id;
                        else if (burst_retain && session_safe && fresh.held && !fresh.physical_left_down &&
                            fresh.estimated_stop_request_id == id) {
                            consumed_cycle_stop_id = 0;
                            LOG_INFO("trigger", "请求{}软件UP已确认，自动武器复用同一急停，武器={}，间隔={}ms",
                                id, weapon_id.empty() ? "unknown" : weapon_id, firing_context.fire_interval_ms);
                        }
                        else if (recoverable && fresh.enabled && fresh.healthy &&
                            fresh.armed && fresh.held && fresh.focused && !fresh.physical_left_down && same_context &&
                            !stopping.load() && !canceled.load() && !controller.snapshot().faulted)
                            resume_movement(id, cycle_next_down);
                        else if (session_safe && fresh.held && fresh.estimated_stop_request_id == id &&
                            ((retain_manual_stop && fresh.physical_left_down) || observation_released)) {
                            // 扳机只清理本发LEFT；局部图像撤销或人工保持未获准不能取消仍按住的独立键盘owner。
                            // 不伪造人工锁存。新有效帧可重新使用原资格，所有者仍独立处理松键和安全撤销。
                            if (observation_released && !fresh.physical_left_down) consumed_cycle_stop_id = 0;
                            LOG_INFO("trigger", "请求{}软件UP已确认，保留按住急停，武器={}，扳机原因={}，人工左键={}",
                                id, weapon_id.empty() ? "unknown" : weapon_id,
                                TriggerReasonName(event.snapshot.reason), fresh.physical_left_down);
                        } else {
                            LOG_INFO("trigger", "请求{}软件UP已确认，取消急停，武器={}，扳机原因={}，公共许可={}，允许键={}，人工左键={}",
                                id, weapon_id.empty() ? "unknown" : weapon_id,
                                TriggerReasonName(event.snapshot.reason), session_safe, fresh.held, fresh.physical_left_down);
                            cancel_stop(id);
                        }
                    }
                    if (deferred_cancel_id) { cancel_stop(deferred_cancel_id); deferred_cancel_id = 0; }
                    if (on_left_button_released) on_left_button_released();
                } else check_cleanup_budget(event.observed_at);
            }
        }
        auto next = controller.snapshot();
        if (cleanup_exhausted) { next.faulted = true; next.phase = TriggerPhase::FAULT; next.reason = TriggerReason::UNKNOWN_RECEIPT; }
        std::lock_guard lock(mutex);
        state = next;
    }
    void finish_cleanup() {
        if (manual_stop_id) { cancel_stop(manual_stop_id); manual_stop_id = 0; }
        // 停止/异常是一次独立的最终清理阶段，允许恢复运行阶段已耗尽的债务。
        // 三条路径共用execute；阶段内只有真实后端调用计数，截止时间不续期。
        cleanup_active = false;
        begin_cleanup(TriggerClock::now());
        execute(controller.cancel(TriggerReason::CANCELED, TriggerClock::now()));
        if (!controller.snapshot().button_may_be_down && !mouse->left_button_cleanup_required()) {
            cleanup_active = false;
            return;
        }
        while (controller.snapshot().button_may_be_down || mouse->left_button_cleanup_required()) {
            check_cleanup_budget(TriggerClock::now());
            if (cleanup_exhausted) break;
            const auto pending = controller.snapshot();
            TriggerDecision retry;
            retry.button_action = TriggerButtonAction::UP;
            retry.command_id = pending.command_id;
            retry.snapshot = pending;
            execute(retry);
            if (controller.snapshot().button_may_be_down || mouse->left_button_cleanup_required()) {
                std::unique_lock lock(wait_mutex);
                wake.wait_until(lock, std::min(cleanup_due, cleanup_deadline));
            }
        }
        if (controller.snapshot().button_may_be_down || mouse->left_button_cleanup_required()) {
            arbiter->latch_output_fault();
            std::lock_guard lock(mutex);
            state.faulted = true; state.button_may_be_down = true;
            state.phase = TriggerPhase::FAULT; state.reason = TriggerReason::UNKNOWN_RECEIPT;
        }
    }
    void run() noexcept {
        xen::common::timing::ScopedTimerResolution timer_resolution(true);
        try {
            std::shared_ptr<const TriggerObservation> consumed;
            while (!stopping.load()) {
                if (canceled.exchange(false)) {
                    if (manual_stop_id) { cancel_stop(manual_stop_id); manual_stop_id = 0; }
                    reserved_stop_id = 0;
                    execute(controller.cancel(TriggerReason::CANCELED, TriggerClock::now()));
                }
                auto observation = latest.load();
                const auto p = permit(true);
                if (manual_stop_id && p.healthy && !p.physical_left_down) {
                    // 人工点按结束：交还自动扳机并允许复用当前保持急停，不再要求松开允许键。
                    manual_stop_id = 0;
                    consumed_cycle_stop_id = 0;
                }
                if (retain_manual_stop && config.require_stop && config.allow_estimated_stop &&
                    p.healthy && p.armed && p.focused && p.physical_left_down &&
                    (!p.context.required || p.context.valid)) {
                    const auto id = cycle_stop_id ? cycle_stop_id : p.estimated_stop_request_id;
                    if (id && id != manual_stop_id && retain_manual_stop(id)) {
                        // 急停所有权交给人工保持；清理软件左键不再归还移动。
                        manual_stop_id = id; consumed_cycle_stop_id = id; cycle_stop_id = 0;
                    }
                }
                // 先取得并发发布的观测与许可，再取决策时间；旧now可能早于刚发布的健康观测。
                const auto now = TriggerClock::now();
                if (observation && observation != consumed) {
                    evaluated_observation = observation;
                    execute(controller.observe(*observation, p, now));
                    consumed = std::move(observation);
                } else execute(controller.tick(p, now));
                if (deferred_down) {
                    const auto pending = controller.snapshot();
                    if (pending.phase == TriggerPhase::DOWN_PENDING &&
                        pending.command_id == deferred_down->command_id) {
                        auto retry = *deferred_down;
                        retry.snapshot = pending;
                        execute(retry);
                    }
                }
                const auto current = controller.snapshot();
                check_cleanup_budget(TriggerClock::now());
                if (current.faulted && current.button_may_be_down && !cleanup_exhausted &&
                    TriggerClock::now() >= cleanup_due) {
                    TriggerDecision retry;
                    retry.button_action = TriggerButtonAction::UP;
                    retry.command_id = current.command_id;
                    retry.snapshot = current;
                    execute(retry);
                }
                // 复验期间换帧时旧命令仍按 NOT_SENT 收尾，下一轮完整重判最新帧。
                // 没有新帧时保留轮询，以处理外部输入、冷却和清理期限。
                std::unique_lock lock(wait_mutex);
                const auto wait_now = TriggerClock::now();
                auto wakeup = wait_now + std::chrono::milliseconds(2);
                if (next_deadline != TriggerTime{} && next_deadline < wakeup) {
                    wakeup = next_deadline > wait_now ? next_deadline : wait_now;
                }
                if (wakeup > wait_now) {
                    wake.wait_until(lock, wakeup, [&] {
                        if (stopping.load() || canceled.load()) return true;
                        const auto pending = latest.load();
                        return pending && pending != consumed;
                    });
                }
            }
            finish_cleanup();
        } catch (...) {
            arbiter->latch_output_fault();
            try { finish_cleanup(); } catch (...) {}
            std::lock_guard state_lock(mutex);
            firing.confirmed_down = false;
            state.faulted = true;
            state.phase = TriggerPhase::FAULT;
            state.reason = TriggerReason::UNKNOWN_RECEIPT;
        }
    }
};

TriggerWorker::TriggerWorker(std::shared_ptr<IMouseController> mouse,
    std::shared_ptr<AutoStopOutputArbiter> arbiter, std::function<bool()> permission,
    std::function<bool()> focused, std::function<std::uint64_t()> next_stop_id,
    std::function<bool(std::uint64_t)> request_stop, std::function<void(std::uint64_t)> cancel_stop,
    std::function<TriggerContext()> context, std::function<std::uint64_t()> estimated_stop,
    std::function<void(std::uint64_t, TriggerTime)> resume_movement,
    std::function<bool(std::uint64_t)> retain_manual_stop,
    std::function<bool(const InputSnapshot&)> stop_idle,
    std::function<bool()> speed_gate,
    std::function<void(TriggerTime, TriggerTime, const TriggerContext&)> stationary_up,
    std::function<void()> on_left_button_released)
    : impl_(std::make_unique<Impl>()) {
    impl_->mouse = std::move(mouse); impl_->arbiter = std::move(arbiter);
    impl_->permission = std::move(permission); impl_->focused = std::move(focused);
    impl_->next_id = std::move(next_stop_id); impl_->request_stop = std::move(request_stop);
    impl_->cancel_stop = std::move(cancel_stop);
    impl_->context = std::move(context);
    impl_->estimated_stop = std::move(estimated_stop);
    impl_->resume_movement = std::move(resume_movement);
    impl_->retain_manual_stop = std::move(retain_manual_stop);
    impl_->stop_idle = std::move(stop_idle);
    impl_->speed_gate = std::move(speed_gate);
    impl_->stationary_up = std::move(stationary_up);
    impl_->on_left_button_released = std::move(on_left_button_released);
}
TriggerWorker::~TriggerWorker() { stop(); }
bool TriggerWorker::start(const TriggerConfig& config, int cleanup_budget_ms) noexcept {
    try {
        if (impl_->thread.joinable() || !impl_->mouse || !impl_->arbiter ||
            !impl_->permission || !impl_->focused || !impl_->next_id || !impl_->request_stop || !impl_->cancel_stop ||
            (config.calibrated_speed_allow && !impl_->speed_gate) ||
            !impl_->mouse->supports_left_button() || impl_->mouse->left_button_faulted() ||
            impl_->mouse->left_button_cleanup_required() || cleanup_budget_ms <= 0 || cleanup_budget_ms > 5000 ||
            (impl_->resume_movement && (!config.require_stop || !config.allow_estimated_stop ||
                config.fire_mode != TriggerFireMode::SINGLE)) ||
            !impl_->controller.configure(config)) return false;
        impl_->config = config;
        impl_->cleanup_budget_ms = cleanup_budget_ms;
        impl_->stopping.store(false);
        impl_->latest.store({}); impl_->canceled.store(false);
        impl_->evaluated_observation.reset();
        impl_->reserved_stop_id = 0; impl_->cleanup_attempts = 0;
        impl_->stationary_down = false;
        impl_->cycle_stop_id = impl_->consumed_cycle_stop_id = 0; impl_->cycle_next_down = {};
        impl_->cleanup_active = false; impl_->cleanup_exhausted = false;
        impl_->thread = std::thread([this] { impl_->run(); });
        return true;
    } catch (...) { return false; }
}
void TriggerWorker::publish(std::shared_ptr<const TriggerObservation> value) noexcept {
    impl_->latest.store(std::move(value)); impl_->notify_worker();
}
void TriggerWorker::cancel() noexcept {
    impl_->canceled.store(true);
    { std::lock_guard lock(impl_->mutex); impl_->firing.confirmed_down = false; }
    impl_->notify_worker();
}
void TriggerWorker::stop() noexcept {
    impl_->stopping.store(true); impl_->notify_worker();
    if (impl_->thread.joinable()) impl_->thread.join();
}
TriggerFiringSignal TriggerWorker::firing_signal() const noexcept {
    std::lock_guard lock(impl_->mutex);
    auto value = impl_->firing;
    if (impl_->stopping.load() || impl_->canceled.load()) value.confirmed_down = false;
    return value;
}
TriggerSnapshot TriggerWorker::snapshot() const noexcept {
    std::lock_guard lock(impl_->mutex); return impl_->state;
}
TriggerExecutionLog TriggerWorker::execution_log(std::uint64_t after_sequence) const {
    std::lock_guard lock(impl_->mutex);
    TriggerExecutionLog result;
    result.dropped_count = impl_->dropped_count;
    result.events.reserve(impl_->event_count);
    for (std::size_t i = 0; i < impl_->event_count; ++i) {
        const auto& event = impl_->events[(impl_->event_begin + i) % impl_->events.size()];
        if (event.sequence > after_sequence) result.events.push_back(event);
    }
    if (!result.events.empty()) {
        result.first_sequence = result.events.front().sequence;
        result.last_sequence = result.events.back().sequence;
    }
    return result;
}
