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
    // 雷达角度按整像素量化，实测相邻格约 3°；进入该死区后不再做小幅
    // 往返修正，直接交给图像/ECC精瞄。0 表示沿用 tolerance_deg。
    double handoff_deadband_deg = 0.0;
    // 粗转输出比例；小于1时故意停在目标同侧，留出雷达量化误差余量避免过冲，
    // 剩余误差由图像/ECC继续收敛。
    double output_gain = 1.0;
    // 大角度段减少雷达往返：超过 large_delta_deg 时使用 large_delta_gain；
    // large_delta_deg=0 表示不启用。每步仍由调用方按单帧上限平滑分片。
    double large_delta_deg = 0.0;
    double large_delta_gain = 1.0;
    // 接近目标时降低增益，避免按满增益直出在测量量化/标定偏差下等幅振荡。
    double small_delta_deg = 3.0;
    double small_delta_gain = 0.5;
    // 检测到越过目标（符号翻转）后减半步长；连续翻转达到上限即停止并交给ECC。
    double overshoot_gain_factor = 0.5;
    int maximum_consecutive_sign_flips = 2;
    double minimum_gain = 0.25;
    // 连续多步误差幅值没有实质下降时停止，避免耗尽步数预算。
    int maximum_no_progress_steps = 3;
    double progress_epsilon_deg = 0.05;
};

struct YawAssistStep {
    int index = 0; // 第几次鼠标输出（从1开始）
    double delta_before_deg = 0;
    double delta_after_deg = 0;
    int counts = 0;
    double gain_scale = 1.0;       // 本步实际使用的总增益
    double gain_scale_after = 1.0; // 本步结束后的持续增益倍数
    bool sign_flip = false;        // 本步移动后误差越过目标
    bool in_tolerance = false;
    bool stopped = false;
    std::string stop_reason;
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
    // 可选：每一步测量后的遥测；应用层据此写逐步日志和 evidence。
    std::function<void(const YawAssistStep&)> on_step;
};

struct YawAssistResult {
    bool attempted = false;
    bool available = false;
    bool canceled = false;
    bool aligned = false;
    int steps = 0;
    int total_counts = 0;
    int sign_flips = 0;
    double gain_scale = 1.0;
    double initial_delta_deg = 0;
    double final_delta_deg = 0;
    std::string reason;
};

// 只读雷达 yaw，2～3 步闭环到 ±1°；不重新实现许可/急停，全部由回调决定。
YawAssistResult assist_yaw(double target_game_yaw, const YawAssistConfig& config,
                           const YawAssistCallbacks& callbacks);
}

#endif
