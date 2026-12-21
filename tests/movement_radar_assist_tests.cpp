#include "config/config.h"
#include "config/hotkey_config_internal.h"
#include "movement/radar_assist.h"
#include "radar/movement_anchors.h"
#include "radar/radar.h"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>
#include <thread>

namespace {

int g_failures = 0;

void expect(bool cond, const std::string& msg) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

class FakeMouseDevice final : public IMouseController {
public:
    double sim_x = 0.0;
    double sim_y = 0.0;
    double sim_yaw_game = 0.0;
    double deg_per_count = 1.4 * 0.022;
    bool freeze_pos = false;
    bool step_on_set_wasd = true;

    int total_move_dx = 0;
    int total_move_dy = 0;
    int cleanup_calls = 0;
    int space_downs = 0;
    std::uint8_t current_wasd = 0;
    bool current_shift = false;
    bool current_space = false;
    bool digit_down = false;
    int digit_downs = 0, digit_ups = 0;
    bool digit_supported = true, fail_down = false, fail_up = false, fail_cleanup = false;
    bool prior_motion = false;
    std::function<void(InputSnapshot&)> physical_input;

    bool supports_digit3_key() const noexcept override { return digit_supported; }
    KeyboardReceipt set_digit3_key(bool down) noexcept override {
        digit_down = down;
        if (down) ++digit_downs;
        else ++digit_ups;
        if (current_wasd || current_shift || current_space || total_move_dx || space_downs) prior_motion = true;
        return {(down ? fail_down : fail_up) ? KeyboardDisposition::APPLICATION_UNKNOWN
                                             : KeyboardDisposition::ACKNOWLEDGED, true};
    }

    bool open() noexcept override { return true; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    bool output_owner_exclusive() const noexcept override { return true; }
    bool supports_wasd_keyboard() const noexcept override { return true; }
    bool supports_left_ctrl_key() const noexcept override { return true; }
    bool supports_left_shift_key() const noexcept override { return true; }
    bool supports_left_button() const noexcept override { return true; }

    bool poll_input(InputSnapshot& snap) noexcept override {
        snap = {};
        snap.status = InputMonitorStatus::READY;
        snap.state_valid = true;
        snap.sequence = 1;
        if (physical_input) physical_input(snap);
        return true;
    }

    MouseMoveReceipt move(const MouseMoveCommand& cmd) noexcept override {
        total_move_dx += cmd.dx_counts;
        total_move_dy += cmd.dy_counts;
        // CS2 正 dx 右转，game yaw 减小。
        sim_yaw_game -= cmd.dx_counts * deg_per_count;
        sim_yaw_game = std::fmod(sim_yaw_game + 180.0, 360.0);
        if (sim_yaw_game < 0) sim_yaw_game += 360.0;
        sim_yaw_game -= 180.0;
        MouseMoveReceipt r;
        r.succeeded = true;
        r.protocol_ack_received = true;
        return r;
    }

    KeyboardReceipt set_wasd_keyboard(std::uint8_t mask) noexcept override {
        current_wasd = mask;
        if (!freeze_pos && step_on_set_wasd && mask != 0) {
            const double rad = sim_yaw_game / radar::kDegreesPerRadian;
            const double fx = std::cos(rad), fy = std::sin(rad);
            const double lx = -std::sin(rad), ly = std::cos(rad);
            double vx = 0, vy = 0;
            if (mask & 1) { vx += fx; vy += fy; }
            if (mask & 4) { vx -= fx; vy -= fy; }
            if (mask & 2) { vx += lx; vy += ly; }
            if (mask & 8) { vx -= lx; vy -= ly; }
            const double n = std::hypot(vx, vy);
            if (n > 1e-6) {
                const double step = current_shift ? 3.0 : 12.0;
                sim_x += (vx / n) * step;
                sim_y += (vy / n) * step;
            }
        }
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }

    KeyboardReceipt set_left_shift_key(bool down) noexcept override {
        current_shift = down;
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }

    KeyboardReceipt set_space_key(bool down) noexcept override {
        current_space = down;
        if (down) ++space_downs;
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }

    KeyboardReceipt set_left_ctrl_key(bool) noexcept override {
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }

    KeyboardReceipt set_wasd_mask(std::uint8_t, bool) noexcept override {
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }

    KeyboardReceipt cleanup_wasd_keyboard() noexcept override {
        current_wasd = 0;
        current_shift = false;
        current_space = false;
        ++cleanup_calls;
        if (fail_cleanup) return {KeyboardDisposition::APPLICATION_UNKNOWN};
        digit_down = false;
        KeyboardReceipt r;
        r.disposition = KeyboardDisposition::ACKNOWLEDGED;
        r.datagram_sent = true;
        return r;
    }
};

void test_anchors_loading_and_selection() {
    const auto dir = std::filesystem::temp_directory_path() / "xen_movement_anchors_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "movement-anchors.json", std::ios::binary);
        f << R"({
            "schema_version": 1,
            "anchors": [
                {
                    "id": "MH-MIRAGE-01-FAR",
                    "group": "MH-MIRAGE-01",
                    "name": "Mirage 01 原起点",
                    "map": "mirage",
                    "plan_file": "mh-mirage-01-v7.json",
                    "x": -687.1, "y": -2344.5, "z": -112.9, "yaw": 21.98,
                    "recommend_radius_u": 220.0, "walk_radius_u": 160.0
                },
                {
                    "id": "MH-MIRAGE-01-NEAR",
                    "group": "MH-MIRAGE-01",
                    "name": "Mirage 01 近起点",
                    "map": "de_mirage",
                    "plan_file": "mh-mirage-01-near.json",
                    "x": -524.8, "y": -2280.9, "z": -111.1, "yaw": 16.2,
                    "recommend_radius_u": 220.0, "walk_radius_u": 160.0
                },
                {
                    "id": "BAD-TRAVERSAL",
                    "map": "de_mirage",
                    "plan_file": "../escape.json",
                    "x": 0, "y": 0, "yaw": 0
                }
            ]
        })";
    }
    std::vector<radar::MovementAnchor> anchors;
    std::string err;
    expect(radar::load_movement_anchors(dir, anchors, err), "load_movement_anchors 应成功: " + err);
    expect(anchors.size() == 2, "非法路径穿越锚点必须被过滤，实际数量=" + std::to_string(anchors.size()));

    // 走过原起点靠近近起点时，自动选中近起点，不退回原起点。
    const auto m_near = radar::select_movement_anchor(anchors, "de_mirage", -550.0, -2290.0);
    expect(m_near.has_value() && m_near->anchor.id == "MH-MIRAGE-01-NEAR",
           "超过原起点后应自动命中近起点锚点");
    const auto m_far = radar::select_movement_anchor(anchors, "de_mirage", -695.0, -2340.0);
    expect(m_far.has_value() && m_far->anchor.id == "MH-MIRAGE-01-FAR",
           "在原起点附近应命中原起点锚点");
    const auto m_wrong = radar::select_movement_anchor(anchors, "de_nuke", -525.0, -2281.0);
    expect(!m_wrong.has_value(), "不同地图不应匹配锚点");

    // 验证 de_ancient_night 与 workshop 前缀命中 de_ancient 身法锚点（MH-ANCIENT-06）
    radar::MovementAnchor ancient06;
    ancient06.id = "MH-ANCIENT-06";
    ancient06.group = "MH-ANCIENT-06";
    ancient06.name = "VIP上跳台";
    ancient06.map = "de_ancient";
    ancient06.plan_file = "mh-ancient-06.json";
    ancient06.x = -471.3;
    ancient06.y = -445.1;
    ancient06.yaw = 0.0;
    ancient06.recommend_radius_u = 220.0;
    ancient06.valid = true;
    anchors.push_back(ancient06);
    const auto m_night = radar::select_movement_anchor(anchors, "de_ancient_night", -470.0, -445.0);
    expect(m_night.has_value() && m_night->anchor.id == "MH-ANCIENT-06",
           "de_ancient_night 必须命中 MH-ANCIENT-06 (de_ancient) 锚点");
    const auto m_workshop_night = radar::select_movement_anchors(
        anchors, "workshop/3070244462/de_ancient_night", -470.0, -445.0);
    expect(m_workshop_night.size() == 1 && m_workshop_night.front().anchor.id == "MH-ANCIENT-06",
           "workshop 前缀的 de_ancient_night 必须命中 MH-ANCIENT-06 候选");
    std::filesystem::remove_all(dir);
}

