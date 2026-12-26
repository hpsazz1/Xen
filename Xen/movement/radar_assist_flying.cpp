#include "movement/radar_assist_internal.h"
#include "radar/radar.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace movement::radar_assist::detail {

bool run_flying_assist_cycle(AssistCycleContext& ctx) {
    if (ctx.anchor.entry_mode != "flying") return false;
        // --- 分支 A：不停顿 Pure-Pursuit 行进间满速起跳（零停顿、纯 W + 平滑水平转向，模拟真人直接助跑上箱） ---
        if (ctx.anchor.entry_mode == "flying") {
            bool canceled = false;
            auto init_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                return true;
            }
            if (!init_pos) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "雷达位置无效或已过期，停止走位";
                return true;
            }

            const double rad = ctx.anchor.yaw / radar::kDegreesPerRadian;
            const double fx = std::cos(rad), fy = std::sin(rad);
            const double lx = -fy, ly = fx;
            auto init_pp = compute_pure_pursuit(init_pos->world_x, init_pos->world_y,
                                                ctx.anchor.gate_x, ctx.anchor.gate_y, ctx.anchor.yaw);
            const double dist_anchor = std::hypot(ctx.anchor.x - init_pos->world_x, ctx.anchor.y - init_pos->world_y);
            ctx.result.final_distance_u = dist_anchor;
            ctx.result.final_yaw_delta_deg = wrap_signed_deg(ctx.anchor.yaw - init_pos->yaw_game_deg);
            if (dist_anchor > ctx.anchor.walk_radius_u + 25.0) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "超出自动走位范围，已停止";
                return true;
            }

            const double pure_w_zone_u = std::clamp(ctx.anchor.min_runway_u * 0.40, 24.0, 35.0);
            const double lat_deadband_u = std::clamp(ctx.anchor.pos_tolerance_u * 1.25, 2.0, 2.5);
            const double coast_min_u = std::clamp(lat_deadband_u * 0.72, 1.4, 1.8);
            const double lat_gate_limit_u = std::clamp(ctx.anchor.pos_tolerance_u * 3.0, 3.2, 5.5);

            // 若玩家助跑段不足 min_runway_u 或横向偏移过大来不及在纯 W 收口前合流，先快速连贯拉出助跑距离。
            const double merge_margin_u = std::max(14.0, (init_pp.s_remaining_u - pure_w_zone_u - 18.0) * 0.72);
            const bool need_reposition = (init_pp.s_remaining_u < ctx.anchor.min_runway_u) ||
                (std::abs(init_pp.lateral_err_u) > merge_margin_u);
            if (need_reposition) {
                ctx.notify(State::WALKING, "快速拉出助跑距离", init_pp.s_remaining_u, ctx.result.final_yaw_delta_deg);
                const double repo_pad_u = std::clamp(ctx.anchor.min_runway_u * 0.32, 18.0, 32.0);
                const double repo_done_pad_u = std::clamp(ctx.anchor.min_runway_u * 0.18, 12.0, 18.0);
                const double target_s = ctx.anchor.min_runway_u + repo_pad_u;
                const double repo_x = ctx.anchor.gate_x - target_s * fx;
                const double repo_y = ctx.anchor.gate_y - target_s * fy;
                const auto repo_start = Clock::now();
                auto repo_last_valid = repo_start;
                std::uint8_t repo_mask = 0;
                double repo_best = std::hypot(repo_x - init_pos->world_x, repo_y - init_pos->world_y);
                auto repo_last_prog = repo_start;
                while (true) {
                    if (!ctx.cb.active()) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("拉距途中已中止并释放");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    const auto now = Clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - repo_start).count() > 2200) {
                        ctx.result.stuck = true;
                        ctx.result.final_state = State::STUCK;
                        ctx.result.message = "拉出助跑距离受阻，请退后一步重试";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    const auto p = ctx.cb.latest_position();
                    if (!p || !p->valid || !p->refined || p->age_ms > ctx.cfg.position_max_age_ms) {
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - repo_last_valid).count() >
                            ctx.cfg.radar_glitch_grace_ms) {
                            ctx.result.final_state = State::FAILED;
                            ctx.result.message = "雷达位置持续无效，停止走位";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return true;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        continue;
                    }
                    repo_last_valid = now;
                    init_pos = p;
                    init_pp = compute_pure_pursuit(p->world_x, p->world_y, ctx.anchor.gate_x, ctx.anchor.gate_y, ctx.anchor.yaw);
                    if (init_pp.s_remaining_u >= ctx.anchor.min_runway_u + repo_done_pad_u &&
                        std::abs(init_pp.lateral_err_u) <= std::max(20.0, (init_pp.s_remaining_u - pure_w_zone_u) * 0.50)) {
                        break;
                    }
                    const double rdist = std::hypot(repo_x - p->world_x, repo_y - p->world_y);
                    if (rdist <= repo_best - 3.5) { repo_best = rdist; repo_last_prog = now; }
                    else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - repo_last_prog).count() >= 800) {
                        ctx.result.stuck = true;
                        ctx.result.final_state = State::STUCK;
                        ctx.result.message = "拉出助跑距离受阻，请避开障碍后重试";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    const double rel = wrap_signed_deg(
                        std::atan2(repo_y - p->world_y, repo_x - p->world_x) * radar::kDegreesPerRadian - p->yaw_game_deg);
                    const std::uint8_t want_mask = wasd_mask_from_rel_deg(rel, repo_mask);
                    ctx.keyboard_debt = true;
                    if (want_mask != repo_mask) {
                        if (!ack(ctx.device.set_wasd_keyboard(want_mask))) {
                            ctx.result.message = "方向键输出未确认";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return true;
                        }
                        repo_mask = want_mask;
                        ++ctx.result.walk_steps;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(12));
                }
                if (!ack(ctx.device.set_wasd_keyboard(0))) {
                    ctx.result.message = "方向键释放未确认";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return true;
                }
                if (!sleep_while_active(110, ctx.cb.active)) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return true;
                }
                const auto after_repo = ctx.wait_valid_position(init_pos->frame_seq, 220, canceled);
                if (canceled) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return true;
                }
                if (after_repo) init_pos = after_repo;
            }

            // 1. 静止态干脆的水平预转向锁准起跳朝向 ctx.anchor.yaw（最多 3 步，误差按锚点容差收紧至 ≤[0.25°,0.45°]，dy=0）。
            //    CS2 跑动本身绝不改变视角；行进间雷达背景滚动会给 10px 白尖带来 ±1.5° 测量噪声，
            //    因此静止锁准后行进间不再触碰鼠标，也绝不用行进间噪声朝向误杀过门起跳。
            const double pre_yaw_tol = std::clamp(ctx.anchor.yaw_tolerance_deg, 0.25, 0.45);
            double locked_dyaw = wrap_signed_deg(ctx.anchor.yaw - init_pos->yaw_game_deg);
            {
                CycleConfig fast_turn_cfg = ctx.cfg;
                fast_turn_cfg.max_counts_per_chunk = 46;
                fast_turn_cfg.chunk_interval_ms = 2;
                for (int turn_attempt = 0; turn_attempt < 3; ++turn_attempt) {
                    const double yaw_err = wrap_signed_deg(ctx.anchor.yaw - init_pos->yaw_game_deg);
                    locked_dyaw = yaw_err;
                    ctx.result.final_yaw_delta_deg = yaw_err;
                    if (std::abs(yaw_err) <= pre_yaw_tol) break;
                    ctx.notify(State::ALIGNING_YAW, "顺滑转向起跳朝向", init_pp.s_remaining_u, yaw_err);
                    const int pre_counts = static_cast<int>(std::lround(-yaw_err / ctx.deg_per_count));
                    if (pre_counts == 0) break;
                    if (!smooth_horizontal_move(ctx.device, pre_counts, fast_turn_cfg, ctx.cb.active)) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("转向期间已中止并停止");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    ++ctx.result.yaw_steps;
                    const int settle_ms = (turn_attempt == 0) ? 90 : 75;
                    if (!sleep_while_active(settle_ms, ctx.cb.active)) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    const auto after_turn = ctx.wait_valid_position(init_pos->frame_seq, 240, canceled);
                    if (canceled) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    if (after_turn) {
                        init_pos = after_turn;
                        locked_dyaw = wrap_signed_deg(ctx.anchor.yaw - init_pos->yaw_game_deg);
                        ctx.result.final_yaw_delta_deg = locked_dyaw;
                    }
                }
            }

            // 2. 全速持续按住 W + 确定性单切 W+A/W+D 惯性合流（末段 pure_w_zone_u 纯 W 250u/s 消零横速无缝过门起跳）！
            init_pp = compute_pure_pursuit(init_pos->world_x, init_pos->world_y,
                                           ctx.anchor.gate_x, ctx.anchor.gate_y, ctx.anchor.yaw);
            ctx.notify(State::WALKING, "满速合流切入起跳", init_pp.s_remaining_u, locked_dyaw);
            ctx.keyboard_debt = true;
            std::uint8_t active_mask = 1; // W 始终保持按下，仅按几何偏差 + 确定性滑行距离单次切入 A(2)/D(8)
            if (init_pp.s_remaining_u > pure_w_zone_u) {
                if (init_pp.lateral_err_u > lat_deadband_u) active_mask = 9;       // W + D 向右合流
                else if (init_pp.lateral_err_u < -lat_deadband_u) active_mask = 3; // W + A 向左合流
            }
            if (!ack(ctx.device.set_wasd_keyboard(active_mask))) {
                ctx.result.message = "助跑按键按下未确认";
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            ++ctx.result.walk_steps;

            const auto sprint_start = Clock::now();
            auto prev_tick = sprint_start;
            auto pure_w_since = sprint_start;

            double est_x = init_pos->world_x;
            double est_y = init_pos->world_y;
            auto est_time = sprint_start;
            std::int64_t est_age_ms = init_pos->age_ms;
            std::uint64_t last_seq = init_pos->frame_seq;
            auto last_valid_time = sprint_start;
            double v_fwd_model = 0.0;
            double v_lat_model = 0.0;
            double best_s = init_pp.s_remaining_u;
            auto last_progress_time = sprint_start;
            bool gate_triggered = false;

            while (true) {
                if (!ctx.cb.active()) {
                    ctx.result.canceled = true;
                    ctx.result.final_state = State::IDLE;
                    ctx.result.message = ctx.resolve_cancel_message("助跑途中已中止并释放");
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return true;
                }
                const auto now = Clock::now();
                const double dt_tick = std::clamp(std::chrono::duration<double>(now - prev_tick).count(), 0.0, 0.05);
                prev_tick = now;
                const double t_sprint_s = std::chrono::duration<double>(now - sprint_start).count();
                if (t_sprint_s > 3.0) {
                    ctx.result.stuck = true;
                    ctx.result.final_state = State::STUCK;
                    ctx.result.message = "助跑超时未到起跳点，已停止";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    ctx.notify(State::STUCK, ctx.result.message, ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
                    return true;
                }

                // CS2 确定性加速/摩擦观测器（sv_accelerate=5.5, sv_friction=5.2，零雷达差分噪声）。
                const double target_vf = (active_mask == 1) ? 250.0 : 176.8;
                const double target_vl = (active_mask == 9) ? -176.8 : ((active_mask == 3) ? 176.8 : 0.0);
                const double tau_fwd = (active_mask == 1) ? 0.125 : 0.105;
                const double tau_lat = (active_mask == 1) ? 0.185 : 0.135;
                if (dt_tick > 0.0) {
                    v_fwd_model += (target_vf - v_fwd_model) * (1.0 - std::exp(-dt_tick / tau_fwd));
                    v_lat_model += (target_vl - v_lat_model) * (1.0 - std::exp(-dt_tick / tau_lat));
                }

                const auto p = ctx.cb.latest_position();
                if (p && p->valid && p->refined && p->age_ms <= ctx.cfg.position_max_age_ms) {
                    last_valid_time = now;
                    if (p->frame_seq == 0 || p->frame_seq != last_seq) {
                        // 零滞后 α 融合（带 6u 新息门限）：抑制单帧像素量化跳变，同时保留撞墙瞬时检出。
                        const double dt_cap = std::clamp(
                            std::chrono::duration<double>(now - est_time).count() +
                            static_cast<double>(est_age_ms - p->age_ms) / 1000.0,
                            0.0, 0.20);
                        const double pred_cap_x = est_x + (v_fwd_model * fx + v_lat_model * lx) * dt_cap;
                        const double pred_cap_y = est_y + (v_fwd_model * fy + v_lat_model * ly) * dt_cap;
                        const double innov = std::hypot(p->world_x - pred_cap_x, p->world_y - pred_cap_y);
                        if (innov <= 6.0) {
                            est_x = 0.65 * p->world_x + 0.35 * pred_cap_x;
                            est_y = 0.65 * p->world_y + 0.35 * pred_cap_y;
                        } else {
                            est_x = p->world_x;
                            est_y = p->world_y;
                        }
                        est_time = now;
                        est_age_ms = p->age_ms;
                        last_seq = p->frame_seq;
                    }
                } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_valid_time).count() >
                           ctx.cfg.radar_glitch_grace_ms) {
                    ctx.result.final_state = State::FAILED;
                    ctx.result.message = "雷达位置持续无效，停止助跑";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    return true;
                }

                const double dt_since_est = std::clamp(
                    std::chrono::duration<double>(now - est_time).count(), 0.0, 0.08);
                const double clamped_age_ms = static_cast<double>(std::clamp<std::int64_t>(est_age_ms, 0, 40));
                const double dt_pred = std::clamp(
                    dt_since_est + (clamped_age_ms + std::clamp(ctx.anchor.lead_ms, -40.0, 120.0)) / 1000.0,
                    0.0, 0.14);
                const double s_est_rem = (ctx.anchor.gate_x - est_x) * fx + (ctx.anchor.gate_y - est_y) * fy;
                const double s_pred = compute_flying_s_eff(
                    s_est_rem, v_fwd_model, est_age_ms, ctx.anchor.lead_ms, dt_since_est);
                const double lat_est = (est_x - ctx.anchor.gate_x) * lx + (est_y - ctx.anchor.gate_y) * ly;
                const double lat_pred = lat_est + v_lat_model * dt_pred;
                const std::int64_t eff_age_now_ms = est_age_ms +
                    static_cast<std::int64_t>(std::llround(dt_since_est * 1000.0));
                ctx.result.final_distance_u = std::hypot(s_pred, lat_pred);
                ctx.result.final_yaw_delta_deg = locked_dyaw;

                // 卡死保护：750ms 内纵向未拉近 5u 即判受阻停止。
                if (s_pred <= best_s - 5.0) {
                    best_s = s_pred;
                    last_progress_time = now;
                } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress_time).count() >= 750) {
                    ctx.result.stuck = true;
                    ctx.result.final_state = State::STUCK;
                    ctx.result.message = "助跑路径受阻，请避开障碍后重试";
                    ctx.result.cleanup_known = ctx.cleanup_keys();
                    ctx.notify(State::STUCK, ctx.result.message, s_pred, locked_dyaw);
                    return true;
                }

                // 过门控点检测：确保末段已是纯 W 满速且帧新鲜，过门瞬间不断 W 无缝切入起跳！
                if (s_pred <= v_fwd_model * 0.004) {
                    if (active_mask != 1) {
                        (void)ack(ctx.device.set_wasd_keyboard(1));
                        active_mask = 1;
                    }
                    if (!is_flying_trigger_frame_fresh(eff_age_now_ms)) {
                        // 旧帧过期，拒绝提前误触发，等待新帧或超时/卡死保护接管。
                        if (s_est_rem < -12.0) {
                            ctx.result.final_state = State::FAILED;
                            ctx.result.message = "雷达帧过期未及时触发起跳，已停止";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            ctx.notify(State::FAILED, ctx.result.message, std::abs(lat_pred), locked_dyaw);
                            return true;
                        }
                    } else if (std::abs(lat_pred) <= lat_gate_limit_u && t_sprint_s >= 0.25) {
                        ctx.result.trig_radar_age_ms = est_age_ms;
                        ctx.result.trig_s_eff = s_pred;
                        gate_triggered = true;
                        break;
                    } else if (s_pred < -6.0) {
                        ctx.result.final_state = State::FAILED;
                        ctx.result.message = "行进未对正起跳线，已取消起跳";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        ctx.notify(State::FAILED, ctx.result.message, std::abs(lat_pred), locked_dyaw);
                        return true;
                    }
                }

                // 确定性单切合流：按真实 OBS 延迟标定后的滑行系数 0.145 提前松开 A/D 回纯 W，
                // 末段 pure_w_zone_u 强制纯 W 满速 250u/s 彻底消零横速，回纯 W 后保留 160ms 阻尼冷却避免反复切换！
                std::uint8_t want_mask = active_mask;
                if (s_pred <= pure_w_zone_u) {
                    want_mask = 1;
                } else if (active_mask == 1) {
                    const auto pure_w_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - pure_w_since).count();
                    if (pure_w_ms >= 160) {
                        if (lat_pred > lat_deadband_u) want_mask = 9;       // W + D 向右合流
                        else if (lat_pred < -lat_deadband_u) want_mask = 3; // W + A 向左合流
                    }
                } else if (active_mask == 9) { // W + D（向右，lat 减小）
                    const double coast_u = std::max(coast_min_u, std::abs(v_lat_model) * 0.145);
                    if (lat_pred <= coast_u) want_mask = 1;
                } else if (active_mask == 3) { // W + A（向左，lat 增大）
                    const double coast_u = std::max(coast_min_u, std::abs(v_lat_model) * 0.145);
                    if (lat_pred >= -coast_u) want_mask = 1;
                }

                if (want_mask != active_mask) {
                    if (!ack(ctx.device.set_wasd_keyboard(want_mask))) {
                        ctx.result.message = "助跑合流按键未确认";
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    active_mask = want_mask;
                    if (active_mask == 1) pure_w_since = now;
                    ++ctx.result.walk_steps;
                }

                ctx.notify(State::WALKING, "满速合流切入起跳", s_pred, locked_dyaw);
                std::this_thread::sleep_for(std::chrono::milliseconds(s_pred < 25.0 ? 2 : 8));
            }

            if (!gate_triggered) {
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            // 注意：此处故意不释放 W，让 timeline::run_plan 在满速 W 状态下零间隙切入第 1 跳！
            ctx.notify(State::RUNNING, "行进间起跳执行中", ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
            movement::timeline::Callbacks tcb;
            tcb.permitted = ctx.cb.active;
            tcb.canceled = [&]() { return !ctx.cb.active(); };
            const auto tres = movement::timeline::run_plan(ctx.device, ctx.plan, ctx.move_config, tcb);
            // 助跑 W 跨越交接边界。时间线若在首条指令前取消，尚无自身键盘责任；
            // 必须由助跑方再核实释放，且不能用本次成功覆盖时间线的未知清理结果。
            ctx.result.cleanup_known = ctx.cleanup_keys() && tres.cleanup_known;
            if (!ctx.result.cleanup_known) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "身法执行后按键释放未确认";
                return true;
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
            return true;
        }


    return true;
}

