#ifndef XEN_COMMON_TIMING_H
#define XEN_COMMON_TIMING_H

#include <chrono>
#include <cstdint>

namespace xen::common::timing {

// 高精度等待（Windows 使用 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION，不支持时退回 sleep_for）。
void wait_high_resolution(std::chrono::microseconds duration) noexcept;

// 高精度等待至指定单调时刻（剩余 >600us 先用 WaitableTimer 休眠，尾段 <=400us 短自旋）。
void sleep_until_high_resolution(std::chrono::steady_clock::time_point deadline) noexcept;

// 作用域内申请 1ms 系统定时器分辨率（Windows timeBeginPeriod/timeEndPeriod）。
class ScopedTimerResolution final {
public:
    explicit ScopedTimerResolution(bool enabled = true) noexcept;
    ~ScopedTimerResolution() noexcept;
    ScopedTimerResolution(const ScopedTimerResolution&) = delete;
    ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;
    bool acquired() const noexcept { return acquired_; }

private:
    bool acquired_ = false;
};

// 当前单调时钟纳秒戳（steady_clock）。
std::int64_t steady_now_ns() noexcept;

// 当前系统 Unix 纪元纳秒戳（system_clock），用于跨机/录像时间轴关联锚点。
std::int64_t system_unix_now_ns() noexcept;

} // namespace xen::common::timing

#endif // XEN_COMMON_TIMING_H
