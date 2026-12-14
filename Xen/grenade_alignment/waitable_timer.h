#ifndef GRENADE_ALIGNMENT_WAITABLE_TIMER_H
#define GRENADE_ALIGNMENT_WAITABLE_TIMER_H

#include <chrono>

namespace grenade_alignment::detail {
// 图像大范围移动时的小分片节拍；实现使用高精度等待计时器，
// 不支持时退回标准 sleep。调用方不直接包含 Windows 头文件。
void wait_high_resolution(std::chrono::microseconds duration);
}

#endif
