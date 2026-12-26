#include "auto_stop/auto_stop_worker_internal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

namespace auto_stop_worker::detail {

namespace {
constexpr UINT kCycleTimerPeriodMs = 1;
}

CycleTimerPeriod::CycleTimerPeriod(bool enabled) noexcept {
    if (!enabled) return;
    TIMECAPS caps{};
    acquired_ = timeGetDevCaps(&caps, sizeof(caps)) == TIMERR_NOERROR &&
        caps.wPeriodMin <= kCycleTimerPeriodMs && kCycleTimerPeriodMs <= caps.wPeriodMax &&
        timeBeginPeriod(kCycleTimerPeriodMs) == TIMERR_NOERROR;
    if (!acquired_) LOG_WARN("auto_stop", "无法申请 1 ms 计时分辨率，纠正循环沿用系统调度，需核对实际间隔");
}

CycleTimerPeriod::~CycleTimerPeriod() {
    if (acquired_ && timeEndPeriod(kCycleTimerPeriodMs) != TIMERR_NOERROR)
        LOG_WARN("auto_stop", "纠正循环的 1 ms 计时分辨率释放未确认");
}

std::int64_t now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

std::uint8_t held_wasd(const InputSnapshot& input) noexcept {
    return static_cast<std::uint8_t>((input.virtual_keys['W'] ? 1 : 0) |
        (input.virtual_keys['A'] ? 2 : 0) | (input.virtual_keys['S'] ? 4 : 0) | (input.virtual_keys['D'] ? 8 : 0));
}

bool ak47_threshold_speed_valid(const AutoStopSnapshot& state, std::uint64_t input_sequence) noexcept {
    if (!state.ak47_threshold_used) return true;
    return input_sequence != 0 && input_sequence == state.speed_shadow_input_sequence &&
        state.speed_shadow_enabled && state.speed_shadow_model_valid && state.ak47_target_speed > 0 &&
        state.weapon_context.required && state.weapon_context.valid && state.weapon_context.session_trusted &&
        state.weapon_context.stop_required &&
        state.weapon_context.canonical_id == "ak47" &&
        state.speed_shadow_horizontal_speed <= static_cast<double>(state.ak47_target_speed);
}

} // namespace auto_stop_worker::detail

const char* AutoStopExecutionKindName(AutoStopExecutionKind kind) noexcept {
    switch (kind) {
    case AutoStopExecutionKind::RECORDING_STARTED: return "RECORDING_STARTED";
    case AutoStopExecutionKind::RECORDING_STOPPED: return "RECORDING_STOPPED";
    case AutoStopExecutionKind::WORKER_STARTED: return "WORKER_STARTED";
    case AutoStopExecutionKind::WORKER_STOPPED: return "WORKER_STOPPED";
    case AutoStopExecutionKind::INPUT_CHANGED: return "INPUT_CHANGED";
    case AutoStopExecutionKind::INPUT_GAP: return "INPUT_GAP";
    case AutoStopExecutionKind::BLOCK_CHANGED: return "BLOCK_CHANGED";
    case AutoStopExecutionKind::REQUEST_STARTED: return "REQUEST_STARTED";
    case AutoStopExecutionKind::REQUEST_REJECTED: return "REQUEST_REJECTED";
    case AutoStopExecutionKind::BACKEND_BEGIN: return "BACKEND_BEGIN";
    case AutoStopExecutionKind::BACKEND_RESULT: return "BACKEND_RESULT";
    case AutoStopExecutionKind::ESTIMATED: return "ESTIMATED";
    case AutoStopExecutionKind::CANCELED: return "CANCELED";
    case AutoStopExecutionKind::MOVEMENT_RETURNED: return "MOVEMENT_RETURNED";
    case AutoStopExecutionKind::CLEANUP_UNKNOWN: return "CLEANUP_UNKNOWN";
    case AutoStopExecutionKind::RESCUE: return "RESCUE";
    case AutoStopExecutionKind::MANUAL_FIRE_RETAINED: return "MANUAL_FIRE_RETAINED";
    case AutoStopExecutionKind::RESUME_REQUESTED: return "RESUME_REQUESTED";
    }
    return "UNKNOWN";
}

const char* AutoStopBackendActionName(AutoStopBackendAction action) noexcept {
    switch (action) {
    case AutoStopBackendAction::NONE: return "NONE";
    case AutoStopBackendAction::MASK: return "MASK";
    case AutoStopBackendAction::KEYBOARD: return "KEYBOARD";
    case AutoStopBackendAction::CLEANUP: return "CLEANUP";
    }
    return "UNKNOWN";
}