void test_walk_command_and_knife_check() {
    using namespace movement::radar_assist;
    expect(is_knife_weapon_name("weapon_knife"), "weapon_knife 应识别为刀");
    expect(is_knife_weapon_name("weapon_knife_karambit"), "weapon_knife_karambit 应识别为刀");
    expect(is_knife_weapon_name("weapon_bayonet"), "weapon_bayonet 应识别为刀");
    expect(!is_knife_weapon_name("weapon_ak47"), "步枪不应识别为刀");
    expect(!is_knife_weapon_name("weapon_smokegrenade"), "烟雾弹不应识别为刀");

    // 真实 GSI 中刀的 status=NON_FIREARM 且 valid=false，必须按新鲜身份+ACTIVE 正确识别。
    weapon::WeaponSnapshot knife_snap;
    knife_snap.valid = false;
    knife_snap.identity_match = true;
    knife_snap.player_playing = true;
    knife_snap.status = weapon::Status::NON_FIREARM;
    knife_snap.state = weapon::WeaponState::ACTIVE;
    knife_snap.raw_name = "weapon_knife_t";
    const auto now = std::chrono::steady_clock::now();
    knife_snap.player_health = 100;
    knife_snap.valid_until = now + std::chrono::seconds(2);
    expect(is_holding_knife_snapshot(knife_snap, now), "NON_FIREARM 且 valid=false 的新鲜持刀快照必须识别为持刀");
    knife_snap.player_health = 0;
    expect(!is_holding_knife_snapshot(knife_snap, now), "生命归零时必须拒绝持刀就绪");
    knife_snap.player_health = 100;
    knife_snap.valid_until = now - std::chrono::milliseconds(10);
    expect(!is_holding_knife_snapshot(knife_snap, now), "过期持刀快照必须拒绝");

    // ① 掉血即停判断
    expect(!is_health_dropped(100, 100), "血量未变不应判掉血");
    expect(is_health_dropped(100, 74), "血量下降必须判掉血即停");
    expect(is_health_dropped(100, 0), "血量归零必须判掉血即停");
    expect(is_health_dropped(std::nullopt, 0), "无初始血量但当前归零也应判停止");
    expect(!is_health_dropped(std::nullopt, 100), "缺失初始血量且满血不应误触发");

    // ② 物理左/右键或 WASD 主动让权判断
    InputSnapshot phys;
    phys.state_valid = true;
    expect(!has_manual_override_input(phys), "无物理按键不应触发让权");
    phys.virtual_keys[0x12] = true; // Alt 触发键本身不计为手动冲突
    expect(!has_manual_override_input(phys), "按下 Alt 触发键本身不应误判为让权冲突");
    phys.virtual_keys[0x01] = true;
    expect(has_manual_override_input(phys), "按下物理左键必须触发主动让权");
    phys.virtual_keys[0x01] = false;
    phys.virtual_keys[0x02] = true;
    expect(has_manual_override_input(phys), "按下物理右键必须触发主动让权");
    phys.virtual_keys[0x02] = false;
    phys.virtual_keys['W'] = true;
    expect(has_manual_override_input(phys), "按下物理 W 必须触发主动让权");
    phys.virtual_keys['W'] = false;
    phys.virtual_keys['D'] = true;
    expect(has_manual_override_input(phys), "按下物理 D 必须触发主动让权");
    phys.state_valid = false;
    expect(!has_manual_override_input(phys), "监听快照无效时不能误判物理让权");

    // Pure-Pursuit 行进间瞄准几何校验
    {
        // 在起跳线上后方 100u、零横向偏 -> 目标角应等于门控角 16.2°
        const double rad = 16.2 / radar::kDegreesPerRadian;
        const auto on_rail = compute_pure_pursuit(
            -423.0 - 100.0 * std::cos(rad), -2251.3 - 100.0 * std::sin(rad),
            -423.0, -2251.3, 16.2);
        expect(std::abs(on_rail.s_remaining_u - 100.0) < 0.1 &&
               std::abs(on_rail.lateral_err_u) < 0.1 &&
               std::abs(on_rail.target_yaw_deg - 16.2) < 0.1,
               "在起跳线上时 Pure-Pursuit 目标角必须精确等于起跳朝向");
        // 在起跳线左侧 +20u、后方 80u -> 目标角应向右偏（小于 16.2°）以丝滑切回线内
        const auto left_off = compute_pure_pursuit(
            -423.0 - 80.0 * std::cos(rad) - 20.0 * std::sin(rad),
            -2251.3 - 80.0 * std::sin(rad) + 20.0 * std::cos(rad),
            -423.0, -2251.3, 16.2);
        expect(left_off.lateral_err_u > 19.0 && left_off.target_yaw_deg < 16.2,
               "在起跳线左侧时 Pure-Pursuit 应向右柔和转向切入起跳线");
    }

    // 反向键急停映射验证
    expect(opposite_wasd_mask(1) == 4 && opposite_wasd_mask(4) == 1, "W↔S 反方向刹车键必须正确");
    expect(opposite_wasd_mask(3) == 12 && opposite_wasd_mask(12) == 3, "W+A↔S+D 斜向反推必须正确");

    // 玩家在 (0,0) 朝 +x (yaw=0)，目标在 (50,0) -> 纯 W 跑步（远场 >45u）
    const auto fwd = compute_walk_command(0, 0, 0, 50, 0, 3.0);
    expect(!fwd.settled && fwd.w && !fwd.a && !fwd.s && !fwd.d && !fwd.shift && fwd.pulse_ms == 150,
           "正前方远场应跑步按 W");
    // 目标在左前方 (12, 12)=16.97u -> 近中场 Shift 斜走 W+A
    const auto diag = compute_walk_command(0, 0, 0, 12, 12, 3.0);
    expect(!diag.settled && diag.w && diag.a && !diag.s && !diag.d && diag.shift && diag.pulse_ms == 100,
           "左前方中近场应 Shift 斜走 W+A");
    // 距离 2.5u <= 3.0u -> settled
    const auto done = compute_walk_command(0, 0, 0, 2.5, 0, 3.0);
    expect(done.settled && !done.w && !done.a && !done.s && !done.d, "进入容差应判 settled");
}

