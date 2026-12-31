#include "aim/aim.h"
#include "aim/human_trajectory_internal.h"
#include "log/log.h"

#include <chrono>
#include <cmath>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <vector>

namespace {

using namespace std::chrono_literals;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void test_aim_config_compatibility_defaults() {
    const AimConfig defaults;
    check(!defaults.human_trajectory_enabled,
          "兼容性红线：AimConfig 默认构造必须保持 human_trajectory_enabled = false");
    check(!defaults.pistol_three_stage_reaim_enabled,
          "兼容性红线：AimConfig 默认构造必须保持 pistol_three_stage_reaim_enabled = false");
    check(!defaults.recoil_y_assist_enabled,
          "AimConfig 默认必须保持 recoil_y_assist_enabled = false");
}

void test_schema3_profile_parsing_and_math() {
    const auto doc = nlohmann::json::parse(R"({
        "schema": 3,
        "kinematics": {
            "fitts": { "a_ms": 47.54, "b_ms": 75.0, "w0_counts": 30.0 },
            "velocity_envelope_10bins": [0.27, 0.38, 0.44, 0.46, 0.46, 0.45, 0.43, 0.40, 0.36, 0.30],
            "arc_curvature": { "p25": 0.0326, "p50": 0.0621, "p75": 0.1173, "positive_sign_ratio": 0.537 },
            "ou_micro_jitter": { "sigma_counts_per_step": 0.2737, "tau_ms": 32.0 }
        }
    })");
    const auto profile = aim::detail::parse_human_trajectory_profile(doc);
    check(profile.loaded, "Schema 3 画像必须解析成功");
    check(std::fabs(profile.fitts_a_ms - 47.54f) < 0.01f, "fitts.a_ms 解析正确");
    check(std::fabs(profile.fitts_b_ms - 75.0f) < 0.01f, "fitts.b_ms 解析正确");
    check(std::fabs(profile.fitts_w0_counts - 30.0f) < 0.01f, "fitts.w0_counts 解析正确");
    check(std::fabs(profile.arc_p50 - 0.0621f) < 0.001f, "arc_curvature.p50 解析正确");
    check(std::fabs(profile.ou_sigma - 0.2737f) < 0.001f, "ou_micro_jitter.sigma 解析正确");

    // 非对称手腕圆弧形状在 u=0 / u=1 精确归零，在 u=1/3 峰值恰好为 1.0
    check(std::fabs(aim::detail::arc_bump_shape(0.0f)) < 1e-6f, "圆弧形状在 u=0 必须归零");
    check(std::fabs(aim::detail::arc_bump_shape(1.0f)) < 1e-6f, "圆弧形状在 u=1 必须归零");
    check(std::fabs(aim::detail::arc_bump_shape(1.0f / 3.0f) - 1.0f) < 1e-5f,
          "圆弧形状在 u=1/3 处峰值必须精确等于 1.0");

    // Fitts 耗时随距离单调递增并受 tempo_scale 线性调节
    const float t_near = aim::detail::compute_fitts_duration_ms(20.0f, profile, 1.0f);
    const float t_far = aim::detail::compute_fitts_duration_ms(120.0f, profile, 1.0f);
    const float t_slow = aim::detail::compute_fitts_duration_ms(120.0f, profile, 1.35f);
    check(t_far > t_near && t_near >= 70.0f && t_far <= 360.0f, "Fitts 耗时随距离单调递增");
    check(t_slow > t_far, "tempo_scale 放大时 Fitts 耗时成比例拉长");
}

void test_generator_five_triggers_and_invariants() {
    aim::detail::HumanTrajectoryProfile profile;
    profile.loaded = true;
    profile.fitts_a_ms = 55.0f;
    profile.fitts_b_ms = 65.0f;
    profile.fitts_w0_counts = 25.0f;
    profile.arc_p25 = 0.05f;
    profile.arc_p50 = 0.06f;
    profile.arc_p75 = 0.09f;
    profile.ou_sigma = 0.25f;

    aim::detail::HumanTrajectoryGenerator gen(profile, 20261229ULL);
    const auto t0 = std::chrono::steady_clock::now();

    // 1) 激活边沿触发拉枪 + 中途出现法向圆弧偏移
    const auto g1 = gen.advance(
        10, 240.0f, 160.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, true, false, false, 0.0f, t0);
    check(g1.just_triggered && g1.flick_active, "激活边沿大偏移必须触发拉枪");
    check(std::fabs(g1.arc_offset_roi_x) < 1e-4f && std::fabs(g1.arc_offset_roi_y) < 1e-4f,
          "u=0 起点圆弧偏移必须归零");

    const auto g_mid = gen.advance(
        10, 240.0f, 160.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 60ms);
    check(g_mid.flick_active && std::fabs(g_mid.arc_offset_roi_y) > 0.5f,
          "水平拉枪中段必须在垂直法向产生手腕圆弧偏移");
    check(g_mid.envelope_cap_counts > 0.0f && g_mid.envelope_cap_counts <= 9.0f,
          "拉枪期间必须输出钟形速度包络上限");

    // 2) 切 track_id 触发新拉枪
    const auto g_switch = gen.advance(
        11, 230.0f, 150.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 64ms);
    check(g_switch.just_triggered && g_switch.flick_active, "切换 track_id 必须触发新拉枪");

    // 3) >60ms 失锁间隙重连触发
    const auto g_gap = gen.advance(
        11, 230.0f, 150.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 135ms);
    check(g_gap.just_triggered && g_gap.flick_active, "超过 60ms 控制间隙重连必须触发拉枪");

    // 4) 同轨迹锚点突跳 >22px 触发
    const auto g_jump = gen.advance(
        11, 270.0f, 150.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 139ms);
    check(g_jump.just_triggered && g_jump.flick_active, "锚点突跳 >22px 必须触发拉枪");

    // 5) 空转无目标后重新入圈触发 + 死区静止 OU 微波动归零
    gen.on_no_target();
    const auto g_reenter = gen.advance(
        12, 220.0f, 160.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 143ms);
    check(g_reenter.just_triggered && g_reenter.flick_active, "空帧后目标重入必须触发拉枪");

    // 推进到 u=1 且目标落入死区，检查终点归零与 OU 死区静止归零
    const auto g_settle = gen.advance(
        12, 160.5f, 160.2f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, false, false, 0.0f, t0 + 400ms);
    check(!g_settle.flick_active &&
              std::fabs(g_settle.arc_offset_roi_x) < 1e-5f &&
              std::fabs(g_settle.arc_offset_roi_y) < 1e-5f &&
              std::fabs(g_settle.ou_jitter_x_counts) < 1e-5f &&
              std::fabs(g_settle.ou_jitter_y_counts) < 1e-5f,
          "终点归位进死区后圆弧偏移与 OU 微波动必须精确归零");

    // 6) recoil_y_owned 期间 Y 圆弧和 Y 抖动强制归零
    const auto g_recoil = gen.advance(
        12, 240.0f, 160.0f, 160.0f, 160.0f,
        1.0f, 1.0f, 0.5f, 0.5f, 1.5f, 9.0f,
        1.0f, 1.0f, 1.0f, false, true, false, 0.0f, t0 + 404ms);
    check(std::fabs(g_recoil.arc_offset_roi_y) < 1e-6f &&
              std::fabs(g_recoil.ou_jitter_y_counts) < 1e-6f,
          "recoil_y_owned 期间 Y 轴弧度偏移与 OU 抖动必须恒为 0");
}

