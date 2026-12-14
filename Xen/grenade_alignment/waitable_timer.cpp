#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "grenade_alignment/waitable_timer.h"
#include <thread>

namespace grenade_alignment::detail {
namespace {
class WaitableTimer final {
public:
    WaitableTimer() {
        timer_=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS);
    }
    ~WaitableTimer() { if (timer_) CloseHandle(timer_); }
    WaitableTimer(const WaitableTimer&) = delete;
    WaitableTimer& operator=(const WaitableTimer&) = delete;
    void wait(std::chrono::microseconds duration) const {
        if (duration<=std::chrono::microseconds::zero()) return;
        if (!timer_) { std::this_thread::sleep_for(duration); return; }
        LARGE_INTEGER due{};
        due.QuadPart=-static_cast<LONGLONG>(duration.count()*10);
        if (!SetWaitableTimer(timer_,&due,0,nullptr,nullptr,FALSE)) {
            std::this_thread::sleep_for(duration); return;
        }
        WaitForSingleObject(timer_,INFINITE);
    }
private:
    HANDLE timer_=nullptr;
};
}
void wait_high_resolution(std::chrono::microseconds duration) {
    static thread_local WaitableTimer timer;
    timer.wait(duration);
}
}