void test_full_cycle_walk_yaw_and_run_plan() {
    using namespace movement::radar_assist;
    FakeMouseDevice dev;
    dev.sim_x = -560.0;
    dev.sim_y = -2310.0;
    dev.sim_yaw_game = 110.0; // 距目标 16.2° 偏 93.8°

    radar::MovementAnchor anchor;
    anchor.id = "MH-MIRAGE-01-NEAR";
    anchor.map = "de_mirage";
    anchor.x = -524.8;
    anchor.y = -2280.9;
    anchor.yaw = 16.2;
    anchor.pos_tolerance_u = 3.5;
    anchor.yaw_tolerance_deg = 1.0;
    anchor.walk_radius_u = 160.0;

    movement::timeline::Plan plan;
    plan.name = "stub";
    plan.map = "de_mirage";
    movement::timeline::Action a1;
    a1.kind = movement::timeline::ActionKind::KEY;
    a1.key = movement::timeline::Key::W;
    a1.start_ms = 0;
    a1.duration_ms = 40;
    movement::timeline::Action a2;
    a2.kind = movement::timeline::ActionKind::KEY;
    a2.key = movement::timeline::Key::SPACE;
    a2.start_ms = 10;
    a2.duration_ms = 20;
    plan.actions = {a1, a2};

    movement::Config mcfg;
    mcfg.sensitivity = 1.4;
    mcfg.yaw_degrees_per_count = 0.022;

    CycleConfig ccfg;
    ccfg.continuous_glide = true;
    ccfg.brake_pulse_ms = 10;
    ccfg.settle_wait_ms = 5;
    ccfg.yaw_wait_after_move_ms = 2;
    ccfg.chunk_interval_ms = 0;

    std::atomic<int> radar_reads{0};
    CycleCallbacks cb;
    cb.active = []() { return true; };
    cb.latest_position = [&]() {
        // 连续滑行中按持续按住的 WASD 积分位移，并在第 3 帧注入单帧无效雷达帧测试瞬断容错。
        const int n = radar_reads.fetch_add(1);
        if (dev.current_wasd != 0 && !dev.freeze_pos) {
            const double rad = dev.sim_yaw_game / radar::kDegreesPerRadian;
            const double fx = std::cos(rad), fy = std::sin(rad);
            const double lx = -std::sin(rad), ly = std::cos(rad);
            double vx = 0, vy = 0;
            if (dev.current_wasd & 1) { vx += fx; vy += fy; }
            if (dev.current_wasd & 4) { vx -= fx; vy -= fy; }
            if (dev.current_wasd & 2) { vx += lx; vy += ly; }
            if (dev.current_wasd & 8) { vx -= lx; vy -= ly; }
            const double norm = std::hypot(vx, vy);
            if (norm > 1e-6) {
                const double step = dev.current_shift ? 4.0 : 8.0;
                dev.sim_x += (vx / norm) * step;
                dev.sim_y += (vy / norm) * step;
            }
        }
        radar::Position p;
        if (n == 3) {
            p.valid = false;
            p.refined = false;
            return std::optional<radar::Position>(p);
        }
        p.valid = true;
        p.refined = true;
        p.map = "de_mirage";
        p.world_x = dev.sim_x;
        p.world_y = dev.sim_y;
        p.yaw_game_deg = dev.sim_yaw_game;
        p.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
        p.age_ms = 10;
        p.frame_seq = static_cast<std::uint64_t>(n + 1);
        return std::optional<radar::Position>(p);
    };
    cb.request_yaw = [&](std::chrono::milliseconds) {
        radar::YawReading r;
        r.yaw_game_deg = dev.sim_yaw_game;
        r.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
        r.map = "de_mirage";
        return std::optional<radar::YawReading>(r);
    };

    const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
    expect(res.completed && res.final_state == State::COMPLETED, "完整闭环应成功: " + res.message);
    expect(res.cleanup_known, "清理必须确认");
    expect(res.walk_steps > 0 && res.yaw_steps > 0, "必须经历走位与水平视角对齐");
    expect(dev.total_move_dy == 0, "水平视角对齐绝不能输出垂直 pitch dy");
    expect(dev.space_downs >= 1, "到位对齐后必须执行 timeline::run_plan");
    expect(std::abs(dev.sim_yaw_game - anchor.yaw) <= anchor.yaw_tolerance_deg + 0.1,
           "对齐后水平 yaw 应落在容差内");
    expect(dev.current_wasd == 0 && !dev.current_shift && !dev.current_space, "结束后所有按键必须释放");
}

void test_stuck_guard_and_release_cancel() {
    using namespace movement::radar_assist;
    // 1. 障碍物卡住检测
    {
        FakeMouseDevice dev;
        dev.sim_x = -560.0;
        dev.sim_y = -2310.0;
        dev.sim_yaw_game = 16.0;
        dev.freeze_pos = true; // 模拟顶墙完全不动

        radar::MovementAnchor anchor;
        anchor.id = "MH-MIRAGE-01-NEAR";
        anchor.x = -524.8;
        anchor.y = -2280.9;
        anchor.yaw = 16.2;
        anchor.pos_tolerance_u = 3.5;
        anchor.walk_radius_u = 160.0;

        movement::timeline::Plan plan;
        plan.name = "stub";
        plan.actions = {movement::timeline::Action{}};
        movement::Config mcfg;
        CycleConfig ccfg;
        ccfg.continuous_glide = true;
        ccfg.glide_stuck_ms = 120;
        ccfg.glide_max_ms = 400;
        ccfg.stuck_step_limit = 3;
        ccfg.settle_wait_ms = 5;

        CycleCallbacks cb;
        cb.active = []() { return true; };
        cb.latest_position = [&]() {
            radar::Position p;
            p.valid = true; p.refined = true; p.world_x = dev.sim_x; p.world_y = dev.sim_y;
            p.yaw_game_deg = dev.sim_yaw_game; p.age_ms = 10;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) { return std::nullopt; };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        expect(res.stuck && res.final_state == State::STUCK && res.cleanup_known,
               "顶墙无进展必须触发 STUCK 保护并确认释放");
        expect(dev.space_downs == 0, "卡住中止不得继续执行身法");
        expect(dev.current_wasd == 0 && !dev.current_shift, "卡住中止必须释放全部按键");
    }

    // 2. 松键即停
    {
        FakeMouseDevice dev;
        dev.sim_x = -560.0;
        dev.sim_y = -2310.0;
        dev.sim_yaw_game = 16.0;
        std::atomic<int> polls{0};

        radar::MovementAnchor anchor;
        anchor.id = "MH-MIRAGE-01-NEAR";
        anchor.x = -524.8;
        anchor.y = -2280.9;
        anchor.yaw = 16.2;
        anchor.pos_tolerance_u = 3.5;
        anchor.walk_radius_u = 160.0;

        movement::timeline::Plan plan;
        plan.name = "stub";
        plan.actions = {movement::timeline::Action{}};
        movement::Config mcfg;
        CycleConfig ccfg;
        CycleCallbacks cb;
        cb.active = [&]() { return polls.fetch_add(1) < 3; };
        cb.cancel_reason = []() { return std::string("受击掉血，已自动中止并交还控制权"); };
        cb.latest_position = [&]() {
            radar::Position p;
            p.valid = true; p.refined = true; p.world_x = dev.sim_x; p.world_y = dev.sim_y;
            p.yaw_game_deg = dev.sim_yaw_game; p.age_ms = 10;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) { return std::nullopt; };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        expect(res.canceled && res.cleanup_known && dev.space_downs == 0,
               "受击/取消必须立即中止并释放全部按键");
        expect(res.message.find("受击掉血") != std::string::npos,
               "自定义中止原因必须透传给 HUD 与结果消息");
    }
}

void test_hotkey_config_validation() {
    AppConfig cfg;
    cfg.keyboard.aim_hold_virtual_keys = {0x02, 0x05};
    cfg.trigger.enabled = true;
    cfg.trigger.hold_virtual_key = 0x05;
    cfg.auto_stop.enabled = true;
    cfg.auto_stop.activation_virtual_key = 0x05;
    cfg.keyboard.movement_assist_enabled = true;
    cfg.keyboard.movement_assist_virtual_keys = {0x45}; // 'E'
    expect(valid_keyboard_config(cfg.keyboard) && !config::detail::hotkey_config_conflicts(cfg),
           "默认键盘 E 绑定不得与自瞄/扳机/急停/道具热键冲突");

    cfg.keyboard.movement_assist_virtual_keys = {0x05}; // 与侧键 1 自瞄/扳机冲突
    expect(!valid_keyboard_config(cfg.keyboard) || config::detail::hotkey_config_conflicts(cfg),
           "与侧键 1 扳机/自瞄冲突的身法键必须被拒绝");

    cfg.keyboard.movement_assist_virtual_keys = {0x02}; // 与 aim_hold 冲突
    expect(!valid_keyboard_config(cfg.keyboard) || config::detail::hotkey_config_conflicts(cfg),
           "与 aim_hold 冲突的身法键必须被拒绝");
}