void test_aim_end_to_end_human_trajectory_and_pistol_reaim() {
    // 验证沙鹰三段式重瞄节奏：0-125ms 不应期大幅降低增益；125-340ms/MOVING 软伴随；制动窗恢复全速收拢
    AimConfig cfg;
    cfg.min_confirmed_hits = 1;
    cfg.deadzone_pixels = 0.0f;
    cfg.smoothing = 1.0f;
    cfg.target_transition_ms = 0.0f;
    cfg.counts_per_pixel_x = 0.5f;
    cfg.counts_per_pixel_y = 0.5f;
    cfg.max_counts_per_frame = 9.0f;
    cfg.enable_delay_compensation = false;
    cfg.enable_prediction = false;
    cfg.human_trajectory_enabled = true;
    cfg.human_micro_jitter_scale = 0.0f; // 确定性比较三段幅值
    cfg.pistol_three_stage_reaim_enabled = true;
    Aim aim(cfg);

    const auto t0 = std::chrono::steady_clock::now();
    // 第1帧先建稳态追踪
    AimFrame f;
    f.sequence = 1;
    f.observation_epoch = 1;
    f.captured_at = f.control_at = t0;
    f.roi_width = f.roi_height = 320;
    f.control_center_x = f.control_center_y = 160.0f;
    f.lock_active = true;
    f.is_single_tap_pistol = true;
    f.preferred_part = AimFrame::PreferredPart::HEAD;
    f.detections = {{190, 140, 210, 160, 0.95f, 1}}; // head cx=200 => +40px
    const auto r_base = aim.process(f);
    check(r_base.status == AimStatus::SUCCESS && r_base.has_target, "沙鹰基线帧成功");

    // 第2帧触发 shot_fired_edge：0-125ms 不应期（增益 0.12 + 限幅 <=1.5 counts）
    f.sequence = 2;
    f.captured_at = f.control_at = t0 + 4ms;
    f.shot_fired_edge = true;
    f.cycle_moving = true;
    f.time_to_next_shot_ms = 550.0f;
    const auto r_refractory = aim.process(f);
    check(std::hypot(r_refractory.command.dx_counts, r_refractory.command.dy_counts) <= 2.0f,
          "沙鹰开火后 0-125ms 不应期输出必须被严格压低（防硬拽）");

    // 推进至 180ms（横移软伴随阶段）：限幅 <= 2.5 counts
    f.shot_fired_edge = false;
    f.sequence = 3;
    f.captured_at = f.control_at = t0 + 180ms;
    f.cycle_moving = true;
    f.time_to_next_shot_ms = 370.0f;
    const auto r_moving = aim.process(f);
    check(std::hypot(r_moving.command.dx_counts, r_moving.command.dy_counts) <= 3.0f,
          "沙鹰横移期软伴随不得满幅焊死头心");

    // 进入急停制动窗（cycle_moving=false, time_to_next_shot_ms=90 <= 115ms）：u=0 柔和起手后，中段（u≈0.28）钟形加速恢复收拢锁头
    f.sequence = 4;
    f.captured_at = f.control_at = t0 + 460ms;
    f.cycle_moving = false;
    f.time_to_next_shot_ms = 90.0f;
    (void)aim.process(f);
    f.sequence = 5;
    f.captured_at = f.control_at = t0 + 492ms;
    f.cycle_moving = false;
    f.time_to_next_shot_ms = 58.0f;
    const auto r_brake = aim.process(f);
    check(r_brake.has_command &&
              std::hypot(r_brake.command.dx_counts, r_brake.command.dy_counts) >
                  std::hypot(r_refractory.command.dx_counts, r_refractory.command.dy_counts),
          "沙鹰进入制动窗后必须恢复收拢锁头输出");
}

