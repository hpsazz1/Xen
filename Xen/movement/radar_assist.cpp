#include "movement/radar_assist.h"

#include "log/log.h"
#include "radar/radar.h"
#include "radar/yaw_assist.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

namespace movement::radar_assist {
namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double wrap_signed_deg(double deg) noexcept {
    if (!std::isfinite(deg)) return 0.0;
    double v = std::fmod(deg + 180.0, 360.0);
    if (v < 0.0) v += 360.0;
    return v - 180.0;
}

bool ack(const KeyboardReceipt& r) noexcept {
    return r.disposition == KeyboardDisposition::ACKNOWLEDGED;
}

bool sleep_while_active(int total_ms, const std::function<bool()>& active) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, total_ms));
    while (Clock::now() < deadline) {
        if (!active || !active()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return active && active();
}

} // namespace

const char* state_name(State s) noexcept {
    switch (s) {
        case State::IDLE: return "idle";
        case State::NEARBY: return "nearby";
        case State::NEED_KNIFE: return "need_knife";
        case State::WALKING: return "walking";
        case State::ALIGNING_YAW: return "aligning_yaw";
        case State::RUNNING: return "running";
        case State::STUCK: return "stuck";
        case State::COMPLETED: return "completed";
        case State::FAILED: return "failed";
        case State::COOLDOWN: return "cooldown";
    }
    return "idle";
}

bool is_knife_weapon_name(const std::string& raw_name) noexcept {
    if (raw_name.empty()) return false;
    return raw_name == "weapon_knife" || raw_name == "weapon_knife_t" ||
        raw_name == "weapon_bayonet" || raw_name.starts_with("weapon_knife_");
}

bool is_holding_knife_snapshot(const weapon::WeaponSnapshot& snap,
                               std::chrono::steady_clock::time_point now) noexcept {
    if (!snap.identity_match || !snap.player_playing) return false;
    if (snap.player_health && *snap.player_health <= 0) return false;
    if (snap.status == weapon::Status::DISABLED ||
        snap.status == weapon::Status::UNAVAILABLE ||
        snap.status == weapon::Status::EXPIRED ||
        snap.status == weapon::Status::IDENTITY_MISMATCH ||
        snap.status == weapon::Status::PLAYER_INACTIVE) return false;
    if (snap.valid_until != std::chrono::steady_clock::time_point{} && now >= snap.valid_until)
        return false;
    return snap.state == weapon::WeaponState::ACTIVE && is_knife_weapon_name(snap.raw_name);
}

bool is_health_dropped(std::optional<int> start_health,
                       std::optional<int> current_health) noexcept {
    if (current_health && *current_health <= 0) return true;
    return start_health && current_health && *current_health < *start_health;
}

bool has_manual_override_input(const InputSnapshot& snap) noexcept {
    if (!snap.state_valid) return false;
    return snap.virtual_keys[0x01] || snap.virtual_keys[0x02] ||
        snap.virtual_keys['W'] || snap.virtual_keys['A'] ||
        snap.virtual_keys['S'] || snap.virtual_keys['D'];
}

WalkCommand compute_walk_command(double rx, double ry, double yaw_game_deg,
                                 double target_x, double target_y,
                                 double pos_tolerance_u) noexcept {
    WalkCommand cmd;
    if (!std::isfinite(rx) || !std::isfinite(ry) || !std::isfinite(yaw_game_deg) ||
        !std::isfinite(target_x) || !std::isfinite(target_y) || !std::isfinite(pos_tolerance_u)) {
        return cmd;
    }
    const double dx = target_x - rx;
    const double dy = target_y - ry;
    const double dist = std::hypot(dx, dy);
    cmd.distance_u = dist;
    if (dist <= pos_tolerance_u) {
        cmd.settled = true;
        return cmd;
    }
    const double desired_game_yaw = std::atan2(dy, dx) * radar::kDegreesPerRadian;
    // CS2 中向左转 yaw 增大，因此 relative > 0 表示目标在左侧（按 A），< 0 表示目标在右侧（按 D）。
    const double rel = wrap_signed_deg(desired_game_yaw - yaw_game_deg);
    cmd.relative_angle_deg = rel;

    // 8 方向斜走扇区（每 45° 一档），直线趋近锚点。
    if (rel >= -22.5 && rel < 22.5) {
        cmd.w = true;
    } else if (rel >= 22.5 && rel < 67.5) {
        cmd.w = true; cmd.a = true;
    } else if (rel >= 67.5 && rel < 112.5) {
        cmd.a = true;
    } else if (rel >= 112.5 && rel < 157.5) {
        cmd.s = true; cmd.a = true;
    } else if (rel >= 157.5 || rel < -157.5) {
        cmd.s = true;
    } else if (rel >= -157.5 && rel < -112.5) {
        cmd.s = true; cmd.d = true;
    } else if (rel >= -112.5 && rel < -67.5) {
        cmd.d = true;
    } else {
        cmd.w = true; cmd.d = true;
    }

    // 基于 CS2 实测静止起步位移（跑速 250 u/s，静步 130 u/s）分 5 档脉冲：
    // 远场大步快进，近场静步细调，每次松键后预留 120–140ms 滑行停稳与新雷达帧回传。
    if (dist > 45.0) {
        cmd.shift = false;
        cmd.pulse_ms = 150;
        cmd.interval_ms = 290;
    } else if (dist > 22.0) {
        cmd.shift = false;
        cmd.pulse_ms = 90;
        cmd.interval_ms = 225;
    } else if (dist > 10.0) {
        cmd.shift = true;
        cmd.pulse_ms = 100;
        cmd.interval_ms = 230;
    } else if (dist > 4.5) {
        cmd.shift = true;
        cmd.pulse_ms = 60;
        cmd.interval_ms = 185;
    } else {
        cmd.shift = true;
        cmd.pulse_ms = 35;
        cmd.interval_ms = 155;
    }
    return cmd;
}