std::unique_lock<std::timed_mutex> AutoStopOutputArbiter::try_enter_aim(OutputArbiterSource source,
    OutputArbiterRejection* rejection) noexcept {
    std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
    const auto index = static_cast<std::size_t>(source);
    auto& counts = counters_[index < counters_.size() ? index : 0];
    OutputArbiterRejection reason = OutputArbiterRejection::NONE;
    if (faulted_.load(std::memory_order_acquire)) reason = OutputArbiterRejection::OUTPUT_FAULT;
    else if (auxiliary_pending_.load(std::memory_order_acquire)) reason = OutputArbiterRejection::AUXILIARY_PENDING;
    else if (!lock.try_lock()) reason = OutputArbiterRejection::LOCK_BUSY;
    else {
        if (faulted_.load(std::memory_order_acquire)) reason = OutputArbiterRejection::OUTPUT_FAULT;
        else if (auxiliary_pending_.load(std::memory_order_acquire)) reason = OutputArbiterRejection::AUXILIARY_PENDING;
        if (reason != OutputArbiterRejection::NONE) lock.unlock();
    }
    if (rejection) *rejection = reason;
    switch (reason) {
    case OutputArbiterRejection::NONE: counts.acquired.fetch_add(1, std::memory_order_relaxed); break;
    case OutputArbiterRejection::LOCK_BUSY: counts.lock_busy.fetch_add(1, std::memory_order_relaxed); break;
    case OutputArbiterRejection::AUXILIARY_PENDING: counts.auxiliary_pending.fetch_add(1, std::memory_order_relaxed); break;
    case OutputArbiterRejection::OUTPUT_FAULT: counts.output_fault.fetch_add(1, std::memory_order_relaxed); break;
    }
    if (source == OutputArbiterSource::AIM && reason != OutputArbiterRejection::NONE)
        aim_skips_.fetch_add(1, std::memory_order_relaxed);
    return lock;
}

std::unique_lock<std::timed_mutex> AutoStopOutputArbiter::enter_aim_until(
    std::chrono::steady_clock::time_point deadline,
    OutputArbiterRejection* rejection, OutputArbiterSource source) noexcept {
    using Clock = std::chrono::steady_clock;
    std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
    auto& counts = counters_[static_cast<std::size_t>(source)];
    OutputArbiterRejection reason = OutputArbiterRejection::LOCK_BUSY;
    for (;;) {
        if (faulted_.load(std::memory_order_acquire)) { reason = OutputArbiterRejection::OUTPUT_FAULT; break; }
        if (Clock::now() >= deadline) break;
        // 已申请的键盘短事务先完成；不能跨配置持有时长设置pending。
        if (!auxiliary_pending_.load(std::memory_order_acquire)) {
            if (!lock.try_lock_until(deadline)) break;
            if (faulted_.load(std::memory_order_acquire)) {
                lock.unlock(); reason = OutputArbiterRejection::OUTPUT_FAULT; break;
            }
            if (Clock::now() >= deadline) { lock.unlock(); break; }
            if (!auxiliary_pending_.load(std::memory_order_acquire)) {
                reason = OutputArbiterRejection::NONE; break;
            }
            lock.unlock();
        }
        // 此时没有持有后端锁；醒来先释放状态锁，再尝试后端事务。
        std::unique_lock pending_lock(pending_mutex_);
        if (!pending_changed_.wait_until(pending_lock, deadline, [&] {
                return !auxiliary_pending_.load(std::memory_order_acquire) ||
                    faulted_.load(std::memory_order_acquire);
            })) break;
    }
    if (reason != OutputArbiterRejection::NONE && faulted_.load(std::memory_order_acquire))
        reason = OutputArbiterRejection::OUTPUT_FAULT;
    if (rejection) *rejection = reason;
    if (reason == OutputArbiterRejection::NONE) counts.acquired.fetch_add(1, std::memory_order_relaxed);
    else {
        if (reason == OutputArbiterRejection::OUTPUT_FAULT) counts.output_fault.fetch_add(1, std::memory_order_relaxed);
        else counts.lock_busy.fetch_add(1, std::memory_order_relaxed);
        if (source == OutputArbiterSource::AIM) aim_skips_.fetch_add(1, std::memory_order_relaxed);
    }
    return lock;
}

void AutoStopOutputArbiter::set_auxiliary_pending(bool pending) noexcept {
    {
        std::lock_guard lock(pending_mutex_);
        auxiliary_pending_.store(pending, std::memory_order_release);
    }
    pending_changed_.notify_all();
}

void AutoStopOutputArbiter::latch_output_fault() noexcept {
    {
        std::lock_guard lock(pending_mutex_);
        faulted_.store(true, std::memory_order_release);
    }
    pending_changed_.notify_all();
}

OutputArbiterSnapshot AutoStopOutputArbiter::snapshot() const noexcept {
    OutputArbiterSnapshot result;
    for (std::size_t i = 0; i < counters_.size(); ++i) {
        const auto& source = counters_[i];
        result.sources[i] = {source.acquired.load(std::memory_order_relaxed), source.lock_busy.load(std::memory_order_relaxed),
            source.auxiliary_pending.load(std::memory_order_relaxed), source.output_fault.load(std::memory_order_relaxed)};
    }
    return result;
}

std::unique_lock<std::timed_mutex> AutoStopOutputArbiter::try_enter_cleanup() noexcept {
    return try_enter_cleanup(std::chrono::milliseconds(cleanup_timeout_ms_.load(std::memory_order_acquire)));
}

std::unique_lock<std::timed_mutex> AutoStopOutputArbiter::try_enter_cleanup(
    std::chrono::milliseconds timeout) noexcept {
    std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
    const auto clamped = timeout.count() < 1 ? std::chrono::milliseconds(1) : timeout;
    (void)lock.try_lock_for(clamped);
    return lock;
}
