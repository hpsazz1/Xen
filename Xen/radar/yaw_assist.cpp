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
        config.maximum_steps <= 0 || !std::isfinite(config.tolerance_deg) || config.tolerance_deg < 0 ||
        !std::isfinite(config.handoff_deadband_deg) || config.handoff_deadband_deg < 0 ||
        !std::isfinite(config.output_gain) || config.output_gain <= 0 || config.output_gain > 1 ||
        !std::isfinite(config.large_delta_deg) || config.large_delta_deg < 0 ||
        !std::isfinite(config.large_delta_gain) || config.large_delta_gain <= 0 ||
        config.large_delta_gain > 1 ||
        !std::isfinite(config.small_delta_deg) || config.small_delta_deg < 0 ||
        !std::isfinite(config.small_delta_gain) ||
        config.small_delta_gain <= 0 || config.small_delta_gain > 1 ||
        !std::isfinite(config.overshoot_gain_factor) ||
        config.overshoot_gain_factor <= 0 || config.overshoot_gain_factor > 1 ||
        config.maximum_consecutive_sign_flips < 1 ||
        !std::isfinite(config.minimum_gain) || config.minimum_gain <= 0 || config.minimum_gain > 1 ||
        config.maximum_no_progress_steps < 1 ||
        !std::isfinite(config.progress_epsilon_deg) || config.progress_epsilon_deg < 0) {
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
    double gain_scale = 1.0;
    int consecutive_flips = 0;
    int no_progress = 0;
    const double handoff_deadband = std::max(config.tolerance_deg,config.handoff_deadband_deg);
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
        if (std::abs(delta) <= handoff_deadband) {
            result.final_delta_deg = delta;
            result.reason = "雷达粗转已到测量死区，交由ECC精瞄";
            return result;
        }
        YawAssistStep record;
        record.index = step + 1;
        record.delta_before_deg = delta;
        // 小偏差降增益：接近目标时用半增益，给过冲和测量量化留出余量。
        double effective_gain = gain_scale *
            (config.large_delta_deg > 0 && std::abs(delta) > config.large_delta_deg
                ? config.large_delta_gain : config.output_gain);
        if (std::abs(delta) <= config.small_delta_deg)
            effective_gain *= config.small_delta_gain;
        record.gain_scale = effective_gain;
        int counts = static_cast<int>(std::lround(delta * config.counts_per_degree * effective_gain));
        const int limit = static_cast<int>(std::floor(config.maximum_counts_per_step));
        counts = std::clamp(counts,-limit,limit);
        if (counts == 0) counts = delta > 0 ? 1 : -1;
        record.counts = counts;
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
        const auto next_delta = yaw_delta(target,reading->yaw_screen_deg);
        record.delta_after_deg = next_delta;
        record.in_tolerance = std::abs(next_delta) <= config.tolerance_deg;
        const bool sign_flip = (delta > 0 && next_delta < 0) || (delta < 0 && next_delta > 0);
        record.sign_flip = sign_flip;
        bool stop = false;
        std::string stop_reason;
        const bool reached_deadband = std::abs(next_delta) <= handoff_deadband;
        if (record.in_tolerance) {
            // 已进入容差：下一轮先重查许可再确认aligned，不在这里跳过许可检查。
            consecutive_flips = 0;
            no_progress = 0;
        } else if (reached_deadband) {
            // 雷达测量量化决定无法再可靠区分更小误差；停止输出，交由图像精瞄。
            consecutive_flips = 0;
            no_progress = 0;
            stop = true;
            stop_reason = "雷达粗转已到测量死区，交由ECC精瞄";
        } else if (sign_flip) {
            ++result.sign_flips;
            ++consecutive_flips;
            // 越过目标说明步长偏大：减半步长再试；连续翻转则停止在稳定状态交给ECC。
            gain_scale = std::max(config.minimum_gain, gain_scale * config.overshoot_gain_factor);
            no_progress = 0;
            if (consecutive_flips >= config.maximum_consecutive_sign_flips) {
                stop = true;
                stop_reason = "雷达粗转连续符号翻转，已停止并交由ECC精瞄";
            }
        } else {
            consecutive_flips = 0;
            if (std::abs(next_delta) >= std::abs(delta) - config.progress_epsilon_deg) {
                ++no_progress;
                if (no_progress >= config.maximum_no_progress_steps) {
                    stop = true;
                    stop_reason = "雷达粗转误差无进展，已停止并交由ECC精瞄";
                }
            } else {
                no_progress = 0;
            }
        }
        delta = next_delta;
        result.final_delta_deg = delta;
        result.gain_scale = gain_scale;
        record.gain_scale_after = gain_scale;
        if (stop) {
            record.stopped = true;
            record.stop_reason = stop_reason;
        }
        if (callbacks.on_step) callbacks.on_step(record);
        if (stop) {
            result.reason = stop_reason;
            return result;
        }
    }
    result.final_delta_deg = delta;
    result.gain_scale = gain_scale;
    if (std::abs(delta) <= config.tolerance_deg) {
        if (!callbacks.permitted()) {
            result.canceled = true;
            result.reason = "雷达粗转已取消或许可已撤回";
            return result;
        }
        result.aligned = true;
        result.reason.clear();
        return result;
    }
    result.reason = "雷达粗转达到步数上限，仍交由ECC继续收敛";
    return result;
}
}