void test_flying_start_cycle_and_anchor_fields() {
    using namespace movement::radar_assist;

    // 1. 验证 flying 锚点新字段解析与 enabled=false 过滤
    {
        const auto dir = std::filesystem::temp_directory_path() / "xen_movement_flying_anchor_test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        {
            std::ofstream f(dir / "movement-anchors.json", std::ios::binary);
            f << R"({
                "schema_version": 1,
                "anchors": [
                    {
                        "id": "DISABLED-ANCHOR",
                        "map": "de_mirage",
                        "enabled": false,
                        "plan_file": "mh-mirage-01-v7.json",
                        "x": -687.1, "y": -2344.5, "yaw": 21.98
                    },
                    {
                        "id": "MH-MIRAGE-01-FLY",
                        "map": "de_mirage",
                        "entry_mode": "flying",
                        "plan_file": "mh-mirage-01-fly.json",
                        "x": -524.8, "y": -2280.9, "yaw": 16.2,
                        "gate_x": -425.0, "gate_y": -2251.9,
                        "lead_ms": 26.0, "min_runway_u": 85.0,
                        "recommend_radius_u": 280.0, "walk_radius_u": 230.0
                    }
                ]
            })";
        }
        std::vector<radar::MovementAnchor> anchors;
        std::string err;
        expect(radar::load_movement_anchors(dir, anchors, err), "加载 flying 锚点应成功: " + err);
        expect(anchors.size() == 1 && anchors[0].id == "MH-MIRAGE-01-FLY",
               "enabled=false 的锚点必须被跳过");
        if (!anchors.empty()) {
            expect(anchors[0].entry_mode == "flying" &&
                   std::abs(anchors[0].gate_x - (-425.0)) < 0.01 &&
                   std::abs(anchors[0].gate_y - (-2251.9)) < 0.01 &&
                   std::abs(anchors[0].lead_ms - 26.0) < 0.01 &&
                   std::abs(anchors[0].min_runway_u - 85.0) < 0.01,
                   "flying 锚点门控参数必须准确解析");
        }
        std::filesystem::remove_all(dir);
    }

    // 2. 端到端行进间起跳闭环仿真（水平预转 + 连续 W/W+D 合流 + 不停顿过门触发 plan）
    for (const bool cancel_at_handoff : {false, true}) {
        FakeMouseDevice dev;
        dev.step_on_set_wasd = false;
        dev.sim_x = -565.0;
        dev.sim_y = -2260.0;
        dev.sim_yaw_game = -110.0;

        radar::MovementAnchor anchor;
        anchor.id = "MH-MIRAGE-01-NEAR";
        anchor.map = "de_mirage";
        anchor.entry_mode = "flying";
        anchor.x = -524.8;
        anchor.y = -2280.9;
        anchor.yaw = 16.2;
        anchor.gate_x = -423.1;
        anchor.gate_y = -2251.3;
        anchor.lead_ms = 0.0;
        anchor.min_runway_u = 85.0;
        anchor.walk_radius_u = 230.0;

        movement::timeline::Plan plan;
        plan.name = "fly-stub";
        plan.map = "de_mirage";
        movement::timeline::Action a1;
        a1.kind = movement::timeline::ActionKind::KEY;
        a1.key = movement::timeline::Key::W;
        a1.start_ms = 0;
        a1.duration_ms = 40;
        movement::timeline::Action a2;
        a2.kind = movement::timeline::ActionKind::KEY;
        a2.key = movement::timeline::Key::SPACE;
        a2.start_ms = 10;
        a2.duration_ms = 20;
        plan.actions = {a1, a2};

        movement::Config mcfg;
        mcfg.sensitivity = 1.4;
        mcfg.yaw_degrees_per_count = 0.022;

        CycleConfig ccfg;
        ccfg.chunk_interval_ms = 0;

        std::atomic<std::uint64_t> seq{0};
        auto last_sim = std::chrono::steady_clock::now();
        double vx_sim = 0.0, vy_sim = 0.0;
        CycleCallbacks cb;
        bool active = true, carried_w = false;
        cb.active = [&] { return active; };
        cb.on_state = [&](State state, const std::string&, double, double) {
            if (cancel_at_handoff && state == State::RUNNING) {
                carried_w = dev.current_wasd == 1;
                active = false;
            }
        };
        cb.latest_position = [&]() {
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::clamp(std::chrono::duration<double>(now - last_sim).count(), 0.0, 0.05);
            last_sim = now;
            if (!dev.freeze_pos && dt > 0.0) {
                const double rad = dev.sim_yaw_game / radar::kDegreesPerRadian;
                const double fx = std::cos(rad), fy = std::sin(rad);
                const double lx = -std::sin(rad), ly = std::cos(rad);
                double wx = 0.0, wy = 0.0;
                if (dev.current_wasd & 1) { wx += fx; wy += fy; }
                if (dev.current_wasd & 4) { wx -= fx; wy -= fy; }
                if (dev.current_wasd & 2) { wx += lx; wy += ly; }
                if (dev.current_wasd & 8) { wx -= lx; wy -= ly; }
                const double n = std::hypot(wx, wy);
                const double tx = (n > 1e-6) ? (wx / n) * 250.0 : 0.0;
                const double ty = (n > 1e-6) ? (wy / n) * 250.0 : 0.0;
                vx_sim += (tx - vx_sim) * (1.0 - std::exp(-dt / 0.14));
                vy_sim += (ty - vy_sim) * (1.0 - std::exp(-dt / 0.14));
                dev.sim_x += vx_sim * dt;
                dev.sim_y += vy_sim * dt;
            }
            radar::Position p;
            p.valid = true;
            p.refined = true;
            p.map = "de_mirage";
            p.world_x = dev.sim_x;
            p.world_y = dev.sim_y;
            p.yaw_game_deg = dev.sim_yaw_game;
            p.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
            p.age_ms = 10;
            p.frame_seq = seq.fetch_add(1) + 1;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) {
            radar::YawReading r;
            r.yaw_game_deg = dev.sim_yaw_game;
            r.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
            r.map = "de_mirage";
            return std::optional<radar::YawReading>(r);
        };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        if (cancel_at_handoff) {
            expect(carried_w && res.canceled && res.cleanup_known && dev.current_wasd == 0 &&
                   dev.space_downs == 0, "行进间起跳交接时取消必须释放助跑 W，不能跳跃或误报已释放");
            continue;
        }
        expect(res.completed && res.final_state == State::COMPLETED,
               "行进间起跳完整闭环应成功: " + res.message);
        expect(res.cleanup_known, "行进间起跳后清理必须确认");
        expect(dev.total_move_dy == 0, "行进间起跳绝不能输出垂直 pitch dy");
        expect(dev.space_downs >= 1, "过门控点后必须无缝触发 timeline::run_plan");
        expect(std::abs(dev.sim_yaw_game - anchor.yaw) <= 1.2,
               "过门瞬间水平朝向应稳定对齐起跳角");
        expect(dev.current_wasd == 0 && !dev.current_space, "结束后所有按键必须释放");
    }

    // 3. 行进间起跳顶墙卡死保护
    {
        FakeMouseDevice dev;
        dev.step_on_set_wasd = false;
        dev.sim_x = -565.0;
        dev.sim_y = -2260.0;
        dev.sim_yaw_game = 16.2;
        dev.freeze_pos = true;

        radar::MovementAnchor anchor;
        anchor.id = "MH-MIRAGE-01-NEAR";
        anchor.entry_mode = "flying";
        anchor.x = -524.8;
        anchor.y = -2280.9;
        anchor.yaw = 16.2;
        anchor.gate_x = -425.0;
        anchor.gate_y = -2251.9;
        anchor.min_runway_u = 85.0;
        anchor.walk_radius_u = 230.0;

        movement::timeline::Plan plan;
        plan.name = "fly-stub";
        plan.actions = {movement::timeline::Action{}};
        movement::Config mcfg;
        CycleConfig ccfg;
        ccfg.chunk_interval_ms = 0;

        std::atomic<std::uint64_t> seq{0};
        CycleCallbacks cb;
        cb.active = []() { return true; };
        cb.latest_position = [&]() {
            radar::Position p;
            p.valid = true; p.refined = true; p.world_x = dev.sim_x; p.world_y = dev.sim_y;
            p.yaw_game_deg = dev.sim_yaw_game; p.age_ms = 10;
            p.frame_seq = seq.fetch_add(1) + 1;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) { return std::nullopt; };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        expect(res.stuck && res.final_state == State::STUCK && res.cleanup_known,
               "行进间助跑顶墙必须触发 STUCK 保护并释放按键");
        expect(dev.space_downs == 0, "卡死中止不得触发起跳");
        expect(dev.current_wasd == 0, "卡死中止后必须释放全部 WASD");
    }

    // 4. 严格精度锚点（pos_tol=1.2, yaw_tol=0.30, min_runway=65）应按锚点容差主动消除 2.6u 横偏与 0.40° 朝向差
    {
        FakeMouseDevice dev;
        dev.step_on_set_wasd = false;
        // 沿 yaw=90° (+y 方向) 助跑，gate=(0, 0)，起点在 (2.6, -80.0)：lat_err = -2.6u（右侧 2.6u）
        dev.sim_x = 2.6;
        dev.sim_y = -80.0;
        dev.sim_yaw_game = 90.40; // 偏差 -0.40°，大于 0.30° 容差

        radar::MovementAnchor anchor;
        anchor.id = "MH-STRICT-FLY";
        anchor.map = "de_mirage";
        anchor.entry_mode = "flying";
        anchor.x = 0.0;
        anchor.y = -80.0;
        anchor.yaw = 90.0;
        anchor.gate_x = 0.0;
        anchor.gate_y = 0.0;
        anchor.lead_ms = 0.0;
        anchor.min_runway_u = 65.0;
        anchor.pos_tolerance_u = 1.2;
        anchor.yaw_tolerance_deg = 0.30;
        anchor.walk_radius_u = 200.0;

        movement::timeline::Plan plan;
        plan.name = "strict-fly-stub";
        plan.map = "de_mirage";
        movement::timeline::Action a1;
        a1.kind = movement::timeline::ActionKind::KEY;
        a1.key = movement::timeline::Key::W;
        a1.start_ms = 0; a1.duration_ms = 40;
        movement::timeline::Action a2;
        a2.kind = movement::timeline::ActionKind::KEY;
        a2.key = movement::timeline::Key::SPACE;
        a2.start_ms = 10; a2.duration_ms = 20;
        plan.actions = {a1, a2};

        movement::Config mcfg;
        mcfg.sensitivity = 1.4;
        mcfg.yaw_degrees_per_count = 0.022;
        CycleConfig ccfg;
        ccfg.chunk_interval_ms = 0;

        std::atomic<std::uint64_t> seq{0};
        auto last_sim = std::chrono::steady_clock::now();
        double vx_sim = 0.0, vy_sim = 0.0;
        CycleCallbacks cb;
        cb.active = []() { return true; };
        cb.latest_position = [&]() {
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::clamp(std::chrono::duration<double>(now - last_sim).count(), 0.0, 0.05);
            last_sim = now;
            if (dt > 0.0) {
                const double rad = dev.sim_yaw_game / radar::kDegreesPerRadian;
                const double fx = std::cos(rad), fy = std::sin(rad);
                const double lx = -std::sin(rad), ly = std::cos(rad);
                double wx = 0.0, wy = 0.0;
                if (dev.current_wasd & 1) { wx += fx; wy += fy; }
                if (dev.current_wasd & 4) { wx -= fx; wy -= fy; }
                if (dev.current_wasd & 2) { wx += lx; wy += ly; }
                if (dev.current_wasd & 8) { wx -= lx; wy -= ly; }
                const double n = std::hypot(wx, wy);
                const double tx = (n > 1e-6) ? (wx / n) * 250.0 : 0.0;
                const double ty = (n > 1e-6) ? (wy / n) * 250.0 : 0.0;
                vx_sim += (tx - vx_sim) * (1.0 - std::exp(-dt / 0.14));
                vy_sim += (ty - vy_sim) * (1.0 - std::exp(-dt / 0.14));
                dev.sim_x += vx_sim * dt;
                dev.sim_y += vy_sim * dt;
            }
            radar::Position p;
            p.valid = true; p.refined = true; p.map = "de_mirage";
            p.world_x = dev.sim_x; p.world_y = dev.sim_y;
            p.yaw_game_deg = dev.sim_yaw_game;
            p.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
            p.age_ms = 10;
            p.frame_seq = seq.fetch_add(1) + 1;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) {
            radar::YawReading r;
            r.yaw_game_deg = dev.sim_yaw_game;
            r.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
            r.map = "de_mirage";
            return std::optional<radar::YawReading>(r);
        };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        expect(res.completed && res.cleanup_known, "严格精度 flying 锚点应顺利完成: " + res.message);
        expect(res.yaw_steps >= 1 && std::abs(dev.sim_yaw_game - 90.0) <= 0.30,
               "0.40° 初始偏角应触发严格预转并收敛至 ≤0.30°");
        expect(std::abs(dev.sim_x) < 1.8, "2.6u 横向偏移应被自适应合流死区收敛至 <1.8u");
    }
}

