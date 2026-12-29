#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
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

std::int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::int64_t system_unix_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace xen::common::timing