void test_ou_jitter_zero_deadlock_and_no_reverse_kick() {
    // 1) 多随机种子下右侧固定目标跟踪：即使 OU 存在负值波动，绝不能把斜坡前驱污染成异号导致 0 死锁或反向踢枪
    for (std::uint64_t seed_idx = 0; seed_idx < 8; ++seed_idx) {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.deadzone_pixels = 1.5f;
        cfg.smoothing = 0.438f;
        cfg.counts_per_pixel_x = 0.425f;
        cfg.counts_per_pixel_y = 0.400f;
        cfg.max_counts_per_frame = 9.0f;
        cfg.output_slew_counts_per_second = 480.0f;
        cfg.target_transition_ms = 38.0f;
        cfg.soft_zone_radius_percent = 0.0f;
        cfg.enable_delay_compensation = true;
        cfg.control_delay_ms = 22.0f;
        cfg.max_delay_compensation_ms = 50.0f;
        cfg.max_delay_compensation_percent = 30.0f;
        cfg.enable_prediction = false;
        cfg.human_trajectory_enabled = true;
        cfg.human_micro_jitter_scale = 1.0f;
        Aim aim(cfg);

        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        float target_x = 200.0f + static_cast<float>(seed_idx);
        int zero_streak = 0;
        for (int i = 0; i < 30; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t0 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160.0f;
            f.lock_active = true;
            f.detections = {{target_x - 20.0f, 110.0f, target_x + 20.0f, 210.0f, 0.92f, 0}};
            const auto r = aim.process(f);
            check(r.command.dx_counts >= 0, "右侧目标追踪期间 OU 抖动不得造成反向负输出");
            if (r.command.dx_counts == 0) ++zero_streak;
            else zero_streak = 0;
            check(zero_streak <= 2, "OU 抖动不得造成斜坡异号死锁连续零输出");
        }
    }

    // 2) 目标明显偏右时遇到虚假反向光流速度或 INCONSISTENT，不得向远离目标的左侧反向推飞
    {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.deadzone_pixels = 1.5f;
        cfg.smoothing = 0.438f;
        cfg.counts_per_pixel_x = 0.425f;
        cfg.counts_per_pixel_y = 0.400f;
        cfg.max_counts_per_frame = 9.0f;
        cfg.output_slew_counts_per_second = 480.0f;
        cfg.target_transition_ms = 38.0f;
        cfg.enable_delay_compensation = true;
        cfg.control_delay_ms = 22.0f;
        cfg.max_delay_compensation_ms = 50.0f;
        cfg.enable_prediction = false;
        cfg.human_trajectory_enabled = true;
        Aim aim(cfg);

        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (int i = 0; i < 16; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t0 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160.0f;
            f.lock_active = true;
            // 目标先快速左移建立左向残差/速度，随后突然保持在右侧 +18px（远离中心）
            const float cx = (i < 6) ? (220.0f - static_cast<float>(i) * 7.0f) : 178.0f;
            f.detections = {{cx - 20.0f, 110.0f, cx + 20.0f, 210.0f, 0.92f, 0}};
            if (i > 0) {
                f.background_motion_x = {
                    (i == 6) ? AimBackgroundMotionStatus::INCONSISTENT : AimBackgroundMotionStatus::VALID,
                    static_cast<std::uint64_t>(i), f.sequence,
                    f.captured_at - std::chrono::microseconds(4167),
                    f.captured_at, 1, 0.0f, (i == 6) ? 0.0f : 0.92f, 0.0f, (i == 6) ? 0 : 6};
            }
            const auto r = aim.process(f);
            if (i >= 6) {
                check(r.command.dx_counts >= 0,
                      "目标偏右 >18px 时 residual_role 护栏必须阻止向远离目标的左侧反向推飞");
            }
        }
    }
}

