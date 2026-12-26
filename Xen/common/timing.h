#ifndef XEN_COMMON_TIMING_H
#define XEN_COMMON_TIMING_H

#include <chrono>
#include <cstdint>

namespace xen::common::timing {

// 高精度等待（Windows 使用 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION，不支持时退回 sleep_for）。
void wait_high_resolution(std::chrono::microseconds duration) noexcept;

// 当前单调时钟纳秒戳（steady_clock）。
std::int64_t steady_now_ns() noexcept;

// 当前系统 Unix 纪元纳秒戳（system_clock），用于跨机/录像时间轴关联锚点。
std::int64_t system_unix_now_ns() noexcept;

} // namespace xen::common::timing

#endif // XEN_COMMON_TIMING_H