void test_flying_age_ms_extrapolation() {
    using namespace movement::radar_assist;

    // 同一真实物理位置（距门 2.25u，满速 250 u/s）在不同雷达帧龄 age_ms 下应外推到相同 s_eff≈0
    const double v = 250.0;
    const double s_eff_6 = compute_flying_s_eff(2.25, v, 9, 0.0, 0.0);
    const double s_eff_20 = compute_flying_s_eff(5.00, v, 20, 0.0, 0.0);
    const double s_eff_35 = compute_flying_s_eff(8.75, v, 35, 0.0, 0.0);
    expect(std::abs(s_eff_6 - 0.0) < 1e-6, "age=9ms, s=2.25u @250u/s 外推后应恰好过门");
    expect(std::abs(s_eff_20 - 0.0) < 1e-6, "age=20ms, s=5.00u @250u/s 外推后应恰好过门");
    expect(std::abs(s_eff_35 - 0.0) < 1e-6, "age=35ms, s=8.75u @250u/s 外推后应恰好过门");

    // 超过 40ms 必须钳位至 40ms（10.0u @ 250 u/s），避免过期帧暴冲提前误触发
    const double s_eff_40 = compute_flying_s_eff(15.0, v, 40, 0.0, 0.0);
    const double s_eff_200 = compute_flying_s_eff(15.0, v, 200, 0.0, 0.0);
    expect(std::abs(s_eff_40 - 5.0) < 1e-6 && std::abs(s_eff_200 - 5.0) < 1e-6,
           "age_ms>40 必须钳位到 40ms，不得放大外推距离");

    // 静止帧 (v=0) 与负数 age_ms 安全边界
    expect(std::abs(compute_flying_s_eff(3.0, 0.0, 35, 20.0, 0.0) - 3.0) < 1e-6,
           "静止帧 v=0 不得因 age_ms/lead_ms 误前推");
    expect(std::abs(compute_flying_s_eff(3.0, v, -10, 0.0, 0.0) - 3.0) < 1e-6,
           "负 age_ms 必须钳位到 0ms");

    // 负 lead_ms 延迟微调单位一致性校验
    expect(std::abs(compute_flying_s_eff(2.0, v, 12, -4.0, 0.0) - 0.0) < 1e-6,
           "lead_ms=-4ms 与 age=12ms 合并为 8ms (2.0u @ 250u/s)");

    // 帧新鲜度门禁：拒绝负值与 >60ms 过期帧
    expect(is_flying_trigger_frame_fresh(0), "age=0ms 应判新鲜");
    expect(is_flying_trigger_frame_fresh(40), "age=40ms 应判新鲜");
    expect(is_flying_trigger_frame_fresh(60), "age=60ms 边界应判新鲜");
    expect(!is_flying_trigger_frame_fresh(-1), "age=-1ms 应拒触发");
    expect(!is_flying_trigger_frame_fresh(61), "age=61ms 过期帧应拒触发");

    // 端到端：持续返回过期帧 (age_ms=150) 越过门控时，必须拒绝触发起跳
    {
        FakeMouseDevice dev;
        dev.step_on_set_wasd = false;
        dev.sim_x = -80.0;
        dev.sim_y = 0.0;
        dev.sim_yaw_game = 0.0;

        radar::MovementAnchor anchor;
        anchor.id = "MH-STALE-GUARD";
        anchor.map = "de_mirage";
        anchor.entry_mode = "flying";
        anchor.x = -80.0; anchor.y = 0.0; anchor.yaw = 0.0;
        anchor.gate_x = 0.0; anchor.gate_y = 0.0;
        anchor.lead_ms = 0.0; anchor.min_runway_u = 60.0; anchor.walk_radius_u = 200.0;

        movement::timeline::Plan plan;
        plan.name = "stale-stub";
        movement::timeline::Action a1;
        a1.kind = movement::timeline::ActionKind::KEY;
        a1.key = movement::timeline::Key::SPACE;
        a1.start_ms = 0; a1.duration_ms = 20;
        plan.actions = {a1};

        movement::Config mcfg;
        CycleConfig ccfg;
        ccfg.chunk_interval_ms = 0;

        std::atomic<std::uint64_t> seq{0};
        CycleCallbacks cb;
        cb.active = []() { return true; };
        cb.latest_position = [&]() {
            dev.sim_x += 10.0;
            radar::Position p;
            p.valid = true; p.refined = true; p.map = "de_mirage";
            p.world_x = dev.sim_x; p.world_y = 0.0;
            p.yaw_game_deg = 0.0; p.yaw_screen_deg = 90.0;
            p.age_ms = 150; // 过期帧
            p.frame_seq = seq.fetch_add(1) + 1;
            return std::optional<radar::Position>(p);
        };
        cb.request_yaw = [&](std::chrono::milliseconds) { return std::nullopt; };

        const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
        expect(!res.completed && dev.space_downs == 0 && res.cleanup_known,
               "过期雷达帧 (age_ms=150) 必须拒绝触发 flying 起跳并释放按键");
    }
}