void test_sniper_straight_full_diagonal_capture() {
    AimConfig cfg;
    cfg.min_confirmed_hits = 1;
    cfg.deadzone_pixels = 1.5f;
    cfg.acquisition_range_percent = 90.0f;
    cfg.body_aim_height_ratio = 0.20f;
    cfg.smoothing = 0.438f;
    cfg.counts_per_pixel_x = 0.425f;
    cfg.counts_per_pixel_y = 0.400f;
    cfg.max_counts_per_frame = 9.0f;
    cfg.output_slew_counts_per_second = 480.0f;
    cfg.target_transition_ms = 38.0f;
    cfg.enable_delay_compensation = false;
    cfg.enable_prediction = false;
    cfg.human_trajectory_enabled = true;
    cfg.human_arc_strength = 1.0f;
    cfg.human_micro_jitter_scale = 1.0f;

    const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    // 1) 位于 ROI 对角角落（最近边缘距离约 148.5px > 90% * 160 = 144px），非狙击不捕获，狙击全对角立即捕获
    {
        Aim non_sniper(cfg);
        AimFrame f;
        f.sequence = 1;
        f.observation_epoch = 1;
        f.captured_at = f.control_at = t0;
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        f.is_sniper = false;
        f.detections = {{265.0f, 15.0f, 305.0f, 55.0f, 0.92f, 0}};
        check(!non_sniper.process(f).has_target, "非狙击 90% 获取半径不得捕获超距角落目标");
    }

    Aim sniper(cfg);
    int max_step_sq = 0;
    double sniper_diag_first_step = 0.0;
    for (int i = 0; i < 16; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = t0 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(1);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        f.is_sniper = true;
        f.detections = {{265.0f, 15.0f, 305.0f, 115.0f, 0.92f, 0}};
        const auto r = sniper.process(f);
        check(r.has_target, "狙击全对角获取半径必须捕获角落目标");
        check(std::fabs(r.target.base_aim_y - (15.0f + 100.0f * 0.32f)) < 1.0f,
              "重狙身体瞄点必须落在胸部稳定位置 (0.32)");
        const int sq = r.command.dx_counts * r.command.dx_counts +
            r.command.dy_counts * r.command.dy_counts;
        if (i == 0) sniper_diag_first_step = std::sqrt(static_cast<double>(sq));
        max_step_sq = std::max(max_step_sq, sq);
    }
    check(max_step_sq >= 36 && sniper_diag_first_step <= 7.0,
          "狙击模式必须具中高速加速能力且首帧不得一帧瞬拉满幅");

    // 2) SSG08 与 AWP 统一瞄准上胸（0.26~0.32），且栓动狙击击发后 320ms 退镜期内抑制 Aim 输出，期满立即恢复。
    Aim ssg(cfg);
    for (int i = 0; i < 4; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = t0 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(1);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        f.is_sniper = true;
        f.is_bolt_sniper = true;
        f.preferred_part = AimFrame::PreferredPart::BODY;
        // body [200, 100, 240, 200], head [212, 104, 228, 120] -> 胸部 0.32 => y = 132
        f.detections = {{200.0f, 100.0f, 240.0f, 200.0f, 0.92f, 0},
                        {212.0f, 104.0f, 228.0f, 120.0f, 0.88f, 1}};
        const auto r = ssg.process(f);
        check(r.has_target && std::fabs(r.target.base_aim_y - 132.0f) < 1.5f,
              "SSG08 与 AWP 统一瞄准胸部稳定位置 (0.32)");
    }
    // 触发栓动击发边沿 -> 320ms 内抑制 Aim 输出，满 320ms 后立即恢复锁定与输出
    {
        AimFrame shot;
        shot.sequence = 5;
        shot.observation_epoch = 1;
        shot.captured_at = t0 + std::chrono::milliseconds(20);
        shot.control_at = shot.captured_at + std::chrono::milliseconds(1);
        shot.roi_width = shot.roi_height = 320;
        shot.control_center_x = shot.control_center_y = 160.0f;
        shot.lock_active = true;
        shot.is_sniper = true;
        shot.is_bolt_sniper = true;
        shot.shot_fired_edge = true;
        shot.preferred_part = AimFrame::PreferredPart::BODY;
        shot.detections = {{200.0f, 100.0f, 240.0f, 200.0f, 0.92f, 0}};
        const auto r_shot = ssg.process(shot);
        check(!r_shot.has_command && !r_shot.has_target,
              "栓动狙击击发退镜期首帧必须立即抑制 Aim 并清轨迹");

        AimFrame hold = shot;
        hold.sequence = 6;
        hold.shot_fired_edge = false;
        hold.captured_at = t0 + std::chrono::milliseconds(200);
        hold.control_at = hold.captured_at + std::chrono::milliseconds(1);
        const auto r_mid = ssg.process(hold);
        check(!r_mid.has_command && !r_mid.has_target,
              "栓动狙击击发后 180ms（<320ms）退镜期内不得继续下拽死尸");

        AimFrame recover = shot;
        recover.sequence = 7;
        recover.shot_fired_edge = false;
        recover.captured_at = t0 + std::chrono::milliseconds(360);
        recover.control_at = recover.captured_at + std::chrono::milliseconds(1);
        const auto r_rec = ssg.process(recover);
        check(r_rec.has_target && std::fabs(r_rec.target.base_aim_y - 132.0f) < 1.5f,
              "栓动狙击满 320ms 后立即恢复胸部 0.32 锁定，不拖延后续预瞄");
    }

    // 3) 水平大距离拉枪必须真实产出垂直法向手腕微弧（非死直线 dy==0）且具钟形加减速曲线，
    //    同时狙击模式比步枪略快但首帧同样不得瞬拉满幅。
    {
        AimConfig hcfg = cfg;
        hcfg.max_counts_per_frame = 10.0f;
        hcfg.output_slew_counts_per_second = 520.0f;
        hcfg.target_transition_ms = 42.0f;
        hcfg.smoothing = 0.45f;
        hcfg.soft_zone_radius_percent = 0.0f;
        hcfg.human_arc_strength = 1.0f;
        hcfg.human_micro_jitter_scale = 0.0f;
        Aim human_aim(hcfg);
        int max_abs_dy = 0;
        double rifle_first_step = 0.0;
        double rifle_peak_step = 0.0;
        float cx_target = 270.0f;
        for (int i = 0; i < 16; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t0 + std::chrono::seconds(1) + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160.0f;
            f.lock_active = true;
            // 纯水平偏移（base_aim_y == 160.0f），Y 输出完全来自人手手腕微弧
            f.detections = {{cx_target - 20.0f, 140.0f, cx_target + 20.0f, 240.0f, 0.94f, 0}};
            const auto r = human_aim.process(f);
            max_abs_dy = std::max(max_abs_dy, std::abs(r.command.dy_counts));
            const double st = std::hypot(r.command.dx_counts, r.command.dy_counts);
            if (i == 0) rifle_first_step = st;
            rifle_peak_step = std::max(rifle_peak_step, st);
            cx_target -= static_cast<float>(r.command.dx_counts) / hcfg.counts_per_pixel_x * 0.35f;
        }
        check(max_abs_dy >= 1 && rifle_peak_step > rifle_first_step + 1.5 && rifle_first_step <= 5.0,
              "步枪纯水平大拉枪必须真实体现人手垂直微弧、钟形爬升且首帧不瞬拉");

        Aim sniper_aim(hcfg);
        double sniper_first_step = 0.0;
        double sniper_peak_step = 0.0;
        cx_target = 270.0f;
        for (int i = 0; i < 16; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t0 + std::chrono::seconds(2) + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160.0f;
            f.lock_active = true;
            f.is_sniper = true;
            f.detections = {{cx_target - 20.0f, 140.0f, cx_target + 20.0f, 240.0f, 0.94f, 0}};
            const auto r = sniper_aim.process(f);
            const double st = std::hypot(r.command.dx_counts, r.command.dy_counts);
            if (i == 0) sniper_first_step = st;
            sniper_peak_step = std::max(sniper_peak_step, st);
            cx_target -= static_cast<float>(r.command.dx_counts) / hcfg.counts_per_pixel_x * 0.35f;
        }
        check(sniper_peak_step > rifle_peak_step && sniper_first_step <= 7.0,
              "狙击水平拉枪峰值步长必须略快于步枪，且首帧同样不得一帧瞬拉");
    }
}