std::uint8_t opposite_wasd_mask(std::uint8_t mask) noexcept {
    std::uint8_t opp = 0;
    if (mask & 1U) opp |= 4U;
    if (mask & 4U) opp |= 1U;
    if (mask & 2U) opp |= 8U;
    if (mask & 8U) opp |= 2U;
    return opp;
}

namespace {
std::uint8_t wasd_mask_from_rel_deg(double rel_deg, std::uint8_t prev_mask) noexcept {
    // 8 方向中心角（度）：W=0, W+A=45, A=90, S+A=135, S=180, S+D=-135, D=-90, W+D=-45
    static constexpr std::uint8_t kMasks[8] = {1, 3, 2, 6, 4, 12, 8, 9};
    static constexpr double kCenters[8] = {0.0, 45.0, 90.0, 135.0, 180.0, -135.0, -90.0, -45.0};
    // 在扇区边界加入 ±6° 滞回，避免连续滑行时在相邻方向键之间来回抖动。
    if (prev_mask != 0) {
        for (int i = 0; i < 8; ++i) {
            if (kMasks[i] == prev_mask) {
                if (std::abs(wrap_signed_deg(rel_deg - kCenters[i])) <= 28.5) return prev_mask;
                break;
            }
        }
    }
    int best_idx = 0;
    double best_err = 360.0;
    for (int i = 0; i < 8; ++i) {
        const double err = std::abs(wrap_signed_deg(rel_deg - kCenters[i]));
        if (err < best_err) { best_err = err; best_idx = i; }
    }
    return kMasks[best_idx];
}

// 平滑梯形加减速水平转向（dy 恒为 0）：避免自瞄低限幅导致的慢速拖沓，模拟人手顺滑转视角。
bool smooth_horizontal_move(IMouseController& device,
                            int total_counts,
                            const CycleConfig& cfg,
                            const std::function<bool()>& active) {
    if (total_counts == 0) return true;
    const int sign = total_counts > 0 ? 1 : -1;
    const int total = std::abs(total_counts);
    const int max_chunk = std::clamp(cfg.max_counts_per_chunk, 10, 52);
    const int min_chunk = std::min(6, max_chunk);
    int sent = 0;
    while (sent < total) {
        if (!active()) return false;
        const int remaining = total - sent;
        const double progress = static_cast<double>(sent) / static_cast<double>(total);
        double scale = 1.0;
        if (total > max_chunk * 3) {
            if (progress < 0.15) scale = 0.25 + 0.75 * (progress / 0.15);
            else if (progress > 0.78) scale = 0.20 + 0.80 * ((1.0 - progress) / 0.22);
        }
        const int target_chunk = std::clamp(
            static_cast<int>(std::lround(max_chunk * scale)), min_chunk, max_chunk);
        const int chunk = std::min(remaining, target_chunk);
        if (!device.move({sign * chunk, 0}).succeeded) return false;
        sent += chunk;
        if (sent < total && cfg.chunk_interval_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(cfg.chunk_interval_ms));
        }
    }
    return true;
}
} // namespace