void test_corner_snap_cycle_and_anchor_fields() {
    using namespace movement::radar_assist;

    const auto dir = std::filesystem::temp_directory_path() / "xen_corner_snap_anchor_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "movement-anchors.json", std::ios::binary);
        f << R"({
            "schema_version": 1,
            "anchors": [{
                "id": "MH-ANCIENT-06",
                "map": "de_ancient",
                "entry_mode": "corner_snap",
                "plan_file": "mh-ancient-06-corner.json",
                "x": -390.031, "y": 197.965, "z": 238.0, "yaw": -89.202,
                "snap_mask": 6, "snap_ms": 220,
                "recommend_radius_u": 220.0, "walk_radius_u": 170.0
            }]
        })";
    }
    std::vector<radar::MovementAnchor> anchors;
    std::string err;
    expect(radar::load_movement_anchors(dir, anchors, err) && anchors.size() == 1,
           "corner_snap 锚点加载应成功: " + err);
    if (!anchors.empty()) {
        expect(anchors[0].entry_mode == "corner_snap" &&
               anchors[0].snap_mask == 6 && anchors[0].snap_ms == 220,
               "corner_snap 字段 snap_mask/snap_ms 必须准确解析");
    }
    std::filesystem::remove_all(dir);

    FakeMouseDevice dev;
    dev.step_on_set_wasd = false;
    dev.sim_x = -395.0;
    dev.sim_y = 190.0;
    dev.sim_yaw_game = -89.202;

    radar::MovementAnchor anchor;
    anchor.id = "MH-ANCIENT-06";
    anchor.entry_mode = "corner_snap";
    anchor.x = -390.031; anchor.y = 197.965; anchor.yaw = -89.202;
    anchor.snap_mask = 6; anchor.snap_ms = 120;
    anchor.walk_radius_u = 170.0;

    movement::timeline::Plan plan;
    plan.name = "corner-stub";
    movement::timeline::Action a1;
    a1.kind = movement::timeline::ActionKind::KEY;
    a1.key = movement::timeline::Key::W;
    a1.start_ms = 0; a1.duration_ms = 40;
    movement::timeline::Action a2;
    a2.kind = movement::timeline::ActionKind::KEY;
    a2.key = movement::timeline::Key::SPACE;
    a2.start_ms = 10; a2.duration_ms = 20;
    plan.actions = {a1, a2};

    movement::Config mcfg;
    mcfg.sensitivity = 1.4;
    mcfg.yaw_degrees_per_count = 0.022;
    CycleConfig ccfg;
    ccfg.chunk_interval_ms = 0;

    std::atomic<std::uint64_t> seq{0};
    CycleCallbacks cb;
    cb.active = []() { return true; };
    cb.latest_position = [&]() {
        radar::Position p;
        p.valid = true; p.refined = true; p.map = "de_ancient";
        p.world_x = dev.sim_x; p.world_y = dev.sim_y;
        p.yaw_game_deg = dev.sim_yaw_game; p.age_ms = 8;
        p.frame_seq = seq.fetch_add(1) + 1;
        return std::optional<radar::Position>(p);
    };
    cb.request_yaw = [&](std::chrono::milliseconds) {
        radar::YawReading r;
        r.yaw_game_deg = dev.sim_yaw_game;
        r.yaw_screen_deg = radar::wrap_degrees(90.0 - dev.sim_yaw_game);
        r.map = "de_ancient";
        return std::optional<radar::YawReading>(r);
    };

    const auto res = run_assist_cycle(dev, anchor, plan, mcfg, ccfg, cb);
    expect(res.completed && res.cleanup_known && dev.space_downs >= 1 && dev.total_move_dy == 0 &&
           dev.current_wasd == 0,
           "corner_snap 完整闭环应完成并清理按键: " + res.message);
}