void test_physical_fitts_bell_and_diagonal_wrist_arc() {
    aim::detail::HumanTrajectoryProfile profile;
    profile.loaded = true;
    profile.fitts_a_ms = 48.87f;
    profile.fitts_b_ms = 75.0f;
    profile.fitts_w0_counts = 30.0f;
    profile.arc_p25 = 0.032f;
    profile.arc_p50 = 0.0615f;
    profile.arc_p75 = 0.1163f;
    profile.arc_positive_ratio = 0.538f;
    profile.ou_sigma = 0.27f;

    // 1) 75px 拉枪（物理计数约 143.8）在 tempo=1.00 下 Fitts 时长应落入真实人手区间 [170, 270]ms，
    //    且 5-bin 速度包络呈清晰起升 -> 中段峰值 -> 尾段减速钟形。
    const float phys_75 = 75.0f / 0.5215f;
    const float dur_75 = aim::detail::compute_fitts_duration_ms(phys_75, profile, 1.00f);
    check(dur_75 >= 170.0f && dur_75 <= 270.0f,
          "75px 物理计数 Fitts 时长必须落入真实人手区间 [170, 270]ms");
    const float env_start = aim::detail::sample_bell_envelope(0.02f, profile.velocity_envelope);
    const float env_mid = aim::detail::sample_bell_envelope(0.38f, profile.velocity_envelope);
    const float env_tail = aim::detail::sample_bell_envelope(0.95f, profile.velocity_envelope);
    check(env_mid > 0.90f && env_start < env_mid * 0.45f && env_tail < env_mid * 0.45f,
          "钟形速度包络必须首尾显著低于中段峰值，禁止退化为平顶梯形");

    // 2) 水平与对角大距离闭环拉枪（110px）均须产出可见手腕微弧（max_perp >= 5 counts），且不过冲。
    AimConfig cfg;
    cfg.min_confirmed_hits = 1;
    cfg.deadzone_pixels = 1.5f;
    cfg.body_aim_height_ratio = 0.235f;
    cfg.smoothing = 0.38f;
    cfg.counts_per_pixel_x = 0.425f;
    cfg.counts_per_pixel_y = 0.400f;
    cfg.plant_source_pixels_per_count_y = 0.5215f;
    cfg.max_counts_per_frame = 8.5f;
    cfg.output_slew_counts_per_second = 420.0f;
    cfg.target_transition_ms = 52.0f;
    cfg.soft_zone_radius_percent = 0.0f;
    cfg.enable_delay_compensation = false;
    cfg.enable_prediction = false;
    cfg.human_trajectory_enabled = true;
    cfg.human_tempo_scale = 1.0f;
    cfg.human_arc_strength = 1.0f;
    cfg.human_micro_jitter_scale = 0.0f;

    const auto run_case = [&](float dx_px, float dy_px) {
        Aim aim(cfg);
        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        float tx = 160.0f + dx_px;
        float ty = 160.0f + dy_px;
        double px = 0.0, py = 0.0;
        std::vector<std::pair<double, double>> pts{{0.0, 0.0}};
        for (int i = 0; i < 90; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t0 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160.0f;
            f.lock_active = true;
            const float bh = 100.0f;
            f.detections = {{tx - 20.0f, ty - bh * 0.235f, tx + 20.0f, ty + bh * (1.0f - 0.235f), 0.94f, 0}};
            const auto r = aim.process(f);
            px += r.command.dx_counts;
            py += r.command.dy_counts;
            pts.push_back({px, py});
            tx -= static_cast<float>(r.command.dx_counts) * 0.5215f;
            ty -= static_cast<float>(r.command.dy_counts) * 0.5215f;
        }
        const double chord = std::hypot(px, py);
        check(chord > 20.0, "闭环拉枪必须有效收敛向目标");
        const double ux = px / chord, uy = py / chord;
        double max_perp = 0.0;
        for (const auto& [x, y] : pts) {
            max_perp = std::max(max_perp, std::fabs(-uy * x + ux * y));
        }
        check(max_perp >= 5.0, "水平/对角大拉枪必须真实产出 >=5 counts 可见手腕微弧");
        check(std::hypot(tx - 160.0f, ty - 160.0f) <= 6.0f, "带弧闭环拉枪终点必须平滑收拢命中");
    };
    run_case(110.0f, 0.0f);
    run_case(95.0f, -55.0f);
}

