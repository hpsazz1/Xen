#ifndef AUTO_STOP_COUNTERPULSE_READINESS_INTERNAL_H
#define AUTO_STOP_COUNTERPULSE_READINESS_INTERNAL_H

#include <cstdint>
#include <nlohmann/json.hpp>
#include "mouse/mouse.h"
#include "source_context/source_context.h"

namespace auto_stop_probe_detail {
inline const char* counterpulse_monitor_status(InputMonitorStatus status) noexcept {
    switch (status) {
    case InputMonitorStatus::CLOSED: return "CLOSED";
    case InputMonitorStatus::UNVERIFIED: return "UNVERIFIED";
    case InputMonitorStatus::WAITING: return "WAITING";
    case InputMonitorStatus::READY: return "READY";
    case InputMonitorStatus::STALE: return "STALE";
    case InputMonitorStatus::FAILURE: return "FAILURE";
    default: return "UNKNOWN";
    }
}

inline nlohmann::json evaluate_counterpulse_readiness(
    const source_context::SourceContextSnapshot& focus, const InputSnapshot& input,
    bool poll_ok, bool cancelled, bool allow_monitor_waiting = false) {
    // 只记录白名单：位0至8依次是W/A/S/D及五个鼠标键，不保存其他按键或配置。
    constexpr int keys[]{0x57, 0x41, 0x53, 0x44, 1, 2, 4, 5, 6};
    const bool physical_ready = poll_ok && input.status == InputMonitorStatus::READY &&
        input.state_valid && input.sequence != 0;
    unsigned blocked = 0;
    if (physical_ready) {
        for (unsigned i = 0; i < 9; ++i) if (input.virtual_keys[keys[i]]) blocked |= 1U << i;
    } else if (input.status == InputMonitorStatus::READY) {
        for (unsigned i = 0; i < 9; ++i) if (input.virtual_keys[keys[i]]) blocked |= 1U << i;
    }
    const bool end = physical_ready && input.virtual_keys[0x23];
    const bool cancel = cancelled || end;
    const bool identity_invalid = !focus.session_id || !focus.sequence;
    const bool monitor_waiting = poll_ok && input.status == InputMonitorStatus::WAITING;
    const bool software_waiting_allowed = allow_monitor_waiting && monitor_waiting &&
        !input.state_valid && input.sequence == 0;
    const bool monitor_invalid = !poll_ok ||
        (!physical_ready && !software_waiting_allowed);
    const bool ready = !cancel && focus.available && focus.focused && !identity_invalid && !monitor_invalid && !blocked;
    const char* key_state_path = physical_ready ? "PHYSICAL_MONITOR_VERIFIED"
        : (software_waiting_allowed ? "SOFTWARE_ONLY_MONITOR_WAITING" : "PHYSICAL_MONITOR_REQUIRED");
    const char* reason = "READY";
    if (cancel) reason = "USER_CANCELLED";
    else if (!focus.available) reason = "SOURCE_UNAVAILABLE";
    else if (identity_invalid) reason = "SOURCE_IDENTITY_INVALID";
    else if (!focus.focused) reason = "SOURCE_NOT_FOCUSED";
    else if (!poll_ok) reason = "MONITOR_POLL_FAILED";
    else if (monitor_waiting && !software_waiting_allowed) reason = "MONITOR_WAITING";
    else if (monitor_invalid) reason = "MONITOR_INVALID";
    else if (blocked) reason = "PHYSICAL_KEYS_HELD";
    return {{"ready", ready}, {"instant_ready", ready}, {"reason", reason},
        {"key_state_path", key_state_path},
        {"flags", {{"cancelled", cancel}, {"source_unavailable", !focus.available},
            {"source_not_focused", !focus.focused}, {"source_identity_invalid", identity_invalid},
            {"monitor_poll_failed", !poll_ok}, {"monitor_waiting", monitor_waiting},
            {"monitor_invalid", monitor_invalid}, {"physical_keys_held", blocked != 0},
            {"software_key_state_fallback", software_waiting_allowed}}},
        {"focus", {{"available", focus.available}, {"focused", focus.focused},
            {"session_id", focus.session_id}, {"sequence", focus.sequence}, {"age_ms", focus.age_ms}}},
        {"monitor", {{"poll_ok", poll_ok}, {"status", static_cast<int>(input.status)},
            {"code", counterpulse_monitor_status(input.status)}, {"state_valid", input.state_valid}, {"sequence", input.sequence}}},
        {"blocked_keys", blocked}};
}

class CounterpulseReadinessAccumulator {
public:
    // 连续许可窗口只防止瞬时准入，不证明人物静止，也不把change-only静默当心跳。
    static constexpr std::int64_t required_stable_ns = 300000000;
    explicit CounterpulseReadinessAccumulator(bool allow_monitor_waiting = false) noexcept
        : allow_monitor_waiting_(allow_monitor_waiting) {}
    nlohmann::json update(const source_context::SourceContextSnapshot& focus,
        const InputSnapshot& input, bool poll_ok, bool cancelled, std::int64_t now_ns) {
        if (!started_) { started_ = true; started_ns_ = last_ns_ = now_ns; }
        const bool regressed = now_ns < last_ns_;
        const bool identity_changed = session_ && session_ != focus.session_id;
        const bool source_epoch_changed = session_ && source_epoch_ != focus.control_safety_epoch;
        const bool sequence_regressed = !identity_changed &&
            ((focus.sequence && focus.sequence < focus_sequence_) || (input.sequence && input.sequence < input_sequence_));
        const bool physical_ready_now = poll_ok && input.status == InputMonitorStatus::READY &&
            input.state_valid && input.sequence != 0;
        const bool path_promoted = physical_ready_now && !ever_monitor_ready_ && stable_ && allow_monitor_waiting_;
        if (physical_ready_now) ever_monitor_ready_ = true;
        auto result = evaluate_counterpulse_readiness(
            focus, input, poll_ok, cancelled || cancelled_,
            allow_monitor_waiting_ && !ever_monitor_ready_);
        cancelled_ = result["flags"]["cancelled"].get<bool>();
        const bool instant = result["instant_ready"].get<bool>();
        if (!instant || regressed || identity_changed || source_epoch_changed || sequence_regressed || path_promoted) stable_ = false;
        if (instant && !regressed && !sequence_regressed) {
            if (!stable_) { stable_ = true; stable_since_ns_ = now_ns; }
        }
        const auto continuous = stable_ ? now_ns - stable_since_ns_ : 0;
        result["ready"] = instant && stable_ && continuous >= required_stable_ns;
        if (!cancelled_) {
            if (regressed) result["reason"] = "CLOCK_REGRESSION";
            else if (sequence_regressed) result["reason"] = "READINESS_SEQUENCE_REGRESSION";
            else if (instant && !result["ready"].get<bool>()) result["reason"] = "STABILIZING";
        }
        result["flags"]["clock_regression"] = regressed;
        result["flags"]["sequence_regression"] = sequence_regressed;
        result["flags"]["source_session_changed"] = identity_changed;
        result["flags"]["source_epoch_changed"] = source_epoch_changed;
        result["flags"]["monitor_ever_ready"] = ever_monitor_ready_;
        result["elapsed_ns"] = now_ns >= started_ns_ ? now_ns - started_ns_ : 0;
        result["continuous_ready_ns"] = continuous;
        result["required_stable_ns"] = required_stable_ns;
        last_ns_ = now_ns;
        session_ = focus.session_id;
        source_epoch_ = focus.control_safety_epoch;
        focus_sequence_ = focus.sequence;
        if (input.sequence) input_sequence_ = input.sequence;
        return result;
    }
private:
    bool allow_monitor_waiting_ = false;
    bool started_ = false, stable_ = false, cancelled_ = false, ever_monitor_ready_ = false;
    std::int64_t started_ns_ = 0, last_ns_ = 0, stable_since_ns_ = 0;
    std::uint64_t session_ = 0, source_epoch_ = 0, focus_sequence_ = 0, input_sequence_ = 0;
};
}
#endif
