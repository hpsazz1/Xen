#ifndef MOTION_LEDGER_H
#define MOTION_LEDGER_H
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>
#include "mouse/mouse.h"
#include "aim/external_motion.h"
// 调用方持有唯一输出arbiter；账本自己的锁只保护短时间快照，不覆盖设备等待。
class MotionLedger {
public:
    // window_ms仅保留旧调用兼容；普通Aim不再使用滚动累计额度。
    void reset(double limit, int window_ms, std::chrono::steady_clock::time_point now);
    bool permits(const MouseMoveCommand& command, std::chrono::steady_clock::time_point now,
                 double min_limit = 0.0);
    // 外部运动必须提供真实输出提交时刻C，而非曲线计划P；缺失不能猜为后端完成B。
    bool record(const MouseMoveCommand& command, const MouseMoveReceipt& receipt, bool external,
                std::chrono::steady_clock::time_point issued_at = {});
    bool healthy() const { std::lock_guard lock(mutex_); return !fault_; }
    ExternalMotionWindow snapshot(std::chrono::steady_clock::time_point now) const;
    std::uint64_t revision() const;
private:
    mutable std::mutex mutex_;
    std::deque<ExternalMotionEvent> external_;
    double limit_ = 0;
    bool fault_ = false;
    std::uint64_t revision_ = 0;
    std::chrono::steady_clock::time_point covered_from_{};
    std::chrono::steady_clock::time_point last_completed_{};
};
#endif