void test_zero_s_curve_under_loop_delay_and_natural_mode_mix() {
    AimConfig cfg;
    cfg.min_confirmed_hits = 1;
    cfg.deadzone_pixels = 1.5f;
    cfg.body_aim_height_ratio = 0.235f;
    cfg.smoothing = 0.38f;
    cfg.counts_per_pixel_x = 0.425f;
    cfg.counts_per_pixel_y = 0.400f;
    cfg.plant_source_pixels_per_count_y = 0.5215f;
    cfg.max_counts_per_frame = 8.5f;
    cfg.output_slew_counts_per_second = 420.0f;
    cfg.target_transition_ms = 52.0f;
    cfg.soft_zone_radius_percent = 0.0f;
    cfg.enable_delay_compensation = true;
    cfg.control_delay_ms = 15.0f;
    cfg.max_delay_compensation_ms = 44.0f;
    cfg.enable_prediction = false;
    cfg.human_trajectory_enabled = true;
    cfg.human_tempo_scale = 1.0f;
    cfg.human_arc_strength = 1.0f;
    cfg.human_micro_jitter_scale = 1.0f;

    // 覆盖训练场实测暴露 S 形的全部典型靶位：浅斜角 (+153.9,+9.4)、左上对角 (-149.3,-64.1)、
    // 右下大对角 (+110.1,+103.5)、左右水平往返切靶、中距斜拉与短距微调。
    const std::vector<std::pair<float, float>> targets = {
        {153.9f, 9.4f},   {-149.3f, -64.1f}, {110.1f, 103.5f}, {-135.0f, 11.5f},
        {95.0f, -55.0f},  {-118.0f, 0.0f},   {18.0f, -6.0f},   {126.0f, -8.5f},
        {-88.0f, 64.0f},  {74.0f, 0.0f},     {-22.0f, 9.0f},   {-142.0f, -12.0f},
        {104.0f, 48.0f},  {-96.0f, -42.0f},  {62.0f, -35.0f},  {-128.0f, 24.0f},
        {21.0f, 4.0f},    {138.0f, 0.0f},    {-76.0f, -58.0f}, {84.0f, 14.0f},
        {-112.0f, -7.5f}, {68.0f, 52.0f},    {-54.0f, 28.0f},  {145.0f, -32.0f},
        {-16.0f, -8.0f},  {92.0f, 6.5f},     {-124.0f, 44.0f}, {78.0f, -19.0f},
        {-105.0f, 0.0f},  {116.0f, -68.0f}
    };

    const auto evaluate_suite = [&](bool is_sniper) {
        Aim aim(cfg);
        auto now = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::uint64_t seq = 1;
        int s_curve_count = 0;
        int near_straight_count = 0;
        int shallow_c_arc_count = 0;
        int long_near_straight = 0;
        int long_total = 0;
        std::vector<double> arc_ratios;
        std::vector<double> straightnesses;

        for (std::size_t ti = 0; ti < targets.size(); ++ti) {
            // 每次切新靶推进 observation_epoch 或插入失锁帧清空旧轨迹驻留，聚焦纯控制器+轨迹引擎闭环动态
            {
                AimFrame empty;
                empty.sequence = seq++;
                empty.observation_epoch = static_cast<std::uint64_t>(ti + 1);
                empty.captured_at = now;
                empty.control_at = now + 1ms;
                empty.roi_width = empty.roi_height = 320;
                empty.control_center_x = empty.control_center_y = 160.0f;
                empty.lock_active = false;
                empty.is_sniper = is_sniper;
                (void)aim.process(empty);
                now += std::chrono::microseconds(4167);
            }

            const float init_dx = targets[ti].first;
            const float init_dy = targets[ti].second;
            const float init_dist = std::hypot(init_dx, init_dy);
            float tx = 160.0f + init_dx;
            float ty = 160.0f + init_dy;
            // 真实 4 帧 (~16.7ms) 视觉反馈延迟 FIFO
            std::array<std::pair<int, int>, 4> delay_fifo{};
            double sum_x = 0.0, sum_y = 0.0, path_len = 0.0;
            std::vector<std::pair<double, double>> pts{{0.0, 0.0}};
            int settle_streak = 0;

            for (int f_idx = 0; f_idx < 115; ++f_idx) {
                // 4 帧前的鼠标指令在本帧生效到画面坐标上
                const auto [eff_dx, eff_dy] = delay_fifo[static_cast<std::size_t>(f_idx % 4)];
                tx -= static_cast<float>(eff_dx) * 0.5215f;
                ty -= static_cast<float>(eff_dy) * 0.5215f;

                AimFrame f;
                f.sequence = seq++;
                f.observation_epoch = static_cast<std::uint64_t>(ti + 1);
                f.captured_at = now;
                f.control_at = now + 1ms;
                f.roi_width = f.roi_height = 320;
                f.control_center_x = f.control_center_y = 160.0f;
                f.lock_active = true;
                f.is_sniper = is_sniper;
                const float bh = 100.0f;
                const float aim_ratio = is_sniper ? 0.32f : 0.235f;
                f.detections = {{tx - 20.0f, ty - bh * aim_ratio, tx + 20.0f, ty + bh * (1.0f - aim_ratio), 0.94f, 0}};
                const auto r = aim.process(f);
                delay_fifo[static_cast<std::size_t>(f_idx % 4)] = {r.command.dx_counts, r.command.dy_counts};

                sum_x += r.command.dx_counts;
                sum_y += r.command.dy_counts;
                path_len += std::hypot(r.command.dx_counts, r.command.dy_counts);
                pts.push_back({sum_x, sum_y});

                // 对角大拉枪单轴单调性硬校验：绝不允许像旧版 bout #88 一样向远离初始大误差轴的反方向倒走 >1 count
                if (std::fabs(init_dx) > 15.0f) {
                    check(init_dx > 0.0f ? (sum_x >= -1.0) : (sum_x <= 1.0),
                          "15ms 环路延迟下 X 轴大位移拉枪严禁反向倒走");
                }
                if (std::fabs(init_dy) > 15.0f) {
                    check(init_dy > 0.0f ? (sum_y >= -1.0) : (sum_y <= 1.0),
                          "15ms 环路延迟下 Y 轴大位移拉枪严禁反向倒走（根除对角先反走再急拐的 J/S 钩子）");
                }

                now += std::chrono::microseconds(4167);
                if (std::hypot(tx - 160.0f, ty - 160.0f) <= 2.4f) {
                    if (++settle_streak >= 5) break;
                } else {
                    settle_streak = 0;
                }
            }

            const double chord = std::hypot(sum_x, sum_y);
            const double rem_err = std::hypot(tx - 160.0f, ty - 160.0f);
            if (!(chord > 10.0 && rem_err <= 4.5)) {
                std::cerr << "FAIL ti=" << ti << " sniper=" << is_sniper
                          << " init=(" << init_dx << "," << init_dy << ") chord=" << chord
                          << " rem_err=" << rem_err << " sum=(" << sum_x << "," << sum_y << ")\n";
            }
            check(chord > 10.0 && rem_err <= 4.5,
                  "15ms 视觉延迟闭环下所有角度拉枪必须平稳收敛入靶");
            const double ux = sum_x / chord;
            const double uy = sum_y / chord;
            double max_pos = 0.0, min_neg = 0.0;
            for (const auto& [x, y] : pts) {
                const double lat = -uy * x + ux * y;
                max_pos = std::max(max_pos, lat);
                min_neg = std::min(min_neg, lat);
            }
            const double peak_abs = std::max(max_pos, -min_neg);
            const double second_lobe = std::min(max_pos, -min_neg);
            // S 形双侧过零判据：反侧第二瓣既超过整数栅格+微颤底噪 (1.8 counts ≈ 0.9px) 又达到弦长 2%
            if (second_lobe >= 1.8 && second_lobe >= 0.020 * chord) {
                ++s_curve_count;
            }
            if (peak_abs < 2.2) {
                ++near_straight_count;
            } else {
                ++shallow_c_arc_count;
            }
            if (init_dist >= 30.0f) {
                ++long_total;
                if (peak_abs < 2.5) ++long_near_straight;
            }
            // 短距微调 (<25px) 必须保持干净近直线，不得强行画弧
            if (init_dist < 25.0f) {
                check(peak_abs <= 2.2, "短距微调 (<25px) 必须走干净直线，禁止强行画弧");
            }
            arc_ratios.push_back(peak_abs / chord);
            straightnesses.push_back(chord / std::max(1e-5, path_len));
        }

        std::sort(arc_ratios.begin(), arc_ratios.end());
        std::sort(straightnesses.begin(), straightnesses.end());
        const double med_arc = arc_ratios[arc_ratios.size() / 2];
        const double p90_arc = arc_ratios[static_cast<std::size_t>(arc_ratios.size() * 0.90)];
        const double med_str = straightnesses[straightnesses.size() / 2];
        std::cout << (is_sniper ? "[SNIPER]" : "[RIFLE]")
                  << " N=" << targets.size()
                  << " s_curve=" << s_curve_count
                  << " near_straight=" << near_straight_count
                  << " shallow_c_arc=" << shallow_c_arc_count
                  << " long_straight=" << long_near_straight << "/" << long_total
                  << " arc_p50=" << med_arc << " arc_p90=" << p90_arc
                  << " straightness_p50=" << med_str << "\n";

        check(s_curve_count == 0, "15ms 延迟闭环连续切靶必须严格 0 次双侧过零 S 形轨迹");
        check(near_straight_count >= 8 && shallow_c_arc_count >= 10 && long_near_straight >= 5,
              "连续拉枪必须自然混合肘部直拉模态与手腕单侧浅 C 弧模态，拒绝每枪千篇一律走曲线");
        check(med_arc <= 0.050 && p90_arc <= 0.072 && med_str >= 0.985,
              "轨迹弧度必须克制自然（中位弧弦比 <=5%、中位直度 >=0.985）");
    };

    evaluate_suite(false);
    evaluate_suite(true);
}

