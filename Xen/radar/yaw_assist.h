#ifndef RADAR_YAW_ASSIST_H
#define RADAR_YAW_ASSIST_H

#include "radar/assist.h"

#include <chrono>
#include <cmath>
#include <functional>
#include <optional>
#include <string>

namespace radar {
// setang yaw 以 +x 为 0°、+y 为 90°；屏幕 yaw 0°=上方、顺时针。
inline double target_screen_yaw(double target_game_yaw) noexcept {
    double value = 90.0 - target_game_yaw;
    value = std::fmod(value,360.0);
    if (value < 0) value += 360.0;
    return value;
}
// 返回 [-180,180] 的最短差值。
double yaw_delta(double target_screen_deg, double current_screen_deg) noexcept;

struct YawAssistConfig {
    double counts_per_degree = 12.0;
    double maximum_counts_per_step = 14.0;
    int maximum_steps = 3;
    double tolerance_deg = 1.0;
};

struct YawAssistCallbacks {
    // 请求一帧新雷达位置；返回空表示雷达/标定不可用或超时。
    std::function<std::optional<YawReading>()> measure;
    // 每次输出前复核：取消、急停、物理输入、许可撤回都必须返回false。
    std::function<bool()> permitted;
    // 只输出水平相对 counts；返回设备回执是否成功。
    std::function<bool(int counts)> move;
    // 命令后等待控制延时与画面回传。
    std::function<void()> wait_after_move;
};

struct YawAssistResult {
    bool attempted = false;
    bool available = false;
    bool canceled = false;
    bool aligned = false;
    int steps = 0;
    int total_counts = 0;
    double initial_delta_deg = 0;
    double final_delta_deg = 0;
    std::string reason;
};

// 只读雷达 yaw，2～3 步闭环到 ±1°；不重新实现许可/急停，全部由回调决定。
YawAssistResult assist_yaw(double target_game_yaw, const YawAssistConfig& config,
                           const YawAssistCallbacks& callbacks);
}

#endif
