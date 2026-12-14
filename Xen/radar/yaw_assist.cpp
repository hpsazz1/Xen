#include "radar/yaw_assist.h"
#include "radar/radar.h"

#include <algorithm>
#include <cmath>

namespace radar {
double yaw_delta(double target_screen_deg, double current_screen_deg) noexcept {
    if (!std::isfinite(target_screen_deg) || !std::isfinite(current_screen_deg)) return 0;
    double value = std::fmod(target_screen_deg - current_screen_deg,360.0);
    if (value > 180.0) value -= 360.0;
    if (value < -180.0) value += 360.0;
    return value;
}
YawAssistResult assist_yaw(double target_game_yaw, const YawAssistConfig& config,
                           const YawAssistCallbacks& callbacks) {
    YawAssistResult result;
    result.attempted = true;
    const auto target = target_screen_yaw(target_game_yaw);
    if (!callbacks.measure || !callbacks.permitted || !callbacks.move ||
        !std::isfinite(config.counts_per_degree) || config.counts_per_degree <= 0 ||
        !std::isfinite(config.maximum_counts_per_step) || config.maximum_counts_per_step < 1 ||
        config.maximum_steps <= 0 || !std::isfinite(config.tolerance_deg) || config.tolerance_deg < 0) {
        result.reason = "雷达粗转参数无效";
        return result;
    }
    auto reading = callbacks.measure();
    if (!reading) {
        result.reason = "雷达不可用或抓帧超时，跳过粗转";
        return result;
    }
    result.available = true;
    auto delta = yaw_delta(target,reading->yaw_screen_deg);
    result.initial_delta_deg = delta;
    result.final_delta_deg = delta;
    for (int step = 0; step < config.maximum_steps; ++step) {
        // 每步输出前重查许可；急停/取消/物理输入由调用方统一判定。
        if (!callbacks.permitted()) {
            result.canceled = true;
            result.reason = "雷达粗转已取消或许可已撤回";
            return result;
        }
        if (std::abs(delta) <= config.tolerance_deg) {
            result.aligned = true;
            result.final_delta_deg = delta;
            result.reason.clear();
            return result;
        }
        int counts = static_cast<int>(std::lround(delta * config.counts_per_degree));
        const int limit = static_cast<int>(std::floor(config.maximum_counts_per_step));
        counts = std::clamp(counts,-limit,limit);
        if (counts == 0) counts = delta > 0 ? 1 : -1;
        if (!callbacks.move(counts)) {
            result.reason = "雷达粗转鼠标命令未确认，跳过粗转";
            return result;
        }
        ++result.steps;
        result.total_counts += std::abs(counts);
        if (callbacks.wait_after_move) callbacks.wait_after_move();
        reading = callbacks.measure();
        if (!reading) {
            result.reason = "粗转后雷达帧超时，跳过剩余粗转";
            return result;
        }
        delta = yaw_delta(target,reading->yaw_screen_deg);
        result.final_delta_deg = delta;
    }
    result.final_delta_deg = delta;
    result.reason = "雷达粗转达到步数上限，仍交由ECC继续收敛";
    return result;
}
}
