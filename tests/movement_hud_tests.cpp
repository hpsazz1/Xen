#include "movement/input_motion.h"
#include "overlay/movement_hud_model.h"
#include "weapon/weapon_movement.h"

#include <chrono>
#include <cmath>
#include <iostream>

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) {
        ++failures;
        std::cerr << "[失败] " << message << '\n';
    }
}
bool close(double value, double expected, double tolerance = 0.02) {
    return std::abs(value - expected) <= tolerance;
}
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct HudHarness {
    MovementHudModel model;
    Clock::time_point now{};
    MovementHudFrame step(const MovementHudInput& input, Clock::duration duration) {
        now += duration;
        return model.update(input, now);
    }
};

MovementHudInput hud_input(MovementHudInputSource source, std::string_view weapon,
                           std::string_view label) {
    MovementHudInput input;
    input.source = source;
    input.weapon_id = weapon;
    input.weapon_label = label;
    return input;
}
}

int main() {
    using namespace std::chrono_literals;

    movement::InputMotionEstimator estimator;
    movement::InputMotionInput input;
    input.max_player_speed_u_per_s = 250;
    auto result = estimator.update(0.01, input);
    expect(!result.horizontal_available && !result.vertical_available,
           "输入无效时速度不可用");
    input.valid = true;
    input.forward = true;
    result = estimator.update(0.01, input);
    expect(!result.horizontal_available,
           "首次有效输入仍按住方向键时必须等待全松同步");
    input.forward = false;
    result = estimator.update(0.01, input);
    expect(result.horizontal_available && result.vertical_available,
           "方向键和跳跃均释放后可同步");
    input.forward = true;
    result = estimator.update(0.01, input);
    expect(close(result.horizontal_speed, 13.75),
           "水平加速使用校准后的 Source 加速度步进");
    result = estimator.update(1.0, input);
    expect(close(result.horizontal_speed, 250.0),
           "持续同向输入限制在武器最大速度");
    input.forward = false;
    result = estimator.update(0.1, input);
    expect(close(result.horizontal_speed, 145.47, 0.05),
           "松键按 Source 地面摩擦减速");
    result = estimator.update(1.0, input);
    expect(close(result.horizontal_speed, 0.0),
           "松键足够时间后模型归零");

    input.right = true;
    result = estimator.update(1.0, input);
    result = estimator.update(0.0, input);
    input.right = false;
    input.left = true;
    result = estimator.update(0.2, input);
    expect(result.right_speed < 0.0 &&
               close(result.horizontal_speed, 83.55, 0.05),
           "反向输入跨越零点后产生对侧速度");
    input.right = false;
    input.left = false;
    input.forward = true;
    input.right = true;
    result = estimator.update(1.0, input);
    expect(close(result.horizontal_speed, 250.0),
           "斜向输入保持最大速度而不是 √2 倍");

    struct DiagonalCase {
        bool forward, left, back, right;
        double forward_sign, right_sign;
    };
    const DiagonalCase diagonal_cases[] = {
        {true, false, false, true, 1.0, 1.0},
        {true, true, false, false, 1.0, -1.0},
        {false, false, true, true, -1.0, 1.0},
        {false, true, true, false, -1.0, -1.0},
    };
    for (const auto& diagonal : diagonal_cases) {
        movement::InputMotionEstimator diagonal_estimator;
        movement::InputMotionInput diagonal_input;
        diagonal_input.valid = true;
        diagonal_input.max_player_speed_u_per_s = 250;
        diagonal_estimator.update(0.01, diagonal_input);
        diagonal_input.forward = diagonal.forward;
        diagonal_input.left = diagonal.left;
        diagonal_input.back = diagonal.back;
        diagonal_input.right = diagonal.right;
        const auto diagonal_result = diagonal_estimator.update(2.0, diagonal_input);
        expect(close(diagonal_result.horizontal_speed, 250.0, 0.05) &&
                   diagonal_result.forward_speed * diagonal.forward_sign > 0.0 &&
                   diagonal_result.right_speed * diagonal.right_sign > 0.0,
               "WASD 四个斜向组合均归一化到武器最大速度");
    }

    const auto run_modifier = [](bool walk, bool duck, bool diagonal) {
        movement::InputMotionEstimator modifier_estimator;
        movement::InputMotionInput modifier_input;
        modifier_input.valid = true;
        modifier_input.max_player_speed_u_per_s = 215;
        modifier_estimator.update(0.01, modifier_input);
        modifier_input.forward = true;
        modifier_input.right = diagonal;
        modifier_input.walk = walk;
        modifier_input.duck = duck;
        return modifier_estimator.update(2.0, modifier_input);
    };
    const auto walk_hold = run_modifier(true, false, false);
    expect(close(walk_hold.horizontal_speed, 111.8, 0.05) && walk_hold.walking,
           "Shift+W 静步限制为 52% 武器速度");
    const auto walk_diagonal = run_modifier(true, false, true);
    expect(close(walk_diagonal.horizontal_speed, 111.8, 0.05),
           "Shift+W+D 斜向静步仍限制在静步速度");
    const auto duck_hold = run_modifier(false, true, false);
    expect(close(duck_hold.horizontal_speed, 73.1, 0.05) && duck_hold.ducking,
           "Ctrl+W 蹲下限制为 34% 武器速度");
    const auto duck_walk_hold = run_modifier(true, true, false);
    expect(close(duck_walk_hold.horizontal_speed, 73.1, 0.05) &&
               duck_walk_hold.walking && duck_walk_hold.ducking,
           "Shift+Ctrl+W 以蹲下速度为准，不叠加静步减速");
    const auto duck_diagonal = run_modifier(false, true, true);
    expect(close(duck_diagonal.horizontal_speed, 73.1, 0.05),
           "Ctrl+W+D 斜向蹲行保持蹲下速度");
    const auto duck_walk_diagonal = run_modifier(true, true, true);
    expect(close(duck_walk_diagonal.horizontal_speed, 73.1, 0.05),
           "Shift+Ctrl+W+D 组合保持蹲下速度");

    const auto first_step_speed = [](bool walk, bool duck) {
        movement::InputMotionEstimator mode_estimator;
        movement::InputMotionInput mode_input;
        mode_input.valid = true;
        mode_input.max_player_speed_u_per_s = 215;
        mode_estimator.update(0.01, mode_input);
        mode_input.forward = true;
        mode_input.walk = walk;
        mode_input.duck = duck;
        return mode_estimator.update(0.01, mode_input).horizontal_speed;
    };
    expect(close(first_step_speed(false, false), 11.825, 0.01),
           "正常首步使用 5.5 服务器加速参数");
    expect(close(first_step_speed(true, false), 7.334, 0.01),
           "Shift 首步使用校准的静步加速参数");
    expect(close(first_step_speed(false, true), 4.678, 0.01) &&
               close(first_step_speed(true, true), 4.678, 0.01),
           "Ctrl 优先并使用校准的蹲下加速参数");

    movement::InputMotionEstimator clamp_estimator;
    movement::InputMotionInput clamp_input;
    clamp_input.valid = true;
    clamp_input.max_player_speed_u_per_s = 215;
    clamp_estimator.update(0.01, clamp_input);
    clamp_input.forward = true;
    clamp_estimator.update(1.0, clamp_input);
    clamp_input.duck = true;
    const auto transition_start = clamp_estimator.update(0.01, clamp_input);
    expect(transition_start.horizontal_speed > 73.1 &&
               close(transition_start.horizontal_speed, 203.82, 0.05),
           "进入 Ctrl 不会把速度瞬间钳到蹲下上限");
    const auto transition_settled = clamp_estimator.update(0.3, clamp_input);
    expect(close(transition_settled.horizontal_speed, 73.1, 0.05),
           "持续按住 Ctrl 后最终稳定在蹲下速度");

    input = {};
    input.valid = true;
    input.max_player_speed_u_per_s = 250;
    result = estimator.update(0.01, input);
    input.jump = true;
    result = estimator.update(0.01, input);
    expect(result.vertical_available && close(result.vertical_speed, 301.993),
           "跳跃上升沿产生垂直初速");
    input.jump = false;
    result = estimator.update(0.1, input);
    expect(close(result.vertical_speed, 221.993),
           "上升段按重力衰减");
    result = estimator.update(0.8, input);
    expect(close(result.vertical_speed, 0.0),
           "下降回到地面后垂直模型归零");

    input = {};
    input.valid = true;
    input.max_player_speed_u_per_s = 250;
    result = estimator.update(0.01, input);
    input.jump = true;
    estimator.update(0.01, input);
    for (int i = 0; i < 80; ++i) estimator.update(0.01, input);
    result = estimator.update(0.01, input);
    expect(close(result.vertical_speed, 0.0),
           "按住跳跃键落地后不自动重复起跳");

    HudHarness hud;
    auto frame = hud.step(hud_input(MovementHudInputSource::MONITOR,
                                    "weapon_ak47", "AK-47"), 10ms);
    expect(frame.horizontal_available && frame.vertical_available &&
               frame.accurate_threshold == 73,
           "HUD 初始同步后显示可用模型与武器阈值");
    auto w = hud_input(MovementHudInputSource::MONITOR, "weapon_ak47", "AK-47");
    w.keys[0] = true;
    for (int i = 0; i < 10; ++i) frame = hud.step(w, 10ms);
    expect(frame.horizontal_speed == 81,
           "HUD 每100ms采样一次，显示取整后的模型速度");
    for (int i = 0; i < 60; ++i) frame = hud.step(w, 10ms);
    expect(frame.horizontal_speed == 215 && frame.keys[0],
           "HUD 速度到达武器最大速度，按键保持按住");
    auto released = hud_input(MovementHudInputSource::MONITOR,
                              "weapon_ak47", "AK-47");
    frame = hud.step(released, 100ms);
    expect(frame.horizontal_speed == 125 && !frame.keys[0],
           "松键后下一次100ms显示采样反映减速");

    HudHarness tap;
    auto tap_input = hud_input(MovementHudInputSource::MONITOR,
                               "weapon_ak47", "AK-47");
    tap.step(tap_input, 10ms);
    tap_input.keys[0] = true;
    tap.step(tap_input, 10ms);
    tap.step(tap_input, 10ms);
    tap_input.keys[0] = false;
    frame = tap.step(tap_input, 10ms);
    expect(frame.keys[0], "短按在释放帧仍保持可见");
    frame = tap.step(tap_input, 50ms);
    expect(frame.keys[0], "短按脉冲在80ms窗口内保持");
    frame = tap.step(tap_input, 10ms);
    expect(!frame.keys[0], "短按脉冲在模型时间80ms后释放");

    HudHarness vertical;
    auto vertical_input = hud_input(MovementHudInputSource::MONITOR,
                                    "weapon_ak47", "AK-47");
    vertical.step(vertical_input, 10ms);
    vertical_input.keys[8] = true;
    vertical.step(vertical_input, 10ms);
    vertical_input.keys[8] = false;
    for (int i = 0; i < 9; ++i) frame = vertical.step(vertical_input, 10ms);
    expect(frame.vertical_available && frame.vertical_speed == 230,
           "HUD垂直显示按重力模型和100ms采样更新");

    HudHarness standing;
    auto shot = hud_input(MovementHudInputSource::MONITOR,
                          "weapon_ak47", "AK-47");
    standing.step(shot, 10ms);
    shot.fire_down = true;
    frame = standing.step(shot, 10ms);
    expect(frame.has_shot && frame.last_shot_available &&
               frame.last_shot_speed == 0 &&
               frame.last_shot_verdict == weapon::ShotSpeedVerdict::ACCURATE,
           "静止开火边沿显示准确的开火估计");

    HudHarness dedupe;
    dedupe.step(hud_input(MovementHudInputSource::MONITOR,
                          "weapon_ak47", "AK-47"), 10ms);
    auto fire = hud_input(MovementHudInputSource::MONITOR,
                          "weapon_ak47", "AK-47");
    fire.keys[0] = true;
    dedupe.step(fire, 1000ms);
    fire.fire_down = true;
    auto first_shot = dedupe.step(fire, 10ms);
    expect(first_shot.last_shot_speed == 215 &&
               first_shot.last_shot_verdict == weapon::ShotSpeedVerdict::MOVING,
           "移动开火边沿按下时计算水平估计和移动判定");
    fire.fire_down = false;
    fire.keys[0] = false;
    fire.shot_confirmed = true;
    auto deduped = dedupe.step(fire, 10ms);
    expect(deduped.last_shot_speed == 215,
           "同一次开火边沿后300ms内的GSI确认不覆盖已记录速度");
    fire.shot_confirmed = false;
    for (int i = 0; i < 30; ++i) dedupe.step(fire, 10ms);
    fire.shot_confirmed = true;
    auto confirmed = dedupe.step(fire, 10ms);
    expect(confirmed.last_shot_speed == 24,
           "没有新边沿且超出关联窗口时使用GSI弹药确认");

    const auto combo_frame = [](bool walk, bool duck, bool diagonal) {
        HudHarness harness;
        const auto base = hud_input(MovementHudInputSource::MONITOR,
                                    "weapon_ak47", "AK-47");
        harness.step(base, 10ms);
        auto input = base;
        input.keys[0] = true;
        input.keys[3] = diagonal;
        input.keys[6] = walk;
        input.keys[7] = duck;
        harness.step(input, 2000ms);
        input.fire_down = true;
        return harness.step(input, 10ms);
    };
    auto walk_frame = combo_frame(true, false, false);
    expect(walk_frame.horizontal_speed == 112 && walk_frame.walking &&
               !walk_frame.ducking && walk_frame.has_shot &&
               walk_frame.last_shot_speed == 112 &&
               walk_frame.last_shot_verdict == weapon::ShotSpeedVerdict::MOVING,
           "HUD 显示 Shift+W 静步速度 112，并给出移动开火判定");
    auto duck_frame = combo_frame(false, true, false);
    expect(duck_frame.horizontal_speed == 73 && duck_frame.ducking &&
               duck_frame.has_shot && duck_frame.last_shot_speed == 73 &&
               duck_frame.last_shot_verdict == weapon::ShotSpeedVerdict::MOVING,
           "HUD 显示 Ctrl+W 蹲下速度 73，未取整速度仍高于阈值 73");
    auto duck_walk_frame = combo_frame(true, true, false);
    expect(duck_walk_frame.horizontal_speed == 73 &&
               duck_walk_frame.walking && duck_walk_frame.ducking &&
               duck_walk_frame.last_shot_speed == 73,
           "HUD 对 Shift+Ctrl+W 显示蹲下速度 73，而不是叠加减速");
    auto walk_diagonal_frame = combo_frame(true, false, true);
    expect(walk_diagonal_frame.horizontal_speed == 112 &&
               walk_diagonal_frame.walking &&
               walk_diagonal_frame.last_shot_speed == 112,
           "HUD 显示 Shift+W+D 斜向静步速度 112");
    auto duck_diagonal_frame = combo_frame(false, true, true);
    expect(duck_diagonal_frame.horizontal_speed == 73 &&
               duck_diagonal_frame.ducking &&
               duck_diagonal_frame.last_shot_speed == 73,
           "HUD 显示 Ctrl+W+D 斜向蹲行速度 73");

    HudHarness fallback;
    frame = fallback.step(hud_input(MovementHudInputSource::MONITOR,
                                    "weapon_ak47", "AK-47"), 10ms);
    auto confirm_only = hud_input(MovementHudInputSource::MONITOR,
                                  "weapon_ak47", "AK-47");
    confirm_only.shot_confirmed = true;
    frame = fallback.step(confirm_only, 10ms);
    expect(frame.has_shot && frame.last_shot_available &&
               frame.last_shot_speed == 0,
           "无物理开火边沿时GSI弹药减少可确认开火");

    HudHarness knife;
    frame = knife.step(hud_input(MovementHudInputSource::MONITOR,
                                 "weapon_knife", "非枪械"), 10ms);
    auto knife_fire = hud_input(MovementHudInputSource::MONITOR,
                                "weapon_knife", "非枪械");
    knife_fire.fire_down = true;
    frame = knife.step(knife_fire, 10ms);
    expect(frame.horizontal_available && frame.accurate_threshold == 0 &&
               !frame.has_shot,
           "非枪械只提供移动参考，不产生开火判定");
    auto unknown = hud.step(hud_input(MovementHudInputSource::MONITOR,
                                      "", ""), 10ms);
    expect(!unknown.horizontal_available && unknown.vertical_available,
           "未知物品不能换算水平速度，但垂直估计仍独立可用");
    auto unavailable = hud.step(hud_input(MovementHudInputSource::NONE,
                                          "weapon_ak47", "AK-47"), 10ms);
    expect(!unavailable.horizontal_available && !unavailable.vertical_available,
           "输入不可用时清空速度显示");

    if (failures) {
        std::cerr << failures << " 项失败\n";
        return 1;
    }
    std::cout << "movement HUD model tests passed\n";
    return 0;
}
