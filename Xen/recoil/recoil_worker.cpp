#include "recoil/recoil_worker.h"
#include "recoil/recoil_execution_events.h"
#include "recoil/human_recoil_profile_internal.h"
#include "common/timing.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <array>
#include <limits>
#include <algorithm>
#include <cmath>

class RecoilWorker::Impl {
public:
    std::shared_ptr<IMouseController> mouse;
    std::shared_ptr<AutoStopOutputArbiter> arbiter;
    std::shared_ptr<MotionLedger> ledger;
    // 混合模式融合追踪：Runtime提交追踪(X/Y)增量，压枪线程在权限校验通过后合并进实际命令并回传回执。
    std::mutex tracking_mutex;
    int tracking_x = 0;
    int tracking_y = 0;
    struct PendingTrackingItem {
        std::uint64_t aim_sequence = 0;
        int dx_counts = 0;
        int dy_counts = 0;
    };
    std::vector<PendingTrackingItem> pending_tracking_items;
    std::vector<RecoilTrackingCompletion> completed_tracking_items;
    void submit_tracking(int dx, int dy, std::uint64_t aim_sequence) noexcept {
        if (dx == 0 && dy == 0) return;
        {
            std::lock_guard<std::mutex> lock(tracking_mutex);
            tracking_x += dx;
            tracking_y += dy;
            if (aim_sequence != 0) {
                if (pending_tracking_items.size() >= 64) {
                    const auto evicted = pending_tracking_items.front();
                    pending_tracking_items.erase(pending_tracking_items.begin());
                    tracking_x -= evicted.dx_counts;
                    tracking_y -= evicted.dy_counts;
                    if (completed_tracking_items.size() >= 128) {
                        completed_tracking_items.erase(completed_tracking_items.begin());
                    }
                    completed_tracking_items.push_back(
                        {evicted.aim_sequence, 0, false, RecoilClock::now(), 0});
                }
                pending_tracking_items.push_back({aim_sequence, dx, dy});
            }
        }
        {
            std::lock_guard<std::mutex> wake_lock(mutex);
            wake.notify_one();
        }
    }
    bool has_pending_tracking() noexcept {
        std::lock_guard<std::mutex> lock(tracking_mutex);
        return tracking_x != 0 || tracking_y != 0;
    }
    std::pair<int, int> take_tracking(std::vector<PendingTrackingItem>& taken) noexcept {
        std::lock_guard<std::mutex> lock(tracking_mutex);
        taken.swap(pending_tracking_items);
        pending_tracking_items.clear();
        return {std::exchange(tracking_x, 0), std::exchange(tracking_y, 0)};
    }
    void publish_tracking_completions(const std::vector<PendingTrackingItem>& items,
                                      bool succeeded, RecoilTime effective_at) noexcept {
        if (items.empty()) return;
        try {
            std::lock_guard<std::mutex> lock(tracking_mutex);
            for (const auto& item : items) {
                if (completed_tracking_items.size() >= 128) {
                    completed_tracking_items.erase(completed_tracking_items.begin());
                }
                completed_tracking_items.push_back(
                    {item.aim_sequence, succeeded ? item.dx_counts : 0, succeeded, effective_at,
                     succeeded ? item.dy_counts : 0});
            }
        } catch (...) {}
    }
    void discard_pending_tracking(RecoilTime at) noexcept {
        std::vector<PendingTrackingItem> dropped;
        (void)take_tracking(dropped);
        publish_tracking_completions(dropped, false, at);
    }
    std::vector<RecoilTrackingCompletion> consume_completed_tracking() noexcept {
        std::lock_guard<std::mutex> lock(tracking_mutex);
        std::vector<RecoilTrackingCompletion> out;
        out.swap(completed_tracking_items);
        return out;
    }
    std::function<RecoilInput()> context;
    std::function<TriggerFiringSignal()> firing;
    RecoilConfig config;
    RecoilController controller;
    recoil::detail::RecoilHumanizer humanizer;
    std::shared_ptr<const RecoilCalibrationPermit> calibration_permit;
    std::unique_ptr<RecoilCalibrationBudget> calibration_budget;
    bool automated_debug_firing = false;
    std::uint64_t automated_firing_id = 0;
    RecoilCalibrationBudgetSnapshot calibration_state;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stopping{false}, canceled{false};
    RecoilSnapshot state;
    std::array<RecoilExecutionRecord,2048> records{};
    std::size_t records_begin = 0, records_count = 0;
    std::uint64_t records_dropped = 0;
    std::array<RecoilExecutionEvent,2048> events{};
    std::size_t events_begin = 0, events_count = 0;
    std::uint64_t event_sequence = 0, events_dropped = 0, last_begun_session = 0;
    bool event_sequence_exhausted = false;
    std::optional<RecoilExecutionEvent> active_batch;
    bool physical_previous = false, physical_crouch_down = false, source_blocked = false;
    double crouch_residual_x = 0.0, crouch_residual_y = 0.0;
    std::uint64_t crouch_residual_session = 0;
    bool manual_restart_pending = false, manual_takeover = false, automatic_firing_seen = false;
    int last_source = 0;
    std::uint64_t last_synthetic_id = 0;
    std::uint64_t sampled_firing_id = 0;
    std::optional<std::int64_t> sampled_firing_uncertainty_ns;
    RecoilTime physical_started{};
    std::uint64_t observed_device_epoch = 0, observed_trust_generation = 0, observed_source_context_epoch = 0;
    bool input_seen = false;
    RecoilInput input(bool output_locked, bool* provisional = nullptr) {
        auto result = context();
        InputSnapshot raw;
        result.healthy = mouse->poll_input(raw) && raw.state_valid && raw.status == InputMonitorStatus::READY &&
            !mouse->left_button_faulted();
        const bool physical = result.healthy && raw.virtual_keys[1];
        if (result.healthy) {
            const int crouch_vk = config.crouch_virtual_key;
            if (crouch_vk == 0x11) {
                physical_crouch_down = raw.virtual_keys[0x11] || raw.virtual_keys[0xA2] || raw.virtual_keys[0xA3];
            } else if (crouch_vk >= 1 && crouch_vk <= 254) {
                physical_crouch_down = raw.virtual_keys[crouch_vk];
            } else {
                physical_crouch_down = false;
            }
        } else {
            physical_crouch_down = false;
        }
        auto synthetic = firing();
        bool source_provisional = false;
        if (mouse->left_button_cleanup_required() && !synthetic.confirmed_down && !automated_debug_firing) {
            if (output_locked) result.healthy = false;
            else {
                // DOWN责任与确认信号分别发布；只有同一输出门内才能判定是否真缺owner。
                OutputArbiterRejection rejection{};
                auto stable = arbiter->try_enter_aim(OutputArbiterSource::RECOIL, &rejection);
                if (stable.owns_lock()) {
                    synthetic = firing();
                    result.healthy = result.healthy && !mouse->left_button_faulted();
                    if (mouse->left_button_cleanup_required() && !synthetic.confirmed_down) result.healthy = false;
                } else if (rejection == OutputArbiterRejection::OUTPUT_FAULT) result.healthy = false;
                else source_provisional = true;
            }
        }
        if (synthetic.confirmed_down && (!synthetic.id || synthetic.started_at==RecoilTime{})) result.healthy=false;
        if (provisional) *provisional = source_provisional;
        if (!result.permission || !result.focused ||
            (!result.profile_conditions_match && result.weapon_block != RecoilWeaponBlock::ORDINARY_UNAVAILABLE) ||
            result.weapon_block == RecoilWeaponBlock::UNTRUSTED ||
            (input_seen && (result.device_epoch != observed_device_epoch ||
                result.weapon_trust_generation != observed_trust_generation ||
                result.source_context_epoch != observed_source_context_epoch))) source_blocked = true;
        observed_device_epoch = result.device_epoch; observed_trust_generation = result.weapon_trust_generation;
        observed_source_context_epoch = result.source_context_epoch;
        input_seen = true;
        if (!result.healthy) source_blocked = true;
        // 未定组合既不能建立来源，也不能伪造完整释放清掉此前撤销；真实上下文撤销仍已锁存。
        if (!source_provisional) {
            if (result.healthy && synthetic.confirmed_down && !physical) automatic_firing_seen = true;
            if (result.healthy && physical && !physical_previous) {
                physical_started = RecoilClock::now();
                // 人工上升沿优先于软件点射；一次接管只请求一次从头起压。
                if (!source_blocked && !calibration_budget && !canceled.load() && !stopping.load() &&
                    (last_source == 2 || synthetic.confirmed_down || automatic_firing_seen)) {
                    manual_restart_pending = true;
                    manual_takeover = true;
                }
                automatic_firing_seen = false;
            }
            // 不可信输入不能伪造释放或新按下；下一次健康快照需完整释放再建立来源。
            if (result.healthy) physical_previous = physical;
            const int source = physical ? 1 : synthetic.confirmed_down ? 2 : 0;
            sampled_firing_id = source == 2 ? synthetic.id : 0;
            sampled_firing_uncertainty_ns.reset();
            if (source == 2 && synthetic.call_started_at != RecoilTime{} &&
                synthetic.backend_completed_at >= synthetic.call_started_at &&
                synthetic.uncertainty.count() >= 0 && synthetic.uncertainty ==
                    synthetic.backend_completed_at - synthetic.call_started_at)
                sampled_firing_uncertainty_ns = synthetic.uncertainty.count();
            if ((source == 2 && last_source == 1) ||
                (source==2 && last_source==2 && synthetic.id!=last_synthetic_id)) source_blocked = true;
            if (result.healthy && result.permission && result.focused && result.profile_conditions_match &&
                !physical && !synthetic.confirmed_down) {
                source_blocked = false; last_source = 0; last_synthetic_id = 0;
                manual_takeover = false; manual_restart_pending = false;
            } else if (source) { last_source = source; if(source==2) last_synthetic_id=synthetic.id; }
        } else if (result.healthy && !physical) physical_previous = false;
        result.enabled = config.enabled && !stopping.load();
        // 未定状态只允许同一已知命令的明确撤销减权，不据此建立新来源或清除锁存。
        const bool prior_command_unreleased = last_source == 2 && synthetic.id != last_synthetic_id;
        result.held = physical || (source_provisional ? prior_command_unreleased : synthetic.confirmed_down);
        result.firing_started_at = physical ? physical_started : synthetic.started_at;
        result.permission = result.permission && !source_blocked && !stopping.load() && !canceled.load();
        if(calibration_budget) {
            // 独立校准保留人工许可；普通压枪不再读取额外保持键。
            if (automated_debug_firing) {
                const bool valid_command = synthetic.id && synthetic.call_started_at != RecoilTime{} &&
                    synthetic.backend_completed_at >= synthetic.call_started_at &&
                    synthetic.started_at == synthetic.backend_completed_at &&
                    synthetic.uncertainty == synthetic.backend_completed_at - synthetic.call_started_at;
                if (physical || (synthetic.confirmed_down && (!valid_command ||
                        (automated_firing_id && automated_firing_id != synthetic.id))))
                    calibration_budget->finish(RecoilCalibrationEnd::CONTEXT);
                if (synthetic.confirmed_down && valid_command && !automated_firing_id)
                    automated_firing_id = synthetic.id;
                result.permission = result.permission && !physical && (!synthetic.confirmed_down || valid_command);
            } else result.permission = result.permission && raw.virtual_keys[calibration_permit->manifest().hold_virtual_key];
            if(result.healthy&&raw.virtual_keys[calibration_permit->manifest().cancel_virtual_key])
                calibration_budget->finish(RecoilCalibrationEnd::CANCELED);
            const bool within_budget=calibration_budget->check_time(RecoilClock::now());
            result.permission=result.permission&&(automated_debug_firing||!synthetic.confirmed_down)&&calibration_permit->matches(result.profile)&&
                within_budget;
        }
        return result;
    }
    void publish_event(RecoilExecutionEvent event) {
        std::lock_guard lock(mutex);
        if(event_sequence==std::numeric_limits<std::uint64_t>::max()) {event_sequence_exhausted=true;return;}
        event.sequence=++event_sequence;
        if(events_count==events.size()) {
            events[events_begin]=std::move(event);events_begin=(events_begin+1)%events.size();
            if(events_dropped!=std::numeric_limits<std::uint64_t>::max())++events_dropped;
        } else {events[(events_begin+events_count)%events.size()]=std::move(event);++events_count;}
    }
    void end_batch(RecoilBatchEndReason reason) {
        crouch_residual_x = 0.0;
        crouch_residual_y = 0.0;
        crouch_residual_session = 0;
        if(!active_batch)return;
        auto event=*active_batch;event.kind=RecoilExecutionEventKind::END;
        event.event_at=RecoilClock::now();event.final=controller.snapshot();event.end_reason=reason;
        publish_event(std::move(event));active_batch.reset();
        if(calibration_budget) {
            const auto end=reason==RecoilBatchEndReason::EXHAUSTED ? RecoilCalibrationEnd::COMPLETED :
                (reason==RecoilBatchEndReason::UNKNOWN||reason==RecoilBatchEndReason::EXCEPTION) ? RecoilCalibrationEnd::UNKNOWN_RECEIPT :
                reason==RecoilBatchEndReason::NOT_SENT ? RecoilCalibrationEnd::NOT_SENT :
                reason==RecoilBatchEndReason::CONTEXT ? RecoilCalibrationEnd::CONTEXT : RecoilCalibrationEnd::CANCELED;
            calibration_budget->finish(end);
        }
    }
    void finish_if_ended() {
        if(!active_batch)return;
        const auto snapshot=controller.snapshot();
        if(snapshot.phase==RecoilPhase::FIRING||snapshot.phase==RecoilPhase::PENDING)return;
        auto reason=RecoilBatchEndReason::CONTEXT;
        switch(snapshot.reason) {
        case RecoilReason::EXHAUSTED: reason=RecoilBatchEndReason::EXHAUSTED;break;
        case RecoilReason::RELEASED: reason=RecoilBatchEndReason::RELEASED;break;
        case RecoilReason::CANCELED: reason=RecoilBatchEndReason::CANCELED;break;
        case RecoilReason::NOT_SENT: reason=RecoilBatchEndReason::NOT_SENT;break;
        case RecoilReason::UNKNOWN_RECEIPT: reason=RecoilBatchEndReason::UNKNOWN;break;
        case RecoilReason::LATE: reason=RecoilBatchEndReason::LATE;break;
        case RecoilReason::LIMIT: reason=RecoilBatchEndReason::LIMIT;break;
        default:break;
        }
        end_batch(reason);
    }
    bool begin_if_started(const RecoilInput& input) {
        const auto snapshot=controller.snapshot();
        if(!snapshot.session_id||snapshot.session_id==last_begun_session)return true;
        if(active_batch)end_batch(RecoilBatchEndReason::CONTEXT);
        last_begun_session=snapshot.session_id;
        RecoilExecutionEvent event;event.firing_id=snapshot.session_id;event.event_at=RecoilClock::now();
        event.firing_started_at=snapshot.firing_started_at;event.profile=input.profile;
        event.weapon_generation=input.weapon_generation;event.device_epoch=input.device_epoch;
        event.firing_source=last_source==1 ? RecoilFiringSource::INPUT_ESTIMATED :
            last_source==2 ? RecoilFiringSource::COMMAND_ESTIMATED : RecoilFiringSource::UNKNOWN;
        active_batch=event;publish_event(std::move(event));
        if(calibration_budget&&!calibration_budget->begin_firing(RecoilClock::now())) {
            controller.cancel(RecoilReason::CANCELED,RecoilClock::now());finish_if_ended();return false;
        }
        return true;
    }
    void record(const RecoilExecutionRecord& value) {
        std::lock_guard lock(mutex);
        if(records_count==records.size()) {
            records[records_begin]=value;records_begin=(records_begin+1)%records.size();
            if(records_dropped!=std::numeric_limits<std::uint64_t>::max())++records_dropped;
        } else {records[(records_begin+records_count)%records.size()]=value;++records_count;}
    }
    void run() noexcept {
        xen::common::timing::ScopedTimerResolution timer_resolution(true);
        try {
            while (!stopping.load()) {
                if (canceled.exchange(false)) {
                    crouch_residual_x = 0.0;
                    crouch_residual_y = 0.0;
                    crouch_residual_session = 0;
                    manual_restart_pending = false;
                    source_blocked = true; manual_takeover = false; automatic_firing_seen = false;
                    if(calibration_budget)calibration_budget->finish(RecoilCalibrationEnd::CANCELED);
                    controller.cancel(RecoilReason::CANCELED, RecoilClock::now());finish_if_ended();
                }
                const auto sampled_at = RecoilClock::now();
                bool provisional = false;
                auto before = input(false, &provisional);
                // 停机可能在采样期间到达；不要把它折成普通DISABLED并提前关闭批次。
                if (stopping.load()) break;
                // 空闲且无在途压枪/释放/校准事务时无需每毫秒争用全局输出仲裁锁，避免拖慢 Trigger/Aim 输出；
                // 未武装、失焦或当前武器无匹配曲线时，仅按住物理左键也不进入仲裁锁。
                const auto pre_phase = controller.snapshot().phase;
                const bool can_start_recoil = (before.held || provisional) && before.enabled && before.healthy &&
                    before.permission && before.focused && before.profile_conditions_match;
                const bool needs_arbiter = can_start_recoil || manual_restart_pending ||
                    active_batch.has_value() || calibration_budget != nullptr ||
                    pre_phase == RecoilPhase::FIRING || pre_phase == RecoilPhase::PENDING ||
                    arbiter->recoil_y_owned() || arbiter->output_faulted();
                if (!needs_arbiter) {
                    controller.advance(before, RecoilClock::now());
                    finish_if_ended();
                    const auto settled = controller.snapshot();
                    std::unique_lock state_lock(mutex);
                    state = settled;
                    wake.wait_for(state_lock, std::chrono::milliseconds(1), [&] { return stopping.load() || canceled.load(); });
                    continue;
                }
                // 同一输出锁覆盖FIRING交接、规划和提交，Aim不会带着交接前的Y穿过此边界。
                const auto arbitration_at = RecoilClock::now();
                OutputArbiterRejection arbitration_rejection{};
                auto lock = arbiter->try_enter_aim(OutputArbiterSource::RECOIL, &arbitration_rejection);
                if (lock.owns_lock() && provisional) {
                    before = input(true);
                    provisional = false;
                }
                if (manual_restart_pending && !provisional) {
                    // 二次复核时遇到接管，旧意图先按NOT_SENT结算，再在此处重启。
                    if (before.healthy && before.permission && !source_blocked)
                        controller.restart_for_manual(RecoilClock::now());
                    manual_restart_pending = false;
                    finish_if_ended();
                }
                if (!lock.owns_lock()) {
                    // 正常争用尚未调用后端：保留事件索引，每轮重新检查松键和安全状态。
                    const bool released = !before.held && (!provisional || last_source != 0);
                    if (!before.enabled || released || !before.healthy || !before.focused ||
                        !before.permission || !before.profile_conditions_match ||
                        arbitration_rejection == OutputArbiterRejection::OUTPUT_FAULT) {
                        if (arbitration_rejection == OutputArbiterRejection::OUTPUT_FAULT)
                            controller.cancel(RecoilReason::CONTEXT, RecoilClock::now());
                        else controller.advance(before, RecoilClock::now());
                        finish_if_ended();
                    }
                    std::unique_lock state_lock(mutex);
                    state = controller.snapshot();
                    wake.wait_for(state_lock, std::chrono::milliseconds(1), [&] {
                        return stopping.load() || canceled.load() ||
                            (config.mixed_aim && arbiter->recoil_y_owned() && has_pending_tracking());
                    });
                    continue;
                }
                const auto before_source = last_source;
                const auto before_firing_id = sampled_firing_id;
                const auto before_firing_uncertainty_ns = sampled_firing_uncertainty_ns;
                auto decision = controller.advance(before, RecoilClock::now());
                const auto next_deadline = decision.next_deadline;
                arbiter->set_recoil_y_owned(!calibration_budget &&
                    (decision.snapshot.phase == RecoilPhase::FIRING || decision.snapshot.phase == RecoilPhase::PENDING));
                if(!begin_if_started(before))decision.has_intent=false;
                finish_if_ended();
                if (decision.has_intent) {
                    const auto& intent = decision.intent;
                    RecoilReceipt receipt{intent.command_id, RecoilReceiptStatus::NOT_SENT, RecoilClock::now()};
                    bool backend_called = false;
                    int recorded_dx = intent.dx_counts;
                    int recorded_dy = intent.dy_counts;
                    bool recorded_crouch_scaled = false;
                    RecoilDispatchRejection rejection = RecoilDispatchRejection::NONE;
                    RecoilTime context_checked_at{}, backend_called_at{}, backend_returned_at{};
                    std::optional<RecoilInput> ordinary_block;
                    switch (arbitration_rejection) {
                    case OutputArbiterRejection::LOCK_BUSY: rejection = RecoilDispatchRejection::ARBITER_LOCK_BUSY; break;
                    case OutputArbiterRejection::AUXILIARY_PENDING: rejection = RecoilDispatchRejection::ARBITER_AUXILIARY_PENDING; break;
                    case OutputArbiterRejection::OUTPUT_FAULT: rejection = RecoilDispatchRejection::ARBITER_OUTPUT_FAULT; break;
                    default: break;
                    }
                    if (lock.owns_lock()) {
                        const auto current = input(true);
                        if (current.weapon_block == RecoilWeaponBlock::ORDINARY_UNAVAILABLE && !current.profile_conditions_match)
                            ordinary_block = current;
                        const auto now = RecoilClock::now();
                        context_checked_at = now;
                        const MouseMoveCommand recipe{intent.dx_counts, intent.dy_counts};
                        const bool same = current.profile == before.profile && current.weapon_generation == before.weapon_generation &&
                            current.device_epoch == before.device_epoch && current.weapon_trust_generation == before.weapon_trust_generation &&
                            current.source_context_epoch == before.source_context_epoch &&
                            current.firing_started_at == before.firing_started_at;
                        if (stopping.load()) rejection = RecoilDispatchRejection::STOPPING;
                        else if (!same) rejection = RecoilDispatchRejection::CONTEXT_CHANGED;
                        else if (!current.enabled) rejection = RecoilDispatchRejection::DISABLED;
                        else if (!current.held) rejection = RecoilDispatchRejection::NOT_HELD;
                        else if (!current.healthy) rejection = RecoilDispatchRejection::INPUT_UNHEALTHY;
                        else if (!current.permission) rejection = canceled.load() ? RecoilDispatchRejection::CANCELED :
                            stopping.load() ? RecoilDispatchRejection::STOPPING : RecoilDispatchRejection::PERMISSION_DENIED;
                        else if (!current.focused) rejection = RecoilDispatchRejection::NOT_FOCUSED;
                        else if (!current.profile_conditions_match) rejection = RecoilDispatchRejection::PROFILE_MISMATCH;
                        else if (now > intent.expires_at) rejection = RecoilDispatchRejection::EXPIRED;
                        else if (!ledger->healthy()) rejection = RecoilDispatchRejection::ARBITER_OUTPUT_FAULT;
                        else if (canceled.load()) rejection = RecoilDispatchRejection::CANCELED;
                        else if (stopping.load()) rejection = RecoilDispatchRejection::STOPPING;
                        else if (calibration_budget&&!calibration_budget->reserve(intent.dx_counts,intent.dy_counts,RecoilClock::now()))
                            rejection=RecoilDispatchRejection::CALIBRATION_BUDGET;
                        if (rejection == RecoilDispatchRejection::NONE) {
                            // 权限与上下文校验通过后再消费融合追踪增量，避免拒发分支丢失位移导致漂移。
                            int base_dx = intent.dx_counts;
                            int base_dy = intent.dy_counts;
                            // 先执行蹲姿小数残差守恒缩放，再叠加零均值微拟人整形，避免扫射中途起蹲破坏拟人尾步守恒。
                            if (config.crouch_scale_enabled && !calibration_budget && physical_crouch_down) {
                                if (intent.session_id != crouch_residual_session) {
                                    crouch_residual_x = 0.0;
                                    crouch_residual_y = 0.0;
                                    crouch_residual_session = intent.session_id;
                                }
                                const double sx = static_cast<double>(base_dx) * config.crouch_scale + crouch_residual_x;
                                const double sy = static_cast<double>(base_dy) * config.crouch_scale + crouch_residual_y;
                                const int ix = static_cast<int>(std::llround(sx));
                                const int iy = static_cast<int>(std::llround(sy));
                                crouch_residual_x = sx - static_cast<double>(ix);
                                crouch_residual_y = sy - static_cast<double>(iy);
                                base_dx = ix;
                                base_dy = iy;
                                recorded_crouch_scaled = true;
                            } else {
                                crouch_residual_x = 0.0;
                                crouch_residual_y = 0.0;
                            }
                            if (config.humanize_enabled && !calibration_budget && before.profile &&
                                before.profile->events.size() >= 40) {
                                const auto last_planned = before.profile->events.back().time_ms;
                                const double cur_ms = std::chrono::duration<double, std::milli>(
                                    intent.planned_at - controller.snapshot().firing_started_at).count();
                                const bool is_last = cur_ms + 1.0 >= last_planned;
                                humanizer.apply(intent.session_id, base_dx, base_dy, is_last);
                            }
                            const MouseMoveCommand actual_recipe{
                                std::clamp(base_dx, -32767, 32767), std::clamp(base_dy, -32767, 32767)};
                            recorded_dx = actual_recipe.dx_counts;
                            recorded_dy = actual_recipe.dy_counts;
                            std::vector<PendingTrackingItem> taken_tracking;
                            const auto [tracking_dx, tracking_dy] = config.mixed_aim
                                ? take_tracking(taken_tracking) : std::pair<int, int>{0, 0};
                            const MouseMoveCommand command{
                                std::clamp(actual_recipe.dx_counts + tracking_dx, -32767, 32767),
                                std::clamp(actual_recipe.dy_counts + tracking_dy, -32767, 32767)};
                            if (command.dx_counts == 0 && command.dy_counts == 0) {
                                // 混合瞄准与压枪配方恰好抵消为零位移：物理无需发包，避免后端拒收(0,0)误锁共享输出故障；
                                // 外部账本仍按实际压枪配方记账，与 Aim 内部已计入的追踪位移保持守恒。
                                const auto noop_at = RecoilClock::now();
                                backend_called_at = noop_at;
                                backend_returned_at = noop_at;
                                MouseMoveReceipt output;
                                output.succeeded = true;
                                output.backend_completed_at = noop_at;
                                const bool recorded = ledger->record(actual_recipe, output, true, noop_at);
                                receipt.status = recorded ? RecoilReceiptStatus::ACKNOWLEDGED : RecoilReceiptStatus::UNKNOWN;
                                receipt.completed_at = noop_at;
                                if (receipt.status == RecoilReceiptStatus::UNKNOWN) arbiter->latch_output_fault();
                                publish_tracking_completions(taken_tracking, recorded, noop_at);
                            } else {
                                backend_called = true;
                                backend_called_at = RecoilClock::now();
                                auto output = mouse->move(command);
                                const auto returned_at = RecoilClock::now();
                                backend_returned_at = returned_at;
                                if(output.backend_completed_at==RecoilTime{} || output.backend_completed_at<backend_called_at ||
                                    output.backend_completed_at>returned_at) output.succeeded=false;
                                // 未知不能视作零后重试；同owner后续输出也失去可信账本。
                                // planned_at是离散曲线的计划P，可因仲裁/ACK等待迟到；
                                // 库存预计作用必须从本次真实后端提交C计时，不能回溯到P。
                                const bool recorded=ledger->record(actual_recipe, output, true, backend_called_at);
                                receipt.status = output.succeeded&&recorded ? RecoilReceiptStatus::ACKNOWLEDGED : RecoilReceiptStatus::UNKNOWN;
                                receipt.completed_at = output.backend_completed_at;
                                if (receipt.status==RecoilReceiptStatus::UNKNOWN) arbiter->latch_output_fault();
                                const auto effect_at = output.estimated_effect_at() != RecoilTime{}
                                    ? output.estimated_effect_at() : returned_at;
                                publish_tracking_completions(taken_tracking, output.succeeded && recorded, effect_at);
                            }
                        } else if (rejection == RecoilDispatchRejection::CANCELED ||
                                   rejection == RecoilDispatchRejection::STOPPING ||
                                   rejection == RecoilDispatchRejection::ARBITER_OUTPUT_FAULT ||
                                   rejection == RecoilDispatchRejection::NOT_HELD) {
                            discard_pending_tracking(now);
                        }
                    }
                    RecoilExecutionRecord execution{intent,receipt,before.profile,backend_called,controller.snapshot().firing_started_at,
                        before_source==1?RecoilFiringSource::INPUT_ESTIMATED:
                        before_source==2?RecoilFiringSource::COMMAND_ESTIMATED:RecoilFiringSource::UNKNOWN,
                        rejection,sampled_at,arbitration_at,context_checked_at,backend_called_at,backend_returned_at,
                        before_firing_id,before_firing_uncertainty_ns,
                        recorded_dx,recorded_dy,recorded_crouch_scaled};
                    record(execution);
                    if(active_batch) {
                        auto event=*active_batch;event.kind=RecoilExecutionEventKind::COMMAND;
                        event.event_at=RecoilClock::now();event.command=std::move(execution);publish_event(std::move(event));
                    }
                    controller.acknowledge(receipt, RecoilClock::now());
                    if (!backend_called && ordinary_block) controller.advance(*ordinary_block, RecoilClock::now());
                    // 复核期间停机的未发送意图仍记录NOT_SENT，但批次归档说明真实停机原因。
                    // 已调用后端的未知ACK与自然耗尽继续由控制器裁定，不能伪装成正常停止。
                    if (rejection == RecoilDispatchRejection::STOPPING)
                        end_batch(RecoilBatchEndReason::STOPPED);
                    else finish_if_ended();
                }
                // 压枪占Y期间若没有待发配方，也要把已提交的追踪增量尽快单独发出；
                // 发送前必须复核权限与账本上限，并记录 MotionLedger 单调时间戳及回传真实回执。
                if (config.mixed_aim && arbiter->recoil_y_owned() && has_pending_tracking()) {
                    const auto current = input(true);
                    const auto check_now = RecoilClock::now();
                    const bool allow_fused = !stopping.load() && !canceled.load() && !source_blocked &&
                        current.enabled && current.held && current.healthy && current.permission &&
                        current.focused && current.profile_conditions_match && ledger->healthy() &&
                        !arbiter->output_faulted();
                    if (allow_fused) {
                        std::vector<PendingTrackingItem> taken_tracking;
                        const auto [pending_dx, pending_dy] = take_tracking(taken_tracking);
                        if (pending_dx != 0 || pending_dy != 0) {
                            const MouseMoveCommand fused{
                                std::clamp(pending_dx, -32767, 32767),
                                std::clamp(pending_dy, -32767, 32767)};
                            if (ledger->permits(fused, check_now)) {
                                const auto called_at = RecoilClock::now();
                                auto output = mouse->move(fused);
                                const auto returned_at = RecoilClock::now();
                                if (output.backend_completed_at == RecoilTime{} ||
                                    output.backend_completed_at < called_at ||
                                    output.backend_completed_at > returned_at) {
                                    output.succeeded = false;
                                }
                                // external=false：仅登记单调完成水位而不计入压枪外部步数 revision()。
                                const bool recorded = ledger->record(fused, output, false, called_at);
                                if (!output.succeeded || !recorded) {
                                    arbiter->latch_output_fault();
                                }
                                const auto effect_at = output.estimated_effect_at() != RecoilTime{}
                                    ? output.estimated_effect_at() : returned_at;
                                publish_tracking_completions(taken_tracking, output.succeeded && recorded, effect_at);
                            } else {
                                publish_tracking_completions(taken_tracking, false, check_now);
                            }
                        }
                    } else if (stopping.load() || canceled.load() || source_blocked || !current.held) {
                        discard_pending_tracking(check_now);
                    }
                }
                const auto settled = controller.snapshot();
                const bool y_owned = !calibration_budget && !stopping.load() &&
                    (settled.phase == RecoilPhase::FIRING || settled.phase == RecoilPhase::PENDING);
                arbiter->set_recoil_y_owned(y_owned);
                if (!y_owned && has_pending_tracking()) {
                    discard_pending_tracking(RecoilClock::now());
                }
                lock.unlock();
                {
                    std::unique_lock lock(mutex);
                    state = settled;
                    if(calibration_budget)calibration_state=calibration_budget->snapshot();
                    const auto now_wait = RecoilClock::now();
                    auto wakeup = now_wait + std::chrono::milliseconds(1);
                    if (next_deadline != RecoilTime{} && next_deadline < wakeup) {
                        wakeup = next_deadline > now_wait ? next_deadline : now_wait;
                    }
                    if (wakeup > now_wait) {
                        wake.wait_until(lock, wakeup, [&] {
                            return stopping.load() || canceled.load() ||
                                (config.mixed_aim && arbiter->recoil_y_owned() && has_pending_tracking());
                        });
                    }
                }
            }
            if (arbiter) arbiter->set_recoil_y_owned(false);
            discard_pending_tracking(RecoilClock::now());
            controller.cancel(RecoilReason::CANCELED, RecoilClock::now());
            end_batch(RecoilBatchEndReason::STOPPED);
            if(calibration_budget)calibration_budget->finish(RecoilCalibrationEnd::CANCELED);
            std::lock_guard lock(mutex); state = controller.snapshot();
            if(calibration_budget)calibration_state=calibration_budget->snapshot();
        } catch (...) {
            if (arbiter) arbiter->set_recoil_y_owned(false);
            discard_pending_tracking(RecoilClock::now());
            arbiter->latch_output_fault();
            try {end_batch(RecoilBatchEndReason::EXCEPTION);}catch(...){}
            if(calibration_budget)calibration_budget->finish(RecoilCalibrationEnd::UNKNOWN_RECEIPT);
            std::lock_guard lock(mutex); state.faulted = true; state.phase = RecoilPhase::FAULT;
            state.reason = RecoilReason::UNKNOWN_RECEIPT;
            if(calibration_budget)calibration_state=calibration_budget->snapshot();
        }
    }
};
RecoilWorker::RecoilWorker(std::shared_ptr<IMouseController> mouse,
    std::shared_ptr<AutoStopOutputArbiter> arbiter, std::shared_ptr<MotionLedger> ledger,
    std::function<RecoilInput()> context, std::function<TriggerFiringSignal()> firing) : impl_(std::make_unique<Impl>()) {
    impl_->mouse = std::move(mouse); impl_->arbiter = std::move(arbiter); impl_->ledger = std::move(ledger);
    impl_->context = std::move(context); impl_->firing = std::move(firing);
}
RecoilWorker::~RecoilWorker() { stop(); }
bool RecoilWorker::start(const RecoilConfig& config) noexcept {
    // 生产入口不能复用一次校准构造的Controller或permit。
    if(impl_->calibration_permit)return false;
    return start_impl(config);
}
bool RecoilWorker::start_impl(const RecoilConfig& config) noexcept {
    try {
        if (impl_->thread.joinable() || !impl_->mouse || !impl_->arbiter || !impl_->ledger ||
            !impl_->context || !impl_->firing || impl_->mouse->left_button_cleanup_required() ||
            impl_->mouse->left_button_faulted()) return false;
        impl_->config = config; impl_->stopping.store(false); impl_->canceled.store(false);
        if (config.humanize_enabled && !impl_->calibration_budget) {
            impl_->humanizer.set_profile(recoil::detail::load_human_recoil_profile());
        }
        impl_->thread = std::thread([this] { impl_->run(); }); return true;
    } catch (...) { return false; }
}
bool RecoilWorker::start_calibration(const RecoilConfig& config,std::shared_ptr<const RecoilCalibrationPermit> permit,
        bool automated_debug_firing) noexcept {
    try {
        if(impl_->thread.joinable()||impl_->calibration_permit||!permit||!config.enabled||config.mixed_aim||
            config.hold_virtual_key!=permit->manifest().hold_virtual_key||!impl_->ledger)return false;
        const auto& environment=permit->manifest().environment;
        if(config.game_build!=environment.game_build||config.conditions!=environment.conditions||
            config.input_path!=environment.input_path||config.sensitivity!=environment.sensitivity)return false;
        impl_->calibration_permit=std::move(permit);
        impl_->automated_debug_firing=automated_debug_firing;
        impl_->calibration_budget=std::make_unique<RecoilCalibrationBudget>(impl_->calibration_permit);
        if(!impl_->calibration_budget->check_time(RecoilClock::now()))return false;
        impl_->controller=RecoilController(impl_->calibration_permit);
        impl_->ledger->reset(impl_->calibration_permit->limits().rolling_window_counts,
            impl_->calibration_permit->limits().rolling_window_ms,RecoilClock::now());
        return start_impl(config);
    }catch(...){return false;}
}
void RecoilWorker::cancel() noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->canceled.store(true);
    }
    impl_->wake.notify_one();
}
void RecoilWorker::submit_tracking_x(int dx_counts, std::uint64_t aim_sequence) noexcept {
    if (!impl_ || dx_counts == 0) return;
    impl_->submit_tracking(dx_counts, 0, aim_sequence);
}
void RecoilWorker::submit_tracking(int dx_counts, int dy_counts, std::uint64_t aim_sequence) noexcept {
    if (!impl_ || (dx_counts == 0 && dy_counts == 0)) return;
    impl_->submit_tracking(dx_counts, dy_counts, aim_sequence);
}
std::vector<RecoilTrackingCompletion> RecoilWorker::consume_completed_tracking() noexcept {
    if (!impl_) return {};
    return impl_->consume_completed_tracking();
}
void RecoilWorker::stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping.store(true);
    }
    impl_->wake.notify_one();
    if (impl_->thread.joinable()) impl_->thread.join();
    // 输出线程已结束；在同一提交锁内归还Y，不能使在算的Aim帧跨过交接。
    if (impl_->arbiter) impl_->arbiter->release_recoil_y();
}
RecoilSnapshot RecoilWorker::snapshot() const noexcept { std::lock_guard lock(impl_->mutex); return impl_->state; }
RecoilExecutionLog RecoilWorker::execution_log() const {
    std::lock_guard lock(impl_->mutex);
    RecoilExecutionLog result;result.dropped_count=impl_->records_dropped;
    result.records.reserve(impl_->records_count);
    for(std::size_t i=0;i<impl_->records_count;++i)
        result.records.push_back(impl_->records[(impl_->records_begin+i)%impl_->records.size()]);
    return result;
}
RecoilEventSlice RecoilWorker::read_execution_events(std::uint64_t after,std::size_t maximum) const {
    std::lock_guard lock(impl_->mutex);RecoilEventSlice result;
    result.latest_sequence=impl_->event_sequence;result.dropped_total=impl_->events_dropped;
    result.sequence_exhausted=impl_->event_sequence_exhausted;
    if(!impl_->events_count)return result;
    result.oldest_available_sequence=impl_->events[impl_->events_begin].sequence;
    result.cursor_gap=after<result.oldest_available_sequence-1;
    maximum=std::min<std::size_t>(maximum,256);result.events.reserve(maximum);
    for(std::size_t i=0;i<impl_->events_count&&result.events.size()<maximum;++i) {
        const auto& event=impl_->events[(impl_->events_begin+i)%impl_->events.size()];
        if(event.sequence>after)result.events.push_back(event);
    }
    return result;
}
RecoilCalibrationBudgetSnapshot RecoilWorker::calibration_snapshot() const noexcept {
    std::lock_guard lock(impl_->mutex);return impl_->calibration_state;
}