void test_multi_anchor_selection_and_group_dedup() {
    radar::MovementAnchor a1;
    a1.id = "MH-MIRAGE-11"; a1.group = "MH-MIRAGE-11"; a1.name = "VIP上B小";
    a1.map = "de_mirage"; a1.plan_file = "m11.json"; a1.x = 100.0; a1.y = 200.0; a1.recommend_radius_u = 180.0; a1.valid = true;

    radar::MovementAnchor a1_far = a1;
    a1_far.id = "MH-MIRAGE-11-FAR"; a1_far.x = 140.0; a1_far.y = 200.0;

    radar::MovementAnchor a2;
    a2.id = "MH-MIRAGE-13"; a2.group = "MH-MIRAGE-13"; a2.name = "VIP走黑屋";
    a2.map = "de_mirage"; a2.plan_file = "m13.json"; a2.x = 105.0; a2.y = 205.0; a2.recommend_radius_u = 180.0; a2.valid = true;

    radar::MovementAnchor a3;
    a3.id = "MH-MIRAGE-15"; a3.group = "MH-MIRAGE-15"; a3.name = "VIP走警家";
    a3.map = "de_mirage"; a3.plan_file = "m15.json"; a3.x = 102.0; a3.y = 198.0; a3.recommend_radius_u = 180.0; a3.valid = true;

    const std::vector<radar::MovementAnchor> anchors{a3, a1_far, a2, a1};
    const auto cands = radar::select_movement_anchors(anchors, "de_mirage", 101.0, 200.0);
    expect(cands.size() == 3, "同区域 3 个不同身法组应全部入选，且同组远/近自动去重为 1 个");
    expect(cands[0].anchor.id == "MH-MIRAGE-11" && cands[1].anchor.id == "MH-MIRAGE-13" &&
           cands[2].anchor.id == "MH-MIRAGE-15",
           "多身法候选应按 id 稳定排序以便 ']' 循环切点顺序不跳动");
    const auto nearest = radar::select_movement_anchor(anchors, "de_mirage", 101.0, 200.0);
    expect(nearest.has_value() && nearest->anchor.id == "MH-MIRAGE-11",
           "默认推荐仍应优先返回最近锚点");
}

void test_service_trigger() {
    using namespace movement::radar_assist;
    using namespace std::chrono_literals;
    const auto root = std::filesystem::temp_directory_path() /
        ("xen_radar_assist_trigger_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    movement::timeline::Plan plan;
    movement::timeline::Action jump;
    jump.key = movement::timeline::Key::SPACE;
    jump.duration_ms = 30;
    plan.actions = {jump};
    plan.mask.enabled = false;
    std::ofstream(root / "sample.json") << movement::timeline::plan_json(plan).dump();

    struct Case {
        const char* id;
        const char* knife;
        const char* weapon = "weapon_ak47";
    };
    const Case cases[] = {
        {"gun", "confirmed"}, {"grenade", "confirmed", "weapon_smokegrenade"},
        {"knife", "confirmed", "weapon_knife_t"}, {"reload", "confirmed"},
        {"disabled", "not_attempted"}, {"outside", "not_attempted"}, {"too_far", "not_attempted"},
        {"blocked", "not_attempted"}, {"no_permission", "not_attempted"}, {"manual", "not_attempted"},
        {"unavailable", "not_attempted"}, {"stale", "not_attempted"}, {"busy", "not_attempted"},
        {"missing_plan", "not_attempted"}, {"lost_position", "not_attempted"}, {"revoked", "not_attempted"},
        {"invalid_scale", "not_attempted"}, {"lease_error", "not_attempted"},
        {"down_failed", "down_unconfirmed"}, {"up_failed", "up_unconfirmed"},
        {"unknown", "up_unconfirmed"}, {"timeout", "timeout"}, {"emergency", "canceled"},
        {"hurt", "canceled"}, {"exception", "exception"}, {"cancel", "canceled"},
        {"stop", "canceled"}, {"flash", "confirmed"}, {"late_switch", "confirmed"},
        {"manual_plan", "confirmed"}, {"switch_plan", "confirmed"}
    };
    for (const auto& test : cases) {
        const std::string id = test.id;
        const bool accepted = std::string_view(test.knife) != "not_attempted";
        const bool jump_expected = std::string_view(test.knife) == "confirmed" && id != "late_switch";
        auto dev = std::make_shared<FakeMouseDevice>();
        int polls = 0, after_up = 0, hold_samples = 0, leases = 0, finished = 0;
        bool released = true, motion_before_confirmation = false;
        std::atomic<bool> holding_digit{false};
        dev->digit_supported = id != "unavailable";
        dev->fail_down = id == "down_failed";
        dev->fail_up = id == "up_failed" || id == "unknown";
        dev->fail_cleanup = id == "unknown";
        dev->physical_input = [&](InputSnapshot& snap) {
            snap.virtual_keys['E'] = ++polls >= 2;
            if (id == "manual") snap.virtual_keys['W'] = true;
            if (id == "manual_plan" && dev->space_downs) snap.virtual_keys['W'] = true;
            if (dev->digit_down) {
                holding_digit.store(true);
                if (id == "emergency") snap.virtual_keys[0x23] = true;
                if (id == "cancel" && ++hold_samples == 1) snap.virtual_keys['E'] = false;
            }
            if (id == "flash" && finished && ++hold_samples == 1)
                snap.state_valid = false;
        };
        radar::MovementAnchor anchor;
        anchor.id = "test-anchor"; anchor.map = "de_mirage"; anchor.valid = true;
        anchor.required_weapon = id == "grenade" ? "any" : "knife";
        anchor.plan_file = id == "missing_plan" ? "missing.json" : "sample.json";
        Service::Sources sources;
        sources.anchors = [&] { return std::vector{anchor}; };
        sources.position = [&] {
            radar::Position position;
            position.map = "de_mirage"; position.valid = position.refined = true;
            if (id == "outside") position.world_x = 500;
            if (id == "too_far") position.world_x = 190;
            if (!leases && (id == "gun" || id == "busy" || id == "lost_position")) {
                position.world_x = 3;
                position.world_y = 4;
                position.yaw_game_deg = 12.5;
            }
            if (id == "lost_position" && leases) position.valid = false;
            return position;
        };
        sources.yaw = [](std::chrono::milliseconds) {
            radar::YawReading reading;
            reading.map = "de_mirage"; reading.yaw_game_deg = 0; reading.yaw_screen_deg = 90;
            return reading;
        };
        sources.weapon = [&] {
            if (id == "exception" && dev->digit_down) throw std::runtime_error("模拟 GSI 回调异常");
            weapon::WeaponSnapshot w;
            w.status = weapon::Status::NON_FIREARM;
            w.state = weapon::WeaponState::ACTIVE;
            w.identity_match = w.player_playing = true;
            w.player_health = id == "hurt" && dev->digit_down ? 90 : 100;
            w.valid_until = std::chrono::steady_clock::now() + (id == "stale" ? -1s : 2s);
            w.raw_name = test.weapon;
            if (dev->digit_ups && ++after_up > 4 && id != "timeout" && id != "stop" &&
                (id != "late_switch" || after_up <= 7) &&
                (id != "switch_plan" || !dev->space_downs)) w.raw_name = "weapon_knife";
            if (w.raw_name == "weapon_ak47") {
                w.status = id == "reload" ? weapon::Status::RELOADING : weapon::Status::READY;
                w.state = id == "reload" ? weapon::WeaponState::RELOADING : weapon::WeaponState::ACTIVE;
                w.valid = id != "reload";
                if (dev->space_downs || dev->current_wasd || dev->total_move_dx) {
                    if (id != "switch_plan" || !dev->space_downs) motion_before_confirmation = true;
                }
            }
            return w;
        };
        Service service;
        AppConfig cfg;
        cfg.keyboard.movement_assist_enabled = id != "disabled";
        cfg.keyboard.emergency_virtual_keys = {0x23};
        cfg.mouse.allow_send_input = id != "no_permission";
        cfg.movement.enabled = false;
        if (id == "invalid_scale") cfg.movement.sensitivity = 0;
        service.update_context(cfg, dev, id == "blocked");
        service.set_output_lease_acquirer([&](std::atomic_bool&, std::string& error) -> Service::OutputLease {
            if (id == "busy") { error = "通道忙"; return {}; }
            if (id == "lease_error") throw std::runtime_error("模拟租约异常");
            ++leases;
            return {[&] { return id != "revoked"; }, [&](bool known) { ++finished; released = known; }};
        });
        expect(service.start(std::move(sources), root), id + " 启动生产身法服务");
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (id == "stop" && holding_digit.load()) break;
            const auto hud = nlohmann::json::parse(service.hud_json());
            if (hud.contains("last_trigger") && hud["last_trigger"]["knife"] != "switching") break;
            std::this_thread::sleep_for(2ms);
        }
        if (id == "flash") std::this_thread::sleep_for(80ms);
        service.stop();
        const auto hud = nlohmann::json::parse(service.hud_json());
        expect(hud.contains("last_trigger"), id + " 每次按下都应记录诊断");
        if (!hud.contains("last_trigger")) continue;
        const auto& event = hud["last_trigger"];
        const auto anchor_id = (id == "disabled" || id == "outside") ? "" : "test-anchor";
        expect(event["anchor_id"] == anchor_id && event["reason"].is_string() &&
               !event["reason"].get<std::string>().empty(), id + " 判定原因和实际所选锚点必须可查");
        if (id == "cancel") {
            expect(event["sequence"] == 2 && event["accepted"] == false &&
                   event["reason"] == "再次按键取消身法", "二次按下独立记录且只取消");
        } else {
            expect(event.value("weapon", "") == test.weapon, id + " 应保留按下时的武器，不得用切刀后快照覆盖");
            if (id == "gun" || id == "busy" || id == "lost_position") {
                expect(event.value("distance", -1.0) == 5.0 && event.value("yaw_delta", 0.0) == -12.5,
                       id + " 应记录触发时的实测距离和角差");
            }
            if (id == "outside" || id == "disabled") {
                expect(!event.contains("distance") && !event.contains("yaw_delta"),
                       id + " 无候选时不能把缺失几何当成零距离或零角差");
            }
            expect(event["sequence"] == 1 && event["accepted"] == accepted && event["knife"] == test.knife,
                   id + " 触发与切刀结果错误 " + event.dump());
            if (accepted) expect(event["digit3_down_ack"] == !dev->fail_down &&
                                 event["digit3_up_ack"] == !dev->fail_up, id + " 按下与释放回执分别记录");
        }
        expect(dev->digit_downs == int(accepted) && dev->digit_ups == int(accepted) && !dev->digit_down &&
               !dev->prior_motion && !motion_before_confirmation && dev->space_downs == int(jump_expected),
               id + " 有效 E 应完整点按一次 3，确认后才执行，拒绝必须零输出");
        expect(!dev->current_wasd && !dev->current_shift && !dev->current_space &&
               leases == finished && released == (id != "unknown") && event["cleanup_known"] == released,
               id + " 退出时上报真实清理结果，归还租约");
        if (id == "manual_plan" || id == "switch_plan") {
            expect(hud["state"] == "idle" && event.value("last_stage", "") == "running" &&
                   event.value("final_state", "") == "idle", id + " 计划内接管应同时保留执行阶段和退出结果");
        } else if (jump_expected) {
            expect(hud["state"] == "completed" && event.value("last_stage", "") == "running" &&
                   event.value("final_state", "") == "completed", id + " 确认切刀后应完整执行身法");
        }
        if (id == "late_switch" || id == "emergency") {
            const auto stage = event.value("last_stage", "");
            expect(event.value("final_state", "") == "idle" && !stage.empty() && stage != "running",
                   id + " 未进入计划时不能误记为计划内接管");
        }
        if (id == "emergency" || id == "timeout" || id == "exception") {
            expect(event.value("last_stage", "") == "switching_knife",
                   id + " 切刀阶段中断应保留实际阶段");
        }
        if (jump_expected) {
            expect(event.value("running_ms", -1) >= 0,
                   id + " 进入方案后即使中止也应有本次执行阶段耗时");
        } else {
            expect(!event.contains("running_ms"), id + " 进入方案前退出不应虚构执行阶段耗时");
        }
        if (!accepted) {
            expect(!event.contains("last_stage") && !event.contains("final_state"),
                   id + " 启动被拒不能虚构执行阶段");
        }
        if (dev->fail_up) expect(dev->cleanup_calls > 0, id + " 抬起未确认应走键盘清理");
    }
    std::filesystem::remove(root / "sample.json");
    std::filesystem::remove(root);
}

