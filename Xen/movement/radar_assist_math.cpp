#include "movement/radar_assist_internal.h"
#include "radar/radar.h"

#include <algorithm>
#include <cmath>
#include <thread>

namespace movement::radar_assist {

namespace detail {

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


bool live_player(const weapon::WeaponSnapshot& snap, Clock::time_point now) noexcept {
    if (!snap.identity_match || !snap.player_playing || !snap.player_health || *snap.player_health <= 0 ||
        now < snap.received_at || now >= snap.valid_until) return false;
    // GSI 的 valid 只表示可用枪械，刀、道具、换弹和空弹同样能提供有效玩家状态。
    return (snap.status == weapon::Status::READY && snap.valid) ||
        snap.status == weapon::Status::NON_FIREARM || snap.status == weapon::Status::RELOADING ||
        snap.status == weapon::Status::EMPTY || snap.status == weapon::Status::UNKNOWN_WEAPON;
}

bool any_held(const InputSnapshot& snap, const std::vector<int>& keys) noexcept {
    return std::any_of(keys.begin(), keys.end(), [&](int key) {
        return key > 0 && key < 256 && snap.virtual_keys[static_cast<std::size_t>(key)];
    });
}

// 租约归还必须反映真实释放结果。通道归还完成前持续阻止其他输出接管。

std::uint8_t wasd_mask_from_rel_deg(double rel_deg, std::uint8_t prev_mask) noexcept {
    // 8 方向中心角（度）：W=0, W+A=45, A=90, S+A=135, S=180, S+D=-135, D=-90, W+D=-45
    static constexpr std::uint8_t kMasks[8] = {1, 3, 2, 6, 4, 12, 8, 9};
    static constexpr double kCenters[8] = {0.0, 45.0, 90.0, 135.0, 180.0, -135.0, -90.0, -45.0};
    // 在扇区边界加入 ±6° 滞回，避免连续滑行时在相邻方向键之间来回抖动。
    if (prev_mask != 0) {
        for (int i = 0; i < 8; ++i) {
            if (kMasks[i] == prev_mask) {
                if (std::abs(detail::wrap_signed_deg(rel_deg - kCenters[i])) <= 28.5) return prev_mask;
                break;
            }
        }
    }
    int best_idx = 0;
    double best_err = 360.0;
    for (int i = 0; i < 8; ++i) {
        const double err = std::abs(detail::wrap_signed_deg(rel_deg - kCenters[i]));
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

} // namespace detail

const char* state_name(State s) noexcept {
    switch (s) {
        case State::IDLE: return "idle";
        case State::NEARBY: return "nearby";
        case State::SWITCHING_KNIFE: return "switching_knife";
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
    return detail::live_player(snap, now) && snap.state == weapon::WeaponState::ACTIVE &&
        is_knife_weapon_name(snap.raw_name);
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
    const double rel = detail::wrap_signed_deg(desired_game_yaw - yaw_game_deg);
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

PurePursuitOutput compute_pure_pursuit(double rx, double ry,
                                       double gate_x, double gate_y,
                                       double gate_yaw_deg,
                                       double lookahead_u) noexcept {
    PurePursuitOutput out;
    out.target_yaw_deg = gate_yaw_deg;
    if (!std::isfinite(rx) || !std::isfinite(ry) ||
        !std::isfinite(gate_x) || !std::isfinite(gate_y) || !std::isfinite(gate_yaw_deg)) {
        return out;
    }
    const double rad = gate_yaw_deg / radar::kDegreesPerRadian;
    const double fx = std::cos(rad), fy = std::sin(rad);
    const double lx = -fy, ly = fx;
    const double dx = gate_x - rx;
    const double dy = gate_y - ry;
    out.s_remaining_u = dx * fx + dy * fy;
    out.lateral_err_u = (rx - gate_x) * lx + (ry - gate_y) * ly;

    // 末段 22u 且横向已收敛时直接锁死标准起跳朝向，确保过门瞬间零偏角。
    if (out.s_remaining_u <= 22.0 && std::abs(out.lateral_err_u) <= 2.5) {
        out.target_yaw_deg = gate_yaw_deg;
        return out;
    }
    const double L = std::clamp(lookahead_u, 22.0, 65.0);
    // 两段式合流：远段 (s > 72u 且横偏 > 4u) 先切入 P_gate 后方 68u 的合流点，确保留足 68u 直线段消掉惯性横速；
    // 进入 72u 直线收口段后沿起跳射线前瞻，同时把残余横偏和朝向收敛到零。
    double s_aim = out.s_remaining_u - L;
    if (out.s_remaining_u > 72.0 && std::abs(out.lateral_err_u) > 4.0) {
        s_aim = std::clamp(out.s_remaining_u - 38.0, 68.0, out.s_remaining_u - 12.0);
    } else if (out.s_remaining_u > 48.0) {
        s_aim = std::max(0.0, out.s_remaining_u - L);
    }
    const double aim_x = gate_x - s_aim * fx;
    const double aim_y = gate_y - s_aim * fy;
    double desired = std::atan2(aim_y - ry, aim_x - rx) * radar::kDegreesPerRadian;
    // 进入直线收口段（s<=55u）后限制相对起跳线的最大偏角，保持观战视角丝滑无急甩。
    if (out.s_remaining_u <= 55.0) {
        const double max_off = std::clamp(12.0 + out.s_remaining_u * 0.50, 12.0, 42.0);
        const double off = std::clamp(detail::wrap_signed_deg(desired - gate_yaw_deg), -max_off, max_off);
        desired = detail::wrap_signed_deg(gate_yaw_deg + off);
    }
    out.target_yaw_deg = desired;
    return out;
}

double compute_flying_s_eff(double s_radar_u,
                            double v_forward_u_s,
                            std::int64_t age_ms,
                            double lead_ms,
                            double dt_since_frame_s) noexcept {
    if (!std::isfinite(s_radar_u) || !std::isfinite(v_forward_u_s) ||
        !std::isfinite(lead_ms) || !std::isfinite(dt_since_frame_s)) {
        return s_radar_u;
    }
    const double v_fwd = std::max(0.0, v_forward_u_s);
    if (v_fwd <= 1e-6) return s_radar_u;
    const double clamped_age_ms = static_cast<double>(std::clamp<std::int64_t>(age_ms, 0, 40));
    const double clamped_dt_s = std::clamp(dt_since_frame_s, 0.0, 0.08);
    const double clamped_lead_ms = std::clamp(lead_ms, -40.0, 120.0);
    const double dt_extrap_s = std::clamp(
        clamped_dt_s + (clamped_age_ms + clamped_lead_ms) / 1000.0,
        0.0, 0.14);
    return s_radar_u - v_fwd * dt_extrap_s;
}

bool is_flying_trigger_frame_fresh(std::int64_t age_ms) noexcept {
    return age_ms >= 0 && age_ms <= 60;
}

} // namespace movement::radar_assist
