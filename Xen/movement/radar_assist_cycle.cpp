#include "movement/radar_assist_internal.h"
#include "radar/radar.h"
#include "radar/yaw_assist.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace movement::radar_assist {

namespace detail {

void AssistCycleContext::notify(State st, const std::string& msg, double dist, double dyaw) const {
    if (cb.on_state) cb.on_state(st, msg, dist, dyaw);
}

std::string AssistCycleContext::resolve_cancel_message(const char* fallback) const {
    if (cb.cancel_reason) {
        const auto custom = cb.cancel_reason();
        if (!custom.empty()) return custom;
    }
    return std::string(fallback);
}

bool AssistCycleContext::cleanup_keys() noexcept {
    if (!keyboard_debt) return true;
    const bool ok = ack(device.cleanup_wasd_keyboard());
    if (ok) keyboard_debt = false;
    return ok;
}

std::optional<radar::Position> AssistCycleContext::wait_valid_position(
        std::uint64_t min_seq, int timeout_ms, bool& canceled_out) const {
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
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

bool AssistCycleContext::run_yaw_align(double target_tol_deg, int max_steps, bool& ok_out) {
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
}

void run_stationary_assist_cycle(AssistCycleContext& ctx) {
        // --- 分支 B（stationary）：平滑水平预转向 + 连续滑行刹车 + 精对起跳 ---
        // --- 阶段 0：平滑水平预转向（先面向起跳方向再走位，彻底消除走完转头引起的雷达圆心偏移） ---
        {
            bool canceled = false;
            const auto init_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                return;
            }
            if (!init_pos) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "雷达位置无效或已过期，停止走位";
                return;
            }
            const double init_dist = std::hypot(ctx.anchor.x - init_pos->world_x, ctx.anchor.y - init_pos->world_y);
            const double init_dyaw = wrap_signed_deg(ctx.anchor.yaw - init_pos->yaw_game_deg);
            ctx.result.final_distance_u = init_dist;
            ctx.result.final_yaw_delta_deg = init_dyaw;
            if (init_dist > ctx.anchor.walk_radius_u + 15.0) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "超出自动走位范围，已停止";
                return;
            }
            if (std::abs(init_dyaw) > 2.5) {
                ctx.notify(State::ALIGNING_YAW, "平滑转向起跳朝向", init_dist, init_dyaw);
                bool pre_ok = false;
                if (!ctx.run_yaw_align(1.5, 3, pre_ok)) return;
                // 预转未完全进 1.5° 不直接失败，后续到位后仍有最终精对。
            }
        }

        // 阶段 1 & 2 最多允许一次位置微补闭环。
        for (int outer_attempt = 0; outer_attempt < 2; ++outer_attempt) {
            // --- 阶段 1A：远中场丝滑连续滑行 + 反向键急停刹车（无一顿一顿脉冲） ---
            bool canceled = false;
            auto cur_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止走位");
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return;
            }
            if (!cur_pos) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "雷达位置无效或已过期，停止走位";
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return;
            }
            double cur_dist = std::hypot(ctx.anchor.x - cur_pos->world_x, ctx.anchor.y - cur_pos->world_y);
            double cur_dyaw = wrap_signed_deg(ctx.anchor.yaw - cur_pos->yaw_game_deg);
            ctx.result.final_distance_u = cur_dist;
            ctx.result.final_yaw_delta_deg = cur_dyaw;

            if (ctx.cfg.continuous_glide && cur_dist > ctx.cfg.glide_stop_dist_u) {
                ctx.notify(State::WALKING, "丝滑走位中", cur_dist, cur_dyaw);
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
                    if (!ctx.cb.active()) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("走位途中已中止并释放");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return;
                    }
                    const auto now = Clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - glide_start).count() >= ctx.cfg.glide_max_ms) {
                        hit_stuck = true;
                        break;
                    }
                    const auto p = ctx.cb.latest_position();
                    if (!p || !p->valid || !p->refined || p->age_ms > ctx.cfg.position_max_age_ms) {
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_valid_time).count() >
                            ctx.cfg.radar_glitch_grace_ms) {
                            ctx.result.final_state = State::FAILED;
                            ctx.result.message = "雷达位置持续无效，停止走位";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(12));
                        continue;
                    }
                    last_valid_time = now;
                    cur_pos = p;
                    const double dx = ctx.anchor.x - p->world_x;
                    const double dy = ctx.anchor.y - p->world_y;
                    cur_dist = std::hypot(dx, dy);
                    cur_dyaw = wrap_signed_deg(ctx.anchor.yaw - p->yaw_game_deg);
                    ctx.result.final_distance_u = cur_dist;
                    ctx.result.final_yaw_delta_deg = cur_dyaw;

                    if (cur_dist > ctx.anchor.walk_radius_u + 20.0) {
                        ctx.result.final_state = State::FAILED;
                        ctx.result.message = "超出自动走位范围，已停止";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return;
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
                               ctx.cfg.glide_stuck_ms) {
                        hit_stuck = true;
                        break;
                    }

                    // 预测刹车点：进入停止半径或下一帧即将越过锚点时，立刻切入 55ms 反向键急停。
                    const bool near_stop = cur_dist <= ctx.cfg.glide_stop_dist_u;
                    const bool predictive_stop = cur_dist <= 22.0 && closing_speed > 40.0 &&
                        (cur_dist - closing_speed * 0.085) <= 3.0;
                    const bool passed_closest = cur_dist <= 20.0 && cur_dist > glide_best_dist + 2.0;
                    if (near_stop || predictive_stop || passed_closest) break;

                    if (cur_dist <= ctx.cfg.glide_shift_dist_u) shift_engaged = true;
                    const double desired_yaw = std::atan2(dy, dx) * radar::kDegreesPerRadian;
                    const double rel = wrap_signed_deg(desired_yaw - p->yaw_game_deg);
                    const std::uint8_t want_mask = wasd_mask_from_rel_deg(rel, active_mask);

                    ctx.keyboard_debt = true;
                    if (shift_engaged != active_shift) {
                        if (!ack(ctx.device.set_left_shift_key(shift_engaged))) {
                            ctx.result.message = "Shift 状态切换未确认";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return;
                        }
                        active_shift = shift_engaged;
                    }
                    if (want_mask != active_mask) {
                        if (!ack(ctx.device.set_wasd_keyboard(want_mask))) {
                            ctx.result.message = "方向键输出未确认";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return;
                        }
                        active_mask = want_mask;
                        ++ctx.result.walk_steps;
                    }
                    ctx.notify(State::WALKING, shift_engaged ? "平滑减速靠近中" : "丝滑走位中", cur_dist, cur_dyaw);
                    std::this_thread::sleep_for(std::chrono::milliseconds(12));
                }

                if (hit_stuck) {
                    ctx.result.stuck = true;
                    ctx.result.final_state = State::STUCK;
                    ctx.result.message = "路径受阻（连续移动未靠近），请避开障碍后重试";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    ctx.notify(State::STUCK, ctx.result.message, cur_dist, cur_dyaw);
                    return;
                }

                // 反向键急停刹车：55ms 反推消掉残余滑行速度，实现干脆停稳。
                if (active_shift) {
                    (void)ack(ctx.device.set_left_shift_key(false));
                    active_shift = false;
                }
                const std::uint8_t brake_mask = opposite_wasd_mask(active_mask);
                if (brake_mask != 0 && ctx.cfg.brake_pulse_ms > 0) {
                    if (ack(ctx.device.set_wasd_keyboard(brake_mask))) {
                        if (!sleep_while_active(ctx.cfg.brake_pulse_ms, ctx.cb.active)) {
                            ctx.result.canceled = true;
                            ctx.result.final_state = State::IDLE;
                            ctx.result.message = ctx.resolve_cancel_message("刹车期间已中止并释放");
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return;
                        }
                    }
                }
                if (!ack(ctx.device.set_wasd_keyboard(0))) {
                    ctx.result.message = "方向键释放未确认";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                // 先等待刹停残速归零，再抓取松键停稳之后的全新有效雷达帧。
                if (!sleep_while_active(110, ctx.cb.active)) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("停稳期间已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                const auto post_brake_pos = ctx.cb.latest_position();
                const std::uint64_t release_seq = post_brake_pos ? post_brake_pos->frame_seq : 0;
                (void)ctx.wait_valid_position(release_seq, ctx.cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("停稳期间已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
            }

            // --- 阶段 1B：近距精密收口（通常仅需 0–2 下轻点 Shift，每步严格等松键后的新有效帧） ---
            double best_dist = 1e9;
            int no_progress_steps = 0;
            bool pos_ready = false;

            for (int step = 0; step < ctx.cfg.max_walk_steps; ++step) {
                const auto pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("已中止并停止走位");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                if (!pos) {
                    ctx.result.final_state = State::FAILED;
                    ctx.result.message = "雷达位置持续无效，停止走位";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                const auto walk = compute_walk_command(
                    pos->world_x, pos->world_y, pos->yaw_game_deg,
                    ctx.anchor.x, ctx.anchor.y, ctx.anchor.pos_tolerance_u);
                cur_dyaw = wrap_signed_deg(ctx.anchor.yaw - pos->yaw_game_deg);
                ctx.result.final_distance_u = walk.distance_u;
                ctx.result.final_yaw_delta_deg = cur_dyaw;

                if (walk.distance_u > ctx.anchor.walk_radius_u + 15.0) {
                    ctx.result.final_state = State::FAILED;
                    ctx.result.message = "超出自动走位范围，已停止";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                if (walk.settled) {
                    pos_ready = true;
                    break;
                }

                const double need_progress = (walk.distance_u > 12.0)
                    ? ctx.cfg.stuck_progress_u
                    : std::min(ctx.cfg.stuck_progress_u, 0.40);
                if (walk.distance_u <= best_dist - need_progress) {
                    best_dist = walk.distance_u;
                    no_progress_steps = 0;
                } else if (step > 0) {
                    ++no_progress_steps;
                    if (no_progress_steps >= ctx.cfg.stuck_step_limit) {
                        ctx.result.stuck = true;
                        ctx.result.final_state = State::STUCK;
                        ctx.result.message = "路径受阻（连续微调未靠近），请避开障碍后重试";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        ctx.notify(State::STUCK, ctx.result.message, walk.distance_u, cur_dyaw);
                        return;
                    }
                } else {
                    best_dist = walk.distance_u;
                }

                ctx.notify(State::WALKING, "微调站位中", walk.distance_u, cur_dyaw);

                const std::uint8_t wasd_mask =
                    (walk.w ? 1 : 0) | (walk.a ? 2 : 0) | (walk.s ? 4 : 0) | (walk.d ? 8 : 0);
                // 比例脉宽：近距按剩余距离平滑缩放，避免固定过长过冲或过短龟速。
                const int pulse_ms = (walk.distance_u <= 16.0)
                    ? std::clamp(static_cast<int>(std::lround(walk.distance_u * 10.5 + 20.0)), 28, 95)
                    : walk.pulse_ms;
                const bool use_shift = walk.distance_u <= 22.0 ? true : walk.shift;

                ctx.keyboard_debt = true;
                if (use_shift) {
                    if (!ack(ctx.device.set_left_shift_key(true))) {
                        ctx.result.message = "Shift 按下未确认";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return;
                    }
                }
                if (!ack(ctx.device.set_wasd_keyboard(wasd_mask))) {
                    ctx.result.message = "方向键按下未确认";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                ++ctx.result.walk_steps;

                const bool pulse_ok = sleep_while_active(pulse_ms, ctx.cb.active);
                const bool rel_ok = ack(ctx.device.set_wasd_keyboard(0)) &&
                    (!use_shift || ack(ctx.device.set_left_shift_key(false)));
                if (!rel_ok) {
                    ctx.result.message = "方向键释放未确认";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                if (!pulse_ok) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("走位途中已中止并释放");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                // 先等 Shift 残余滑行归零，再记录帧序号并等待停稳后的全新有效雷达帧。
                if (!sleep_while_active(95, ctx.cb.active)) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("走位间隔中已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
                const auto seq_after_rel = ctx.cb.latest_position();
                const std::uint64_t rel_seq = seq_after_rel ? seq_after_rel->frame_seq : 0;
                (void)ctx.wait_valid_position(rel_seq, ctx.cfg.radar_glitch_grace_ms, canceled);
                if (canceled) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("走位间隔中已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return;
                }
            }

            if (!ctx.cleanup_keys()) {
                ctx.result.cleanup_known = false;
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "走位结束键盘清理未确认";
                return;
            }
            if (!pos_ready) {
                ctx.result.stuck = true;
                ctx.result.final_state = State::STUCK;
                ctx.result.message = "走位达到步数上限仍未到位，已停止";
                ctx.notify(State::STUCK, ctx.result.message, ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
                return;
            }

            // 强制停稳等待（即使 walk_steps==0，也消掉玩家刚松键按 E 时的残余滑行速度）。
            if (!sleep_while_active(ctx.cfg.settle_wait_ms, ctx.cb.active)) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("停稳期间已中止并停止");
                return;
            }

            // --- 阶段 2：最终水平 yaw 精对（不动 pitch，dy 恒为 0；已预转通常仅需 0–1 步） ---
            ctx.notify(State::ALIGNING_YAW, "水平视角精对中", ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
            bool yaw_ok = false;
            if (!ctx.run_yaw_align(ctx.anchor.yaw_tolerance_deg, ctx.cfg.yaw_max_steps, yaw_ok)) return;
            if (!yaw_ok) return;

            // 起跑前在最终朝向下严格复核位置（容忍单帧瞬断）。
            const auto check_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("起跑复核期间已中止");
                return;
            }
            if (!check_pos) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "起跑前雷达复核无效";
                return;
            }
            const double final_dist = std::hypot(ctx.anchor.x - check_pos->world_x, ctx.anchor.y - check_pos->world_y);
            ctx.result.final_distance_u = final_dist;
            if (final_dist <= ctx.anchor.pos_tolerance_u) break;
            if (outer_attempt == 1) {
                if (final_dist <= ctx.anchor.pos_tolerance_u + 0.25) break;
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "起跑前位置复核超差，取消起跳";
                return;
            }
        }

        // --- 阶段 3：调用现役 movement::timeline::run_plan 执行身法 ---
        ctx.notify(State::RUNNING, "身法执行中", ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
        movement::timeline::Callbacks tcb;
        tcb.permitted = ctx.cb.active;
        tcb.canceled = [&]() { return !ctx.cb.active(); };
        const auto tres = movement::timeline::run_plan(ctx.device, ctx.plan, ctx.move_config, tcb);
        ctx.result.cleanup_known = tres.cleanup_known;
        if (!tres.cleanup_known) {
            ctx.result.final_state = State::FAILED;
            ctx.result.message = "身法执行后按键释放未确认";
            return;
        }
        if (tres.outcome == movement::timeline::Outcome::COMPLETED) {
            ctx.result.completed = true;
            ctx.result.final_state = State::COMPLETED;
            ctx.result.message = "身法执行完成";
            ctx.notify(State::COMPLETED, ctx.result.message, 0.0, 0.0);
        } else if (tres.outcome == movement::timeline::Outcome::CANCELED) {
            ctx.result.canceled = true;
            ctx.result.final_state = State::IDLE;
            ctx.result.message = ctx.resolve_cancel_message("身法已中途取消并释放输入");
        } else {
            ctx.result.final_state = State::FAILED;
            ctx.result.message = tres.error.empty() ? "身法执行失败" : tres.error;
            ctx.notify(State::FAILED, ctx.result.message, ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
        }
        return;

}

} // namespace detail

CycleResult run_assist_cycle(IMouseController& device,
                             const radar::MovementAnchor& anchor,
                             const movement::timeline::Plan& plan,
                             const movement::Config& move_config,
                             const CycleConfig& cfg,
                             const CycleCallbacks& cb) noexcept {
    detail::AssistCycleContext ctx{device, anchor, plan, move_config, cfg, cb};
    try {
        if (!cb.active || !cb.latest_position || !cb.request_yaw) {
            ctx.result.message = "身法助手回调缺失";
            return ctx.result;
        }
        if (!device.supports_wasd_keyboard() || !device.supports_left_shift_key()) {
            ctx.result.message = "设备不支持身法走位键盘输出";
            return ctx.result;
        }
        ctx.deg_per_count = move_config.sensitivity * move_config.yaw_degrees_per_count;
        if (!std::isfinite(ctx.deg_per_count) || ctx.deg_per_count <= 0.0) {
            ctx.result.message = "灵敏度或 m_yaw 配置无效";
            return ctx.result;
        }
        if (detail::run_flying_assist_cycle(ctx)) return ctx.result;
        if (detail::run_corner_snap_assist_cycle(ctx)) return ctx.result;
        detail::run_stationary_assist_cycle(ctx);
        return ctx.result;
    } catch (const std::exception& ex) {
        ctx.result.cleanup_known = ctx.cleanup_keys();
        ctx.result.final_state = State::FAILED;
        ctx.result.message = std::string("身法助手异常：") + ex.what();
        return ctx.result;
    } catch (...) {
        ctx.result.cleanup_known = ctx.cleanup_keys();
        ctx.result.final_state = State::FAILED;
        ctx.result.message = "身法助手发生未知异常";
        return ctx.result;
    }
}

} // namespace movement::radar_assist