CycleResult run_assist_cycle(IMouseController& device,
                             const radar::MovementAnchor& anchor,
                             const movement::timeline::Plan& plan,
                             const movement::Config& move_config,
                             const CycleConfig& cfg,
                             const CycleCallbacks& cb) noexcept {
    CycleResult result;
    bool keyboard_debt = false;
    const auto notify = [&](State st, const std::string& msg, double dist, double dyaw) {
        if (cb.on_state) cb.on_state(st, msg, dist, dyaw);
    };
    const auto resolve_cancel_message = [&](const char* fallback) {
        if (cb.cancel_reason) {
            const auto custom = cb.cancel_reason();
            if (!custom.empty()) return custom;
        }
        return std::string(fallback);
    };
    const auto cleanup_keys = [&]() {
        if (!keyboard_debt) return true;
        const bool ok = ack(device.cleanup_wasd_keyboard());
        if (ok) keyboard_debt = false;
        return ok;
    };
    // 等待有效且新鲜（可选要求 frame_seq > min_seq）的雷达帧；自动容忍单帧检测瞬断。
    const auto wait_valid_position = [&](std::uint64_t min_seq, int timeout_ms,
                                         bool& canceled_out) -> std::optional<radar::Position> {
        canceled_out = false;
        const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(30, timeout_ms));
        while (true) {
            if (!cb.active()) { canceled_out = true; return std::nullopt; }
            const auto p = cb.latest_position();
            if (p && p->valid && p->refined && p->age_ms <= cfg.position_max_age_ms &&
                (min_seq == 0 || p->frame_seq == 0 || p->frame_seq > min_seq)) {
                return p;
            }
            if (Clock::now() >= deadline) return std::nullopt;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    try {
        if (!cb.active || !cb.latest_position || !cb.request_yaw) {
            result.message = "身法助手回调缺失";
            return result;
        }
        if (!device.supports_wasd_keyboard() || !device.supports_left_shift_key()) {
            result.message = "设备不支持身法走位键盘输出";
            return result;
        }
        const double deg_per_count = move_config.sensitivity * move_config.yaw_degrees_per_count;
        if (!std::isfinite(deg_per_count) || deg_per_count <= 0.0) {
            result.message = "灵敏度或 m_yaw 配置无效";
            return result;
        }

        const auto run_yaw_align = [&](double target_tol_deg, int max_steps, bool& ok_out) -> bool {
            ok_out = false;
            radar::YawAssistConfig ycfg;
            ycfg.counts_per_degree = 1.0 / deg_per_count;
            ycfg.maximum_counts_per_step = std::clamp(ycfg.counts_per_degree * 135.0, 20.0, 4500.0);
            ycfg.maximum_steps = max_steps;
            ycfg.tolerance_deg = target_tol_deg;
            ycfg.handoff_deadband_deg = 0.0;
            ycfg.output_gain = 0.90;
            ycfg.large_delta_deg = 25.0;
            ycfg.large_delta_gain = 0.95;
            ycfg.small_delta_deg = 2.5;
            ycfg.small_delta_gain = 0.75;
            ycfg.maximum_consecutive_sign_flips = 2;
            ycfg.maximum_no_progress_steps = 3;

            radar::YawAssistCallbacks ycb;
            ycb.measure = [&]() {
                return cb.request_yaw(std::chrono::milliseconds(cfg.yaw_frame_timeout_ms));
            };
            ycb.permitted = cb.active;
            ycb.move = [&](int counts) {
                return smooth_horizontal_move(device, counts, cfg, cb.active);
            };
            ycb.wait_after_move = [&]() {
                sleep_while_active(cfg.yaw_wait_after_move_ms, cb.active);
            };

            const auto yres = radar::assist_yaw(anchor.yaw, ycfg, ycb);
            result.yaw_steps += yres.steps;
            result.final_yaw_delta_deg = yres.final_delta_deg;
            if (yres.canceled) {
                result.canceled = true;
                result.final_state = State::IDLE;
                result.message = resolve_cancel_message("视角对齐期间已中止并停止");
                return false;
            }
            ok_out = yres.aligned || std::abs(yres.final_delta_deg) <= target_tol_deg + 0.35;
            if (!ok_out) {
                result.final_state = State::FAILED;
                result.message = yres.reason.empty() ? "水平视角未收敛到容差内" : yres.reason;
                notify(State::FAILED, result.message, result.final_distance_u, result.final_yaw_delta_deg);
            }
            return true;
        };

        // --- 阶段 0：平滑水平预转向（先面向起跳方向再走位，彻底消除走完转头引起的雷达圆心偏移） ---
        {
            bool canceled = false;
            const auto init_pos = wait_valid_position(0, cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                result.canceled = true;
                result.final_state = State::IDLE;
                result.message = resolve_cancel_message("已中止并停止");
                return result;
            }
            if (!init_pos) {
                result.final_state = State::FAILED;
                result.message = "雷达位置无效或已过期，停止走位";
                return result;
            }
            const double init_dist = std::hypot(anchor.x - init_pos->world_x, anchor.y - init_pos->world_y);
            const double init_dyaw = wrap_signed_deg(anchor.yaw - init_pos->yaw_game_deg);
            result.final_distance_u = init_dist;
            result.final_yaw_delta_deg = init_dyaw;
            if (init_dist > anchor.walk_radius_u + 15.0) {
                result.final_state = State::FAILED;
                result.message = "超出自动走位范围，已停止";
                return result;
            }
            if (std::abs(init_dyaw) > 2.5) {
                notify(State::ALIGNING_YAW, "平滑转向起跳朝向", init_dist, init_dyaw);
                bool pre_ok = false;
                if (!run_yaw_align(1.5, 3, pre_ok)) return result;
                // 预转未完全进 1.5° 不直接失败，后续到位后仍有最终精对。
            }
        }

        // 阶段 1 & 2 最多允许一次位置微补闭环。
        for (int outer_attempt = 0; outer_attempt < 2; ++outer_attempt) {
            // --- 阶段 1A：远中场丝滑连续滑行 + 反向键急停刹车（无一顿一顿脉冲） ---
            bool canceled = false;
            auto cur_pos = wait_valid_position(0, cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                result.canceled = true;
                result.final_state = State::IDLE;
                result.message = resolve_cancel_message("已中止并停止走位");
                result.cleanup_known = cleanup_keys();
                return result;
            }
            if (!cur_pos) {
                result.final_state = State::FAILED;
                result.message = "雷达位置无效或已过期，停止走位";
                result.cleanup_known = cleanup_keys();
                return result;
            }
            double cur_dist = std::hypot(anchor.x - cur_pos->world_x, anchor.y - cur_pos->world_y);
            double cur_dyaw = wrap_signed_deg(anchor.yaw - cur_pos->yaw_game_deg);
            result.final_distance_u = cur_dist;
            result.final_yaw_delta_deg = cur_dyaw;

            if (cfg.continuous_glide && cur_dist > cfg.glide_stop_dist_u) {
                notify(State::WALKING, "丝滑走位中", cur_dist, cur_dyaw);
                std::uint8_t active_mask = 0;
                bool active_shift = false;
                bool shift_engaged = false;
                double glide_best_dist = cur_dist;
                double prev_frame_dist = cur_dist;
                std::uint64_t prev_frame_seq = cur_pos->frame_seq;
                auto prev_frame_time = Clock::now();
                double closing_speed = 0.0;
                const auto glide_start = Clock::now();
                auto last_progress_time = glide_start;
                auto last_valid_time = glide_start;
                bool hit_stuck = false;

                while (true) {
                    if (!cb.active()) {
                        result.canceled = true;
                        result.final_state = State::IDLE;
                        result.message = resolve_cancel_message("走位途中已中止并释放");
                        result.cleanup_known = cleanup_keys();
                        return result;
                    }
                    const auto now = Clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - glide_start).count() >= cfg.glide_max_ms) {
                        hit_stuck = true;
                        break;
                    }
                    const auto p = cb.latest_position();
                    if (!p || !p->valid || !p->refined || p->age_ms > cfg.position_max_age_ms) {
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_valid_time).count() >
                            cfg.radar_glitch_grace_ms) {
                            result.final_state = State::FAILED;
                            result.message = "雷达位置持续无效，停止走位";
                            result.cleanup_known = cleanup_keys();
                            return result;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(12));
                        continue;
                    }
                    last_valid_time = now;
                    cur_pos = p;
                    const double dx = anchor.x - p->world_x;
                    const double dy = anchor.y - p->world_y;
                    cur_dist = std::hypot(dx, dy);
                    cur_dyaw = wrap_signed_deg(anchor.yaw - p->yaw_game_deg);
                    result.final_distance_u = cur_dist;
                    result.final_yaw_delta_deg = cur_dyaw;

                    if (cur_dist > anchor.walk_radius_u + 20.0) {
                        result.final_state = State::FAILED;
                        result.message = "超出自动走位范围，已停止";
                        result.cleanup_known = cleanup_keys();
                        return result;
                    }
                    if (p->frame_seq == 0 || p->frame_seq != prev_frame_seq) {
                        const double dt_s = std::chrono::duration<double>(now - prev_frame_time).count();
                        if (dt_s > 0.015) {
                            closing_speed = std::clamp((prev_frame_dist - cur_dist) / dt_s, 0.0, 280.0);
                        }
                        prev_frame_dist = cur_dist;
                        prev_frame_seq = p->frame_seq;
                        prev_frame_time = now;
                    }
                    if (cur_dist <= glide_best_dist - 3.5) {
                        glide_best_dist = cur_dist;
                        last_progress_time = now;
                    } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress_time).count() >=
                               cfg.glide_stuck_ms) {
                        hit_stuck = true;
                        break;
                    }

                    // 预测刹车点：进入停止半径或下一帧即将越过锚点时，立刻切入 55ms 反向键急停。
                    const bool near_stop = cur_dist <= cfg.glide_stop_dist_u;
                    const bool predictive_stop = cur_dist <= 22.0 && closing_speed > 40.0 &&
                        (cur_dist - closing_speed * 0.085) <= 3.0;
                    const bool passed_closest = cur_dist <= 20.0 && cur_dist > glide_best_dist + 2.0;
                    if (near_stop || predictive_stop || passed_closest) break;

                    if (cur_dist <= cfg.glide_shift_dist_u) shift_engaged = true;
                    const double desired_yaw = std::atan2(dy, dx) * radar::kDegreesPerRadian;
                    const double rel = wrap_signed_deg(desired_yaw - p->yaw_game_deg);
                    const std::uint8_t want_mask = wasd_mask_from_rel_deg(rel, active_mask);

                    keyboard_debt = true;
                    if (shift_engaged != active_shift) {
                        if (!ack(device.set_left_shift_key(shift_engaged))) {
                            result.message = "Shift 状态切换未确认";
                            result.cleanup_known = cleanup_keys();
                            return result;
                        }
                        active_shift = shift_engaged;
                    }
                    if (want_mask != active_mask) {
                        if (!ack(device.set_wasd_keyboard(want_mask))) {
                            result.message = "方向键输出未确认";
                            result.cleanup_known = cleanup_keys();
                            return result;
                        }
                        active_mask = want_mask;
                        ++result.walk_steps;
                    }
                    notify(State::WALKING, shift_engaged ? "平滑减速靠近中" : "丝滑走位中", cur_dist, cur_dyaw);
                    std::this_thread::sleep_for(std::chrono::milliseconds(12));
                }

                if (hit_stuck) {
                    result.stuck = true;
                    result.final_state = State::STUCK;
                    result.message = "路径受阻（连续移动未靠近），请避开障碍后重试";
                    result.cleanup_known = cleanup_keys();
                    notify(State::STUCK, result.message, cur_dist, cur_dyaw);
                    return result;
                }

                // 反向键急停刹车：55ms 反推消掉残余滑行速度，实现干脆停稳。
                if (active_shift) {
                    (void)ack(device.set_left_shift_key(false));
                    active_shift = false;
                }
                const std::uint8_t brake_mask = opposite_wasd_mask(active_mask);
                if (brake_mask != 0 && cfg.brake_pulse_ms > 0) {
                    if (ack(device.set_wasd_keyboard(brake_mask))) {
                        if (!sleep_while_active(cfg.brake_pulse_ms, cb.active)) {
                            result.canceled = true;
                            result.final_state = State::IDLE;
                            result.message = resolve_cancel_message("刹车期间已中止并释放");
                            result.cleanup_known = cleanup_keys();
                            return result;
                        }
                    }
                }
                if (!ack(device.set_wasd_keyboard(0))) {
                    result.message = "方向键释放未确认";
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                // 先等待刹停残速归零，再抓取松键停稳之后的全新有效雷达帧。
                if (!sleep_while_active(110, cb.active)) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("停稳期间已中止并停止");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                const auto post_brake_pos = cb.latest_position();
                const std::uint64_t release_seq = post_brake_pos ? post_brake_pos->frame_seq : 0;
                (void)wait_valid_position(release_seq, cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("停稳期间已中止并停止");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
            }

            // --- 阶段 1B：近距精密收口（通常仅需 0–2 下轻点 Shift，每步严格等松键后的新有效帧） ---
            double best_dist = 1e9;
            int no_progress_steps = 0;
            bool pos_ready = false;

            for (int step = 0; step < cfg.max_walk_steps; ++step) {
                const auto pos = wait_valid_position(0, cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("已中止并停止走位");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                if (!pos) {
                    result.final_state = State::FAILED;
                    result.message = "雷达位置持续无效，停止走位";
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                const auto walk = compute_walk_command(
                    pos->world_x, pos->world_y, pos->yaw_game_deg,
                    anchor.x, anchor.y, anchor.pos_tolerance_u);
                cur_dyaw = wrap_signed_deg(anchor.yaw - pos->yaw_game_deg);
                result.final_distance_u = walk.distance_u;
                result.final_yaw_delta_deg = cur_dyaw;

                if (walk.distance_u > anchor.walk_radius_u + 15.0) {
                    result.final_state = State::FAILED;
                    result.message = "超出自动走位范围，已停止";
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                if (walk.settled) {
                    pos_ready = true;
                    break;
                }

                const double need_progress = (walk.distance_u > 12.0)
                    ? cfg.stuck_progress_u
                    : std::min(cfg.stuck_progress_u, 0.40);
                if (walk.distance_u <= best_dist - need_progress) {
                    best_dist = walk.distance_u;
                    no_progress_steps = 0;
                } else if (step > 0) {
                    ++no_progress_steps;
                    if (no_progress_steps >= cfg.stuck_step_limit) {
                        result.stuck = true;
                        result.final_state = State::STUCK;
                        result.message = "路径受阻（连续微调未靠近），请避开障碍后重试";
                        result.cleanup_known = cleanup_keys();
                        notify(State::STUCK, result.message, walk.distance_u, cur_dyaw);
                        return result;
                    }
                } else {
                    best_dist = walk.distance_u;
                }

                notify(State::WALKING, "微调站位中", walk.distance_u, cur_dyaw);

                const std::uint8_t wasd_mask =
                    (walk.w ? 1 : 0) | (walk.a ? 2 : 0) | (walk.s ? 4 : 0) | (walk.d ? 8 : 0);
                // 比例脉宽：近距按剩余距离平滑缩放，避免固定过长过冲或过短龟速。
                const int pulse_ms = (walk.distance_u <= 16.0)
                    ? std::clamp(static_cast<int>(std::lround(walk.distance_u * 10.5 + 20.0)), 28, 95)
                    : walk.pulse_ms;
                const bool use_shift = walk.distance_u <= 22.0 ? true : walk.shift;

                keyboard_debt = true;
                if (use_shift) {
                    if (!ack(device.set_left_shift_key(true))) {
                        result.message = "Shift 按下未确认";
                        result.cleanup_known = cleanup_keys();
                        return result;
                    }
                }
                if (!ack(device.set_wasd_keyboard(wasd_mask))) {
                    result.message = "方向键按下未确认";
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                ++result.walk_steps;

                const bool pulse_ok = sleep_while_active(pulse_ms, cb.active);
                const bool rel_ok = ack(device.set_wasd_keyboard(0)) &&
                    (!use_shift || ack(device.set_left_shift_key(false)));
                if (!rel_ok) {
                    result.message = "方向键释放未确认";
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                if (!pulse_ok) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("走位途中已中止并释放");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                // 先等 Shift 残余滑行归零，再记录帧序号并等待停稳后的全新有效雷达帧。
                if (!sleep_while_active(95, cb.active)) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("走位间隔中已中止并停止");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
                const auto seq_after_rel = cb.latest_position();
                const std::uint64_t rel_seq = seq_after_rel ? seq_after_rel->frame_seq : 0;
                (void)wait_valid_position(rel_seq, cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = resolve_cancel_message("走位间隔中已中止并停止");
                    result.cleanup_known = cleanup_keys();
                    return result;
                }
            }

            if (!cleanup_keys()) {
                result.cleanup_known = false;
                result.final_state = State::FAILED;
                result.message = "走位结束键盘清理未确认";
                return result;
            }
            if (!pos_ready) {
                result.stuck = true;
                result.final_state = State::STUCK;
                result.message = "走位达到步数上限仍未到位，已停止";
                notify(State::STUCK, result.message, result.final_distance_u, result.final_yaw_delta_deg);
                return result;
            }

            // 强制停稳等待（即使 walk_steps==0，也消掉玩家刚松键按 E 时的残余滑行速度）。
            if (!sleep_while_active(cfg.settle_wait_ms, cb.active)) {
                result.canceled = true;
                result.final_state = State::IDLE;
                result.message = resolve_cancel_message("停稳期间已中止并停止");
                return result;
            }

            // --- 阶段 2：最终水平 yaw 精对（不动 pitch，dy 恒为 0；已预转通常仅需 0–1 步） ---
            notify(State::ALIGNING_YAW, "水平视角精对中", result.final_distance_u, result.final_yaw_delta_deg);
            bool yaw_ok = false;
            if (!run_yaw_align(anchor.yaw_tolerance_deg, cfg.yaw_max_steps, yaw_ok)) return result;
            if (!yaw_ok) return result;

            // 起跑前在最终朝向下严格复核位置（容忍单帧瞬断）。
            const auto check_pos = wait_valid_position(0, cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                result.canceled = true;
                result.final_state = State::IDLE;
                result.message = resolve_cancel_message("起跑复核期间已中止");
                return result;
            }
            if (!check_pos) {
                result.final_state = State::FAILED;
                result.message = "起跑前雷达复核无效";
                return result;
            }
            const double final_dist = std::hypot(anchor.x - check_pos->world_x, anchor.y - check_pos->world_y);
            result.final_distance_u = final_dist;
            if (final_dist <= anchor.pos_tolerance_u) break;
            if (outer_attempt == 1) {
                if (final_dist <= anchor.pos_tolerance_u + 0.25) break;
                result.final_state = State::FAILED;
                result.message = "起跑前位置复核超差，取消起跳";
                return result;
            }
        }

        // --- 阶段 3：调用现役 movement::timeline::run_plan 执行身法 ---
        notify(State::RUNNING, "身法执行中", result.final_distance_u, result.final_yaw_delta_deg);
        movement::timeline::Callbacks tcb;
        tcb.permitted = cb.active;
        tcb.canceled = [&]() { return !cb.active(); };
        const auto tres = movement::timeline::run_plan(device, plan, move_config, tcb);
        result.cleanup_known = tres.cleanup_known;
        if (!tres.cleanup_known) {
            result.final_state = State::FAILED;
            result.message = "身法执行后按键释放未确认";
            return result;
        }
        if (tres.outcome == movement::timeline::Outcome::COMPLETED) {
            result.completed = true;
            result.final_state = State::COMPLETED;
            result.message = "身法执行完成";
            notify(State::COMPLETED, result.message, 0.0, 0.0);
        } else if (tres.outcome == movement::timeline::Outcome::CANCELED) {
            result.canceled = true;
            result.final_state = State::IDLE;
            result.message = resolve_cancel_message("身法已中途取消并释放输入");
        } else {
            result.final_state = State::FAILED;
            result.message = tres.error.empty() ? "身法执行失败" : tres.error;
            notify(State::FAILED, result.message, result.final_distance_u, result.final_yaw_delta_deg);
        }
        return result;
    } catch (const std::exception& ex) {
        result.cleanup_known = cleanup_keys();
        result.final_state = State::FAILED;
        result.message = std::string("身法助手异常：") + ex.what();
        return result;
    } catch (...) {
        result.cleanup_known = cleanup_keys();
        result.final_state = State::FAILED;
        result.message = "身法助手发生未知异常";
        return result;
    }
}

struct Service::Impl {
    std::shared_ptr<radar::Service> radar;
    std::shared_ptr<weapon::GsiReceiver> gsi;
    std::filesystem::path plans_root;

    mutable std::mutex ctx_mutex;
    AppConfig config;
    std::shared_ptr<IMouseController> device;
    bool blocked = true;

    mutable std::mutex hud_mutex;
    std::string hud_payload = R"({"matched":false,"state":"idle"})";

    std::atomic<bool> running{false};
    std::atomic<bool> output_active{false};
    std::thread worker;

    // 方案简单缓存，避免每 10ms 重读磁盘；按 mtime 自动刷新。
    struct CachedPlan {
        std::filesystem::file_time_type mtime{};
        movement::timeline::Plan plan;
        bool valid = false;
    };
    std::map<std::string, CachedPlan> plan_cache;

    bool load_plan(const std::string& plan_file, movement::timeline::Plan& out, std::string& error) {
        const auto full = plans_root / std::filesystem::u8path(plan_file);
        std::error_code ec;
        const auto mtime = std::filesystem::last_write_time(full, ec);
        if (ec) {
            error = "身法方案文件不存在：" + plan_file;
            return false;
        }
        auto it = plan_cache.find(plan_file);
        if (it != plan_cache.end() && it->second.valid && it->second.mtime == mtime) {
            out = it->second.plan;
            return true;
        }
        try {
            std::ifstream input(full, std::ios::binary);
            if (!input) { error = "身法方案不可读"; return false; }
            Json doc;
            input >> doc;
            movement::timeline::Plan parsed;
            if (!movement::timeline::parse_plan(doc, parsed, error)) return false;
            plan_cache[plan_file] = CachedPlan{mtime, parsed, true};
            out = std::move(parsed);
            return true;
        } catch (const std::exception& ex) {
            error = std::string("身法方案解析失败：") + ex.what();
            return false;
        }
    }

    void publish_hud(const Json& doc) {
        std::lock_guard lock(hud_mutex);
        hud_payload = doc.dump();
    }

    void loop() {
        bool prev_trigger_held = false;
        State sticky_state = State::IDLE;
        std::string sticky_msg;
        Clock::time_point sticky_until{};

        while (running.load(std::memory_order_relaxed)) {
            AppConfig cfg;
            std::shared_ptr<IMouseController> dev;
            bool blocked_now = true;
            {
                std::lock_guard lock(ctx_mutex);
                cfg = config;
                dev = device;
                blocked_now = blocked;
            }

            const bool enabled = cfg.keyboard.movement_assist_enabled &&
                !cfg.keyboard.movement_assist_virtual_keys.empty();

            // 检查触发键上升沿、急停状态与物理手动干预（左/右键或 WASD）
            bool trigger_held = false;
            bool emergency_held = false;
            bool manual_override = false;
            bool device_ready = false;
            if (dev && dev->status() == MouseStatus::READY && dev->output_owner_exclusive()) {
                InputSnapshot snap;
                if (dev->poll_input(snap) && snap.state_valid) {
                    device_ready = true;
                    manual_override = has_manual_override_input(snap);
                    for (int vk : cfg.keyboard.movement_assist_virtual_keys)
                        if (vk > 0 && vk < 256 && snap.virtual_keys[static_cast<std::size_t>(vk)])
                            trigger_held = true;
                    for (int vk : cfg.keyboard.emergency_virtual_keys)
                        if (vk > 0 && vk < 256 && snap.virtual_keys[static_cast<std::size_t>(vk)])
                            emergency_held = true;
                }
            }
            const bool trigger_pressed_edge = trigger_held && !prev_trigger_held;
            prev_trigger_held = trigger_held;

            const auto pos = radar ? radar->latest(Clock::now()) : std::nullopt;
            const auto anchors = radar ? radar->movement_anchors() : std::vector<radar::MovementAnchor>{};
            const auto weapon_snap = gsi ? gsi->snapshot() : weapon::WeaponSnapshot{};
            const bool holding_knife = is_holding_knife_snapshot(weapon_snap, Clock::now());

            if (!enabled || !pos || !pos->valid || !pos->refined || pos->age_ms > 1500 || anchors.empty()) {
                publish_hud({{"matched", false}, {"state", "idle"}, {"enabled", enabled}});
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }

            const auto match = radar::select_movement_anchor(anchors, pos->map, pos->world_x, pos->world_y);
            if (!match) {
                publish_hud({{"matched", false}, {"state", "idle"}, {"enabled", enabled}});
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }

            const auto& anchor = match->anchor;
            const double dist = match->distance_units;
            const double dyaw = wrap_signed_deg(anchor.yaw - pos->yaw_game_deg);
            const bool in_walk_range = anchor.allow_auto_walk && dist <= anchor.walk_radius_u;
            const bool need_knife = anchor.required_weapon == "knife" && !holding_knife;

            const auto now = Clock::now();
            State view_state = need_knife ? State::NEED_KNIFE : State::NEARBY;
            std::string view_msg = need_knife
                ? "请切刀后再按 E 触发"
                : (in_walk_range ? "持刀轻按 E 丝滑走位并起跳（再按/操作/掉血即停）" : "靠近点位后持刀轻按 E");
            if (now < sticky_until) {
                view_state = sticky_state;
                view_msg = sticky_msg;
            }

            const auto make_hud = [&](State st, const std::string& msg, double d, double dy) {
                return Json{
                    {"matched", true},
                    {"enabled", true},
                    {"anchor_id", anchor.id},
                    {"group", anchor.group},
                    {"name", anchor.name},
                    {"plan_file", anchor.plan_file},
                    {"distance", std::round(d * 10.0) / 10.0},
                    {"yaw_delta", std::round(dy * 10.0) / 10.0},
                    {"target_yaw", anchor.yaw},
                    {"pos_tolerance", anchor.pos_tolerance_u},
                    {"yaw_tolerance", anchor.yaw_tolerance_deg},
                    {"holding_knife", holding_knife},
                    {"in_walk_range", in_walk_range},
                    {"state", state_name(st)},
                    {"message", msg},
                };
            };

            publish_hud(make_hud(view_state, view_msg, dist, dyaw));

            // 单击触发（上升沿）：若此刻手指正按着 WASD 或左右键，先提示松开避免抢输入。
            if (trigger_pressed_edge && !blocked_now && !emergency_held &&
                device_ready && !need_knife && in_walk_range && cfg.mouse.allow_send_input) {
                if (manual_override) {
                    sticky_state = State::NEARBY;
                    sticky_msg = "请先松开方向键/鼠标键后再触发";
                    sticky_until = Clock::now() + std::chrono::milliseconds(1200);
                    publish_hud(make_hud(sticky_state, sticky_msg, dist, dyaw));
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    continue;
                }
                movement::timeline::Plan plan;
                std::string plan_err;
                if (!load_plan(anchor.plan_file, plan, plan_err)) {
                    LOG_WARN("movement", "身法方案加载失败: {}", plan_err);
                    sticky_state = State::FAILED;
                    sticky_msg = plan_err;
                    sticky_until = Clock::now() + std::chrono::seconds(2);
                    publish_hud(make_hud(State::FAILED, plan_err, dist, dyaw));
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    continue;
                }

                const std::optional<int> start_health = weapon_snap.player_health;
                std::atomic<bool> trigger_released_since_start{false};
                std::mutex reason_mutex;
                std::string abort_reason;
                const auto set_abort_reason = [&](const char* msg) {
                    std::lock_guard lock(reason_mutex);
                    if (abort_reason.empty()) abort_reason = msg;
                };

                output_active.store(true, std::memory_order_release);
                CycleCallbacks cb;
                cb.active = [&]() -> bool {
                    if (!running.load(std::memory_order_relaxed)) return false;
                    AppConfig cur_cfg;
                    std::shared_ptr<IMouseController> cur_dev;
                    bool cur_blocked = true;
                    {
                        std::lock_guard lock(ctx_mutex);
                        cur_cfg = config;
                        cur_dev = device;
                        cur_blocked = blocked;
                    }
                    if (cur_blocked || !cur_cfg.keyboard.movement_assist_enabled ||
                        !cur_cfg.mouse.allow_send_input || !cur_dev || cur_dev != dev ||
                        cur_dev->status() != MouseStatus::READY || !cur_dev->output_owner_exclusive()) {
                        set_abort_reason("运行许可撤销或被其他模块抢占，已停止");
                        return false;
                    }
                    InputSnapshot snap;
                    if (!cur_dev->poll_input(snap) || !snap.state_valid) {
                        set_abort_reason("键鼠监听状态无效，已停止");
                        return false;
                    }
                    for (int vk : cur_cfg.keyboard.emergency_virtual_keys)
                        if (vk > 0 && vk < 256 && snap.virtual_keys[static_cast<std::size_t>(vk)]) {
                            set_abort_reason("触发安全急停，已中止");
                            return false;
                        }
                    // ② 物理左/右键或 WASD 主动让权
                    if (has_manual_override_input(snap)) {
                        set_abort_reason("检测到手动操作（左/右键或 WASD），已让权停止");
                        return false;
                    }
                    // 单击启停：首次抬起触发键后，再次按下触发键即手动取消
                    bool still_held = false;
                    for (int vk : cur_cfg.keyboard.movement_assist_virtual_keys)
                        if (vk > 0 && vk < 256 && snap.virtual_keys[static_cast<std::size_t>(vk)])
                            still_held = true;
                    if (!still_held) {
                        trigger_released_since_start.store(true, std::memory_order_relaxed);
                    } else if (trigger_released_since_start.load(std::memory_order_relaxed)) {
                        set_abort_reason("已手动取消身法并释放");
                        return false;
                    }
                    if (gsi) {
                        const auto w = gsi->snapshot();
                        // ① 受击掉血即停
                        if (is_health_dropped(start_health, w.player_health)) {
                            set_abort_reason("受击掉血，已自动中止并交还控制权");
                            return false;
                        }
                        if (anchor.required_weapon == "knife" &&
                            !is_holding_knife_snapshot(w, Clock::now())) {
                            set_abort_reason("已切枪或死亡，停止身法");
                            return false;
                        }
                    }
                    return true;
                };
                cb.cancel_reason = [&]() -> std::string {
                    std::lock_guard lock(reason_mutex);
                    return abort_reason;
                };
                cb.latest_position = [&]() {
                    return radar ? radar->latest(Clock::now()) : std::nullopt;
                };
                cb.request_yaw = [&](std::chrono::milliseconds timeout) {
                    return radar ? radar->request_yaw(timeout) : std::nullopt;
                };
                cb.on_state = [&](State st, const std::string& msg, double d, double dy) {
                    publish_hud(make_hud(st, msg, d, dy));
                };

                CycleConfig ccfg;
                // 水平转向使用独立平滑速度曲线（38 counts / 3ms），不复用自瞄慢速限幅。
                ccfg.yaw_wait_after_move_ms = std::clamp(
                    static_cast<int>(std::lround(cfg.aim.control_delay_ms)) + 85, 70, 200);
                ccfg.yaw_frame_timeout_ms = std::clamp(cfg.radar.coarse_frame_timeout_ms, 250, 650);

                LOG_INFO("movement", "启动身法雷达闭环 anchor={} dist={:.1f}u dyaw={:.1f}deg hp={}",
                         anchor.id, dist, dyaw, start_health ? *start_health : -1);
                const auto res = run_assist_cycle(*dev, anchor, plan, cfg.movement, ccfg, cb);
                output_active.store(false, std::memory_order_release);
                // 刷新触发键基线，防止刚按取消键的那次按下立即在下一轮重新触发。
                {
                    InputSnapshot post_snap;
                    bool post_held = false;
                    if (dev->poll_input(post_snap) && post_snap.state_valid) {
                        for (int vk : cfg.keyboard.movement_assist_virtual_keys)
                            if (vk > 0 && vk < 256 && post_snap.virtual_keys[static_cast<std::size_t>(vk)])
                                post_held = true;
                    }
                    prev_trigger_held = post_held;
                }

                LOG_INFO("movement", "身法雷达闭环结束 anchor={} state={} walk={} yaw={} dist={:.1f}u dyaw={:.2f}deg cleanup={} msg={}",
                         anchor.id, state_name(res.final_state), res.walk_steps, res.yaw_steps,
                         res.final_distance_u, res.final_yaw_delta_deg, res.cleanup_known, res.message);

                sticky_state = res.final_state;
                sticky_msg = res.message;
                sticky_until = Clock::now() + std::chrono::seconds(2);
                publish_hud(make_hud(res.final_state, res.message, res.final_distance_u, res.final_yaw_delta_deg));
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};

Service::Service() : impl_(std::make_unique<Impl>()) {}
Service::~Service() { stop(); }

bool Service::start(std::shared_ptr<radar::Service> radar,
                    std::shared_ptr<weapon::GsiReceiver> gsi,
                    std::filesystem::path plans_root) noexcept {
    if (!impl_ || !radar || !gsi) return false;
    stop();
    impl_->radar = std::move(radar);
    impl_->gsi = std::move(gsi);
    impl_->plans_root = std::move(plans_root);
    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::thread([this]() { impl_->loop(); });
    return true;
}

void Service::stop() noexcept {
    if (!impl_) return;
    impl_->running.store(false, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->output_active.store(false, std::memory_order_release);
}

void Service::update_context(const AppConfig& config,
                             std::shared_ptr<IMouseController> device,
                             bool blocked) noexcept {
    if (!impl_) return;
    std::lock_guard lock(impl_->ctx_mutex);
    impl_->config = config;
    impl_->device = std::move(device);
    impl_->blocked = blocked;
}

bool Service::active() const noexcept {
    return impl_ && impl_->output_active.load(std::memory_order_acquire);
}

std::string Service::hud_json() const {
    if (!impl_) return R"({"matched":false,"state":"idle"})";
    std::lock_guard lock(impl_->hud_mutex);
    return impl_->hud_payload;
}

} // namespace movement::radar_assist