void test_pistol_head_drop_burst_heat_and_diagonal_y_continuity() {
    using namespace std::chrono_literals;
    // 1) 手枪头框基准瞄点下移：fast pistol (0.68) > single-tap pistol (0.62) > rifle (0.56)
    const auto make_aim = [] {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.deadzone_pixels = 0.0f;
        cfg.smoothing = 0.40f;
        cfg.counts_per_pixel_x = 0.425f;
        cfg.counts_per_pixel_y = 0.400f;
        cfg.max_counts_per_frame = 8.5f;
        cfg.output_slew_counts_per_second = 420.0f;
        cfg.target_transition_ms = 38.0f;
        cfg.enable_delay_compensation = true;
        cfg.control_delay_ms = 22.0f;
        cfg.max_delay_compensation_ms = 50.0f;
        cfg.human_trajectory_enabled = true;
        cfg.human_micro_jitter_scale = 0.0f;
        return cfg;
    };
    const auto t0 = std::chrono::steady_clock::now() + 1s;
    const auto query_head_y = [&](bool is_pistol, bool is_fast, bool is_single, bool head_only_case) {
        Aim aim(make_aim());
        AimFrame f;
        f.sequence = 1; f.observation_epoch = 1;
        f.captured_at = t0; f.control_at = t0 + 1ms;
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        f.preferred_part = AimFrame::PreferredPart::HEAD;
        f.is_pistol = is_pistol;
        f.is_fast_pistol = is_fast;
        f.is_single_tap_pistol = is_single;
        if (head_only_case) {
            f.detections = {{152.0f, 130.0f, 168.0f, 150.0f, 0.92f, 1}}; // 16x20 head_only
        } else {
            f.detections = {{140.0f, 100.0f, 180.0f, 220.0f, 0.92f, 0},
                            {152.0f, 102.0f, 168.0f, 122.0f, 0.92f, 1}}; // head h=20
        }
        return aim.process(f).target.base_aim_y;
    };
    const float y_rifle = query_head_y(false, false, false, false);
    const float y_deagle = query_head_y(true, false, true, false);
    const float y_fast = query_head_y(true, true, false, false);
    check(y_fast > y_deagle && y_deagle > y_rifle,
          "快手枪头框瞄点必须低于单发手枪，单发手枪必须低于步枪（防偏高空枪）");
    check(std::fabs(query_head_y(true, true, false, true) - (130.0f + 20.0f * 0.64f)) < 0.1f,
          "快手枪 head_only 瞄点比例必须为 0.64f");

    // 2) 快手枪连续开火热度下移及 300ms+ 衰减
    {
        Aim aim(make_aim());
        AimFrame f;
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        f.preferred_part = AimFrame::PreferredPart::HEAD;
        f.is_pistol = true;
        f.is_fast_pistol = true;
        f.detections = {{140.0f, 100.0f, 180.0f, 220.0f, 0.92f, 0},
                        {152.0f, 102.0f, 168.0f, 122.0f, 0.92f, 1}};
        f.sequence = 1; f.observation_epoch = 1;
        f.captured_at = t0; f.control_at = t0 + 1ms;
        const float y0 = aim.process(f).target.base_aim_y;
        float y_hot = y0;
        for (int s = 1; s <= 3; ++s) {
            f.sequence = static_cast<std::uint64_t>(s + 1);
            f.captured_at = t0 + std::chrono::milliseconds(s * 60);
            f.control_at = f.captured_at + 1ms;
            f.shot_fired_edge = true;
            y_hot = aim.process(f).target.base_aim_y;
        }
        check(y_hot > y0 + 2.0f, "快手枪连点 3 发后瞄点必须明显下移补偿弹道上扬");
        f.shot_fired_edge = false;
        f.sequence = 5;
        f.captured_at = t0 + 580ms;
        f.control_at = f.captured_at + 1ms;
        const float y_cool = aim.process(f).target.base_aim_y;
        check(y_cool < y_hot, "停射 400ms 后快手枪热度下移补偿必须明显衰减");
    }

    // 3) 横向大位移 + 垂直 -12px 误差：浅 C 弧不得吞掉 Y 造成连续多帧 dy==0 的 L 形折角
    {
        Aim aim(make_aim());
        const auto t1 = t0 + 2s;
        float cx = 160.0f, cy = 160.0f;
        int max_y_zero_streak = 0;
        int cur_y_zero = 0;
        for (int i = 0; i < 40; ++i) {
            AimFrame f;
            f.sequence = static_cast<std::uint64_t>(i + 1);
            f.observation_epoch = 1;
            f.captured_at = t1 + std::chrono::microseconds(static_cast<long long>(i) * 4167LL);
            f.control_at = f.captured_at + 1ms;
            f.roi_width = f.roi_height = 320;
            f.control_center_x = 160.0f; f.control_center_y = 160.0f;
            f.lock_active = true;
            f.preferred_part = AimFrame::PreferredPart::BODY;
            const float tx = 250.0f - (cx - 160.0f);
            const float ty = 148.0f - (cy - 160.0f);
            f.detections = {{tx - 15.0f, ty - 25.0f, tx + 15.0f, ty + 75.0f, 0.92f, 0}};
            const auto r = aim.process(f);
            if (std::fabs(ty - 160.0f) >= 5.0f) {
                if (r.command.dy_counts == 0) ++cur_y_zero;
                else cur_y_zero = 0;
                max_y_zero_streak = std::max(max_y_zero_streak, cur_y_zero);
            }
            cx += r.command.dx_counts * 0.52f;
            cy += r.command.dy_counts * 0.52f;
        }
        check(max_y_zero_streak <= 10, "横向大位移伴随 >=5px 垂直误差时不得长期冻结 Y 轴形成 L 形折角");
    }
}

} // namespace

int main() {
    LogConfig log_cfg;
    log_cfg.enable_console = log_cfg.enable_file = log_cfg.enable_ringbuf = false;
    Log::init(log_cfg);
    try {
        test_aim_config_compatibility_defaults();
        test_schema3_profile_parsing_and_math();
        test_generator_five_triggers_and_invariants();
        test_aim_end_to_end_human_trajectory_and_pistol_reaim();
        test_ou_jitter_zero_deadlock_and_no_reverse_kick();
        test_sniper_straight_full_diagonal_capture();
        test_physical_fitts_bell_and_diagonal_wrist_arc();
        test_zero_s_curve_under_loop_delay_and_natural_mode_mix();
        test_pistol_head_drop_burst_heat_and_diagonal_y_continuity();
        Log::shutdown();
        std::cout << "aim_human_kinematics_tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        Log::shutdown();
        std::cerr << "[失败] " << e.what() << '\n';
        return 1;
    }
}