void test_spectator_blocks_candidates() {
    using namespace movement::radar_assist;
    using namespace std::chrono_literals;
    const auto root = std::filesystem::temp_directory_path() / "xen_spectator_test";
    std::filesystem::create_directories(root);
    std::ofstream(root / "sample.json") << R"({"name":"s","map":"de_mirage","actions":[{"kind":"key","key":"SPACE","start_ms":0,"duration_ms":20}]})";

    radar::MovementAnchor anchor;
    anchor.id = "MH-MIRAGE-01-NEAR";
    anchor.map = "de_mirage";
    anchor.valid = true;
    anchor.x = 100.0; anchor.y = 100.0; anchor.yaw = 0.0;
    anchor.recommend_radius_u = 280.0; anchor.walk_radius_u = 230.0;
    anchor.allow_auto_walk = true; anchor.enabled = true; anchor.plan_file = "sample.json";

    auto dev = std::make_shared<FakeMouseDevice>();
    dev->physical_input = [](InputSnapshot& snap) {
        snap.virtual_keys['E'] = true;
    };
    Service::Sources sources;
    sources.position = [] {
        radar::Position p;
        p.valid = true; p.refined = true; p.map = "de_mirage";
        p.world_x = 120.0; p.world_y = 100.0; p.yaw_game_deg = 0.0; p.age_ms = 10;
        return std::optional<radar::Position>(p);
    };
    sources.anchors = [anchor] { return std::vector<radar::MovementAnchor>{anchor}; };
    sources.yaw = [](std::chrono::milliseconds) {
        radar::YawReading r; r.map = "de_mirage"; r.yaw_game_deg = 0.0; r.yaw_screen_deg = 90.0;
        return std::optional<radar::YawReading>(r);
    };
    sources.weapon = [] {
        weapon::WeaponSnapshot w;
        w.identity_match = true;
        w.player_playing = false; // 死亡观战中，但地图仍为 de_mirage
        w.player_health = 0;
        w.raw_name = "weapon_knife";
        w.valid_until = std::chrono::steady_clock::now() + 2s;
        return w;
    };

    Service service;
    AppConfig cfg;
    cfg.keyboard.movement_assist_enabled = true;
    cfg.keyboard.movement_assist_virtual_keys = {0x45};
    cfg.mouse.allow_send_input = true;
    cfg.movement.enabled = false;
    service.update_context(cfg, dev, false);
    expect(service.start(std::move(sources), root), "观战用例应启动服务");
    std::this_thread::sleep_for(60ms);
    service.stop();
    const auto hud = nlohmann::json::parse(service.hud_json());
    expect(!hud.value("matched", true), "死亡观战且保留地图上下文时不得产生身法候选");
    expect(dev->digit_downs == 0 && dev->space_downs == 0, "死亡观战按 E 不得输出任何按键");
    expect(hud.contains("last_trigger") && hud["last_trigger"]["accepted"] == false,
           "死亡观战按 E 必须记录拒绝诊断");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

} // namespace

int main() {
    test_service_trigger();
    test_spectator_blocks_candidates();
    test_anchors_loading_and_selection();
    test_walk_command_and_knife_check();
    test_full_cycle_walk_yaw_and_run_plan();
    test_stuck_guard_and_release_cancel();
    test_hotkey_config_validation();
    test_flying_start_cycle_and_anchor_fields();
    test_flying_age_ms_extrapolation();
    test_corner_snap_cycle_and_anchor_fields();
    test_multi_anchor_selection_and_group_dedup();
    if (g_failures != 0) {
        std::cerr << "movement_radar_assist_tests failed: " << g_failures << "\n";
        return 1;
    }
    std::cout << "movement_radar_assist_tests passed (11/11)\n";
    return 0;
}
