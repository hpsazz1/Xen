#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <mmsystem.h>
#include <immintrin.h>
#include "common/timing.h"

#include <algorithm>
#include <limits>
#include <thread>

namespace xen::common::timing {
namespace {

class HighResolutionWaitableTimer final {
public:
    HighResolutionWaitableTimer() noexcept {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~HighResolutionWaitableTimer() noexcept {
        if (timer_) CloseHandle(timer_);
    }
    HighResolutionWaitableTimer(const HighResolutionWaitableTimer&) = delete;
    HighResolutionWaitableTimer& operator=(const HighResolutionWaitableTimer&) = delete;

    void wait(std::chrono::microseconds duration) const noexcept {
        if (duration <= std::chrono::microseconds::zero()) return;
        if (!timer_) {
            std::this_thread::sleep_for(duration);
            return;
        }
        LARGE_INTEGER due{};
        constexpr auto kMaxRelativeWaitUs = (std::numeric_limits<LONGLONG>::max)() / 10;
        const auto clamped_us = std::min<LONGLONG>(
            static_cast<LONGLONG>(duration.count()), kMaxRelativeWaitUs);
        due.QuadPart = -clamped_us * 10;
        if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            std::this_thread::sleep_for(duration);
            return;
        }
        WaitForSingleObject(timer_, INFINITE);
    }

private:
    HANDLE timer_ = nullptr;
};

} // namespace

void wait_high_resolution(std::chrono::microseconds duration) noexcept {
    static thread_local HighResolutionWaitableTimer timer;
    timer.wait(duration);
}

void sleep_until_high_resolution(std::chrono::steady_clock::time_point deadline) noexcept {
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
        if (remaining.count() > 600) {
            wait_high_resolution(std::chrono::microseconds(remaining.count() - 400));
        } else {
            _mm_pause();
        }
    }
}

ScopedTimerResolution::ScopedTimerResolution(bool enabled) noexcept {
    if (!enabled) return;
    TIMECAPS caps{};
    constexpr UINT kPeriodMs = 1;
    acquired_ = timeGetDevCaps(&caps, sizeof(caps)) == TIMERR_NOERROR &&
        caps.wPeriodMin <= kPeriodMs && kPeriodMs <= caps.wPeriodMax &&
        timeBeginPeriod(kPeriodMs) == TIMERR_NOERROR;
}

ScopedTimerResolution::~ScopedTimerResolution() noexcept {
    if (acquired_) {
        (void)timeEndPeriod(1);
    }
}

std::int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::int64_t system_unix_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace xen::common::timing