bool run_corner_snap_assist_cycle(AssistCycleContext& ctx) {
    if (ctx.anchor.entry_mode != "corner_snap") return false;
        // --- 分支 A2（corner_snap）：预锁朝向 → 粗走到墙角附近 → 按 snap_mask 顶死实体墙角 → 零误差直行起跳 ---
        if (ctx.anchor.entry_mode == "corner_snap") {
            bool canceled = false;
            auto cur_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                return true;
            }
            if (!cur_pos) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "雷达位置无效或已过期，停止顶墙";
                return true;
            }
            const double init_dist = std::hypot(ctx.anchor.x - cur_pos->world_x, ctx.anchor.y - cur_pos->world_y);
            const double init_dyaw = wrap_signed_deg(ctx.anchor.yaw - cur_pos->yaw_game_deg);
            ctx.result.final_distance_u = init_dist;
            ctx.result.final_yaw_delta_deg = init_dyaw;
            if (init_dist > ctx.anchor.walk_radius_u + 25.0) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "超出自动顶墙范围，已停止";
                return true;
            }
            if (ctx.anchor.snap_mask <= 0 || ctx.anchor.snap_mask > 15) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "corner_snap 缺少有效 snap_mask";
                return true;
            }
            // 1. 先平滑水平预转向锁准 ctx.anchor.yaw（dy=0），确保后续 snap_mask 方向与墙角轴向一致。
            {
                bool yaw_ok = false;
                ctx.notify(State::ALIGNING_YAW, "对齐墙角朝向", init_dist, init_dyaw);
                if (!ctx.run_yaw_align(std::clamp(ctx.anchor.yaw_tolerance_deg, 0.25, 0.50), 4, yaw_ok))
                    return true;
                if (!yaw_ok) return true;
            }
            // 2. 若距墙角 >18u，先按 8 方向连续粗走近到 18u 内，避免盲顶过久。
            cur_pos = ctx.wait_valid_position(0, ctx.cfg.radar_glitch_grace_ms, canceled);
            if (canceled) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                return true;
            }
            if (cur_pos && std::hypot(ctx.anchor.x - cur_pos->world_x, ctx.anchor.y - cur_pos->world_y) > 18.0) {
                ctx.notify(State::WALKING, "走近固定墙角", init_dist, ctx.result.final_yaw_delta_deg);
                const auto walk_start = Clock::now();
                std::uint8_t cur_mask = 0;
                double best_d = std::hypot(ctx.anchor.x - cur_pos->world_x, ctx.anchor.y - cur_pos->world_y);
                auto last_prog = walk_start;
                while (true) {
                    if (!ctx.cb.active()) {
                        ctx.result.canceled = true;
                        ctx.result.final_state = State::IDLE;
                        ctx.result.message = ctx.resolve_cancel_message("走近墙角时已中止并释放");
                        ctx.result.cleanup_known = ctx.cleanup_keys();
                        return true;
                    }
                    const auto now = Clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - walk_start).count() > 2200)
                        break;
                    const auto p = ctx.cb.latest_position();
                    if (!p || !p->valid || !p->refined || p->age_ms > ctx.cfg.position_max_age_ms) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        continue;
                    }
                    const double d = std::hypot(ctx.anchor.x - p->world_x, ctx.anchor.y - p->world_y);
                    ctx.result.final_distance_u = d;
                    if (d <= 18.0) break;
                    if (d <= best_d - 3.0) { best_d = d; last_prog = now; }
                    else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_prog).count() >= 550)
                        break; // 已提前贴墙，直接进入顶墙锁死阶段
                    const double rel = wrap_signed_deg(
                        std::atan2(ctx.anchor.y - p->world_y, ctx.anchor.x - p->world_x) * radar::kDegreesPerRadian - p->yaw_game_deg);
                    const std::uint8_t want_mask = wasd_mask_from_rel_deg(rel, cur_mask);
                    ctx.keyboard_debt = true;
                    if (want_mask != cur_mask) {
                        if (!ack(ctx.device.set_wasd_keyboard(want_mask))) {
                            ctx.result.message = "方向键输出未确认";
                            ctx.result.cleanup_known = ctx.cleanup_keys();
                            return true;
                        }
                        cur_mask = want_mask;
                        ++ctx.result.walk_steps;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(12));
                }
                if (cur_mask != 0) {
                    (void)ack(ctx.device.set_wasd_keyboard(0));
                }
            }
            // 3. 按 snap_mask 顶死实体墙角 snap_ms ms，将玩家锁死在 0.04u 级绝对零误差起点。
            ctx.notify(State::WALKING, "顶死墙角校准起点", ctx.result.final_distance_u, ctx.result.final_yaw_delta_deg);
            ctx.keyboard_debt = true;
            if (!ack(ctx.device.set_wasd_keyboard(static_cast<std::uint8_t>(ctx.anchor.snap_mask)))) {
                ctx.result.message = "顶墙按键按下未确认";
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            ++ctx.result.walk_steps;
            if (!sleep_while_active(std::clamp(ctx.anchor.snap_ms, 80, 1200), ctx.cb.active)) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("顶墙期间已中止并释放");
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            if (!ack(ctx.device.set_wasd_keyboard(0))) {
                ctx.result.message = "顶墙按键释放未确认";
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            if (!sleep_while_active(35, ctx.cb.active)) {
                ctx.result.canceled = true;
                ctx.result.final_state = State::IDLE;
                ctx.result.message = ctx.resolve_cancel_message("已中止并停止");
                ctx.result.cleanup_known = ctx.cleanup_keys();
                return true;
            }
            // 4. 零误差直行起跳执行方案。
            ctx.notify(State::RUNNING, "墙角顶死起跑执行中", 0.0, ctx.result.final_yaw_delta_deg);
            movement::timeline::Callbacks tcb;
            tcb.permitted = ctx.cb.active;
            tcb.canceled = [&]() { return !ctx.cb.active(); };
            const auto tres = movement::timeline::run_plan(ctx.device, ctx.plan, ctx.move_config, tcb);
            ctx.keyboard_debt = false;
            ctx.result.cleanup_known = tres.cleanup_known;
            if (!tres.cleanup_known) {
                ctx.result.final_state = State::FAILED;
                ctx.result.message = "身法执行后按键释放未确认";
                return true;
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
            return true;
        }


    return true;
}

} // namespace movement::radar_assist::detail
