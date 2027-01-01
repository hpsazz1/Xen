#include "runtime/aim_frame_internal.h"
#include "runtime/collection_frame_internal.h"
#include "detector/scope_crosshair_guard_internal.h"
#include "weapon/weapon_internal.h"
#include "source_context/source_context.h"
#include "trigger/trigger.h"
#include "recoil/recoil.h"

#include <cmath>
#include <iostream>
#include <future>
#include <span>
#include <vector>
#include <opencv2/imgproc.hpp>

namespace {
// 仅内存回执，无设备构造、连接或输入订阅。
class SlotFakeMouse final : public IMouseController {
public:
    unsigned calls = 0;
    bool open() noexcept override { return true; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    bool poll_input(InputSnapshot&) noexcept override { return false; }
    MouseMoveReceipt move(const MouseMoveCommand&) noexcept override {
        ++calls;
        MouseMoveReceipt receipt;
        receipt.succeeded = true;
        receipt.backend_completed_at = std::chrono::steady_clock::now();
        return receipt;
    }
};
std::string weapon_payload(const char* state, int ammo, const char* name = "weapon_ak47", int health = 100,
        const char* player_id = "76561198000000000", std::uint64_t timestamp = 1700000000) {
    return std::string(R"({"provider":{"appid":730,"steamid":"76561198000000000","timestamp":)") +
        std::to_string(timestamp) + R"(},"player":{"steamid":")" + player_id +
        R"(","activity":"playing","state":{"health":)" + std::to_string(health) +
        R"(},"weapons":{"weapon_0":{"name":")" + name + R"(","state":")" + state +
        R"(","ammo_clip":)" + std::to_string(ammo) + R"(,"ammo_clip_max":30,"ammo_reserve":90}}}})";
}
}

int main() {
    using runtime::detail::aim_preferred_part;
    int failures = 0;
    const auto expect = [&](bool ok, const char* message) {
        if (!ok) { ++failures; std::cerr << "[失败] " << message << '\n'; }
    };
    expect(aim_preferred_part(weapon::WeaponClass::PISTOL, false) ==
               AimFrame::PreferredPart::HEAD &&
               aim_preferred_part(weapon::WeaponClass::PISTOL, true) ==
                   AimFrame::PreferredPart::BODY,
           "手枪单点优先头部，按住左键压枪切身体");
    expect(aim_preferred_part(weapon::WeaponClass::SNIPER, false) ==
               AimFrame::PreferredPart::BODY,
           "狙击优先身体");
    expect(aim_preferred_part(weapon::WeaponClass::RIFLE, false) ==
               AimFrame::PreferredPart::BODY &&
               aim_preferred_part(weapon::WeaponClass::RIFLE, true) ==
                   AimFrame::PreferredPart::BODY &&
               aim_preferred_part(weapon::WeaponClass::SMG, false) ==
                   AimFrame::PreferredPart::BODY &&
               aim_preferred_part(weapon::WeaponClass::SMG, true) ==
                   AimFrame::PreferredPart::BODY &&
               aim_preferred_part(weapon::WeaponClass::HEAVY, false) ==
                   AimFrame::PreferredPart::BODY,
           "步枪/冲锋枪/机枪默认身体优先以降低爆头率，按住左键仍切身体");
    expect(aim_preferred_part(weapon::WeaponClass::SHOTGUN, false) ==
               AimFrame::PreferredPart::BODY,
           "霰弹枪身体优先，头部容错过低");
    {
        AimConfig pref_config;
        pref_config.head_class_ids = {1};
        const std::vector<Detection> head_box = {{150, 150, 170, 170, .9f, 1}};
        const std::vector<Detection> neck_level = {{150, 140, 170, 170, .9f, 1}};
        const std::vector<Detection> below_neck = {{150, 140, 170, 158, .9f, 1}};
        const std::vector<Detection> far_head = {{150, 100, 170, 120, .9f, 1}};
        const std::span<const Detection> head_span(head_box), neck_span(neck_level),
            below_span(below_neck), far_span(far_head);
        expect(aim_preferred_part(weapon::WeaponClass::RIFLE, false, head_span, 160, 155, pref_config, 320, 320) ==
                   AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, head_span, 160, 167, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, head_span, 160, 168, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, neck_span, 160, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, head_span, 149, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, head_span, 148, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, below_span, 160, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY &&
                   aim_preferred_part(weapon::WeaponClass::RIFLE, false, far_span, 160, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY,
               "步枪准星落在头框上部 85%(左右8%容差)内才顺势瞄头，颈部与超界回落身体");
        expect(aim_preferred_part(weapon::WeaponClass::SMG, false, head_span, 160, 155, pref_config, 320, 320) ==
                   AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::SMG, false, below_span, 160, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY,
               "冲锋枪与步枪共用顺势瞄头的动态部位策略");
        expect(aim_preferred_part(weapon::WeaponClass::SHOTGUN, false, head_span, 160, 155, pref_config, 320, 320) ==
                   AimFrame::PreferredPart::HEAD &&
                   aim_preferred_part(weapon::WeaponClass::SHOTGUN, false, below_span, 160, 160, pref_config, 320, 320) ==
                       AimFrame::PreferredPart::BODY,
               "霰弹枪只在准星覆盖完整头框区时爆头，瞄低压身体");
        expect(aim_preferred_part(weapon::WeaponClass::RIFLE, true, head_span, 160, 155, pref_config, 320, 320) ==
                   AimFrame::PreferredPart::BODY,
               "静态判据下持续按住左键压枪时即使准星压头也瞄身体");
        expect(aim_preferred_part(weapon::WeaponClass::PISTOL, false, neck_span, 160, 160, pref_config, 320, 320) ==
                   AimFrame::PreferredPart::HEAD,
               "手枪爆头策略保持不变");
        // 生产门的滞回：进入 85%（y<=167），保持 105%（y<=171），避免头/身逐帧翻转。
        runtime::detail::AimPartGate gate;
        const auto part_at = [&](float y) {
            return gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, y, pref_config, 320, 320);
        };
        expect(part_at(168) == AimFrame::PreferredPart::BODY &&
                   part_at(167) == AimFrame::PreferredPart::HEAD &&
                   part_at(171) == AimFrame::PreferredPart::HEAD &&
                   part_at(172) == AimFrame::PreferredPart::BODY &&
                   part_at(168) == AimFrame::PreferredPart::BODY,
               "部位门必须先压入头框上部 85% 才进入，进入后保持到 105% 才退出");

        // 3.1：单帧头框短暂丢失保持约 16ms；超窗、原头仍在场但准星移出 105%、切目标立即退回 BODY；
        // 持续压枪（physical_left_down=true）前 55ms 保持当前部位，达到 55ms 立即回落胸部 BODY。
        runtime::detail::AimPartGate loss_gate;
        const auto t0 = std::chrono::steady_clock::now();
        const std::span<const Detection> empty_dets;
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, 155, pref_config, 320, 320, t0, 10) ==
                   AimFrame::PreferredPart::HEAD,
               "准星压到头顶应进入 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, empty_dets, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(8), 10) == AimFrame::PreferredPart::HEAD,
               "8ms 头框短暂漏检必须保持 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, empty_dets, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(16), 10) == AimFrame::PreferredPart::HEAD,
               "16ms 边界内头框漏检仍保持 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, empty_dets, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(17), 10) == AimFrame::PreferredPart::BODY,
               "超过 16ms 保持窗口必须退回 BODY");

        // 压枪（physical_left_down=true）：前 55ms 保留当前部位避免点射刚按就硬拽，达 55ms 后回落 BODY。
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(30), 10) == AimFrame::PreferredPart::HEAD,
               "重新命中头框后恢复 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, true, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(34), 10) == AimFrame::PreferredPart::HEAD,
               "压枪开始 4ms 内保留 HEAD 避免刚点射就硬拽");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, true, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(84), 10) == AimFrame::PreferredPart::HEAD,
               "压枪 50ms（<55ms）仍保留 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, true, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(89), 10) == AimFrame::PreferredPart::BODY,
               "持续压枪达到 55ms 后必须回落胸部 BODY");

        // 切目标（track_id 变化）立即退回 BODY，不得沿用旧目标 16ms 保持窗口。
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(190), 10) == AimFrame::PreferredPart::HEAD,
               "切目标前处于 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, empty_dets, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(194), 11) == AimFrame::PreferredPart::BODY,
               "切换目标轨 ID 时即使在 16ms 内也必须立即退回 BODY");

        // 原头框仍在场但准星移出 105%：不属于漏检，必须立即退回 BODY。
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, 155, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(200), 11) == AimFrame::PreferredPart::HEAD,
               "移出前处于 HEAD");
        expect(loss_gate.update(weapon::WeaponClass::RIFLE, false, head_span, 160, 172, pref_config, 320, 320,
                                t0 + std::chrono::milliseconds(204), 11) == AimFrame::PreferredPart::BODY,
               "原头框仍可见且准星移出 105% 必须立即退回 BODY");
    }
    cv::Mat texture(320, 320, CV_8UC3);
    cv::RNG random(74521);
    random.fill(texture, cv::RNG::UNIFORM, 0, 255);
    runtime::detail::RuntimeObservationClock clock;
    runtime::detail::CameraMotionEstimator estimator;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15;
    Aim aim(config);
    const auto start = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    {
        weapon::WeaponSnapshot scene;
        const auto allowed = [&] { return runtime::detail::collection_game_context_allowed(true, scene, start); };
        expect(runtime::detail::collection_game_context_allowed(false, scene, start), "禁用GSI保留通用自动采集");
        expect(!allowed(), "未知游戏状态不自动采集");
        scene.identity_match = true;
        scene.player_playing = true;
        scene.player_health = 100;
        scene.game_phase = weapon::GamePhase::PREPARATION;
        scene.received_at = start - std::chrono::milliseconds(1);
        scene.valid_until = start + std::chrono::seconds(1);
        scene.status = weapon::Status::NON_FIREARM;
        expect(allowed(), "持刀准备阶段仍有采集价值且不要求枪械valid");
        scene.game_phase = weapon::GamePhase::ACTIVE;
        scene.status = weapon::Status::RELOADING;
        expect(allowed(), "正式回合换弹不关闭自动采集");
        scene.player_health = 0;
        expect(!allowed(), "死亡不自动采集旁观画面");
        scene.player_health.reset();
        expect(!allowed(), "缺失血量不推定存活");
        scene.player_health = 100;
        scene.identity_match = false;
        expect(!allowed(), "旁观身份不符不自动采集");
        scene.identity_match = true;
        scene.player_playing = false;
        expect(!allowed(), "非游戏状态不自动采集");
        scene.player_playing = true;
        scene.valid_until = start;
        expect(!allowed(), "过期状态不自动采集");
        scene.valid_until = start + std::chrono::seconds(1);
        scene.received_at = start + std::chrono::milliseconds(1);
        expect(!allowed(), "未来接收时间不自动采集");
    }
    {
        runtime::detail::CollectionFrameGate gate;
        source_context::SourceContextSnapshot source;
        FrameTiming timing;
        timing.source_time_timing_valid = true;
        timing.source_time_at = start;
        expect(gate.accept(false, source, timing, start), "未配置来源上下文保留通用采集行为");
        expect(!gate.accept(true, source, timing, start), "来源不可用不采集界面");
        source.available = true;
        source.focused = false;
        source.session_id = 1;
        expect(!gate.accept(true, source, timing, start), "游戏失焦不采集");
        source.focused = true;
        auto now = start + std::chrono::milliseconds(10);
        expect(!gate.accept(true, source, timing, now), "恢复焦点不接收此前排队画面");
        timing.source_time_at = now + std::chrono::milliseconds(1);
        now += std::chrono::milliseconds(2);
        expect(gate.accept(true, source, timing, now), "焦点稳定后新帧无需按键或检测框即可采集");
        timing.source_clock_uncertainty_ms = 2.0;
        expect(!gate.accept(true, source, timing, now), "源时间不确定区间跨过聚焦边界时不得采集");
        timing.source_clock_uncertainty_ms = -1.0;
        expect(!gate.accept(true, source, timing, now), "无效时间不确定度不得通过采集门");
        timing.source_clock_uncertainty_ms = 0.0;
        timing.source_time_timing_valid = false;
        expect(!gate.accept(true, source, timing, now), "无法对齐来源时间不冒充游戏新帧");
        timing.source_time_timing_valid = true;
        source.session_id = 2;
        expect(!gate.accept(true, source, timing, now), "来源会话更换丢弃旧画面");
        timing.source_time_at = now + std::chrono::milliseconds(1);
        expect(!gate.accept(true, source, timing, now), "未来来源时间不能通过采集门");
        now += std::chrono::milliseconds(2);
        expect(gate.accept(true, source, timing, now), "新会话新帧恢复采集");
        source.available = false;
        expect(!gate.accept(true, source, timing, now), "上下文失效立即关闭采集门");
        source.available = true;
        now += std::chrono::milliseconds(2);
        expect(!gate.accept(true, source, timing, now), "同一会话失信后也重新隔离积压帧");
        timing.source_time_timing_valid = false;
        timing.captured_at = now + std::chrono::milliseconds(1);
        now += std::chrono::milliseconds(2);
        expect(gate.accept(true, source, timing, now, false), "无源映射后端保留本机新帧采集");
        timing.captured_at = start;
        expect(!gate.accept(true, source, timing, now, false), "无源映射后端也拒绝本机积压旧帧");
    }
    for (int i = 0; i < 3; ++i) {
        CapturedFrame captured;
        captured.width = captured.height = 320;
        captured.source_width = 2560;
        captured.source_height = 1440;
        captured.roi_x = 1120;
        captured.roi_y = 560;
        captured.timing.sequence = 20 + i;
        captured.timing.captured_at = start + std::chrono::milliseconds(i * 4);
        const cv::Mat transform = (cv::Mat_<double>(2, 3) << 1, 0, i * 2, 0, 1, 0);
        cv::warpAffine(texture, captured.bgr, transform, texture.size(),
                       cv::INTER_LINEAR, cv::BORDER_REFLECT);
        auto prepared = runtime::detail::prepare_aim_frame(captured,
            {{150.0f + i * 2, 140.0f, 180.0f + i * 2, 200.0f, 0.95f, 0}},
            clock, estimator, true);
        expect(prepared.frame.control_center_x == 160 && prepared.frame.control_center_y == 160,
               "生产组装必须保留主机 FOV 到 ROI 的中心转换");
        expect(prepared.frame.control_at >= captured.timing.captured_at &&
                   prepared.background_motion_ms >= 0,
               "生产控制时间必须在图像观测之后取值");
        // 离线使用显式原控制时间；生产入口的取时先单独检查。
        prepared.frame.control_at = captured.timing.captured_at + std::chrono::milliseconds(2);
        if (prepared.reset_aim) aim.reset();
        const auto result = aim.process(prepared.frame);
        if (i == 0) {
            expect(prepared.frame.background_motion_x.status == AimBackgroundMotionStatus::WARMING,
                   "首张图像不能制造背景零位移");
        } else {
            expect(prepared.frame.background_motion_x.status == AimBackgroundMotionStatus::VALID,
                   "真实生产估计器必须提供有效背景位移");
            expect(result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED,
                   "组装到公开 Aim 必须真正消费背景，漏接线应失败");
            expect(std::fabs(result.control.observer_camera_motion_x_source_pixels - 2.0f) < 0.2f,
                   "完整组装路径保持背景方向及像素单位");
        }
    }
    estimator.reset();
    {
        // r4形态：Runtime重置清历史，激活首帧仍在确认目标，下一帧才获目标。
        // 必须经过真实组装入口，不能只在Aim内部保留上一帧lock掩盖reset。
        AimConfig cfg; cfg.min_confirmed_hits = 2;
        cfg.max_counts_per_frame = 14; cfg.soft_zone_radius_percent = 30;
        Aim reset_aim(cfg);
        runtime::detail::RuntimeObservationClock reset_clock;
        runtime::detail::CameraMotionEstimator reset_estimator;
        bool emitted = false;
        bool emitted_after_reset = false;
        for (int i = 0; i < 70; ++i) {
            CapturedFrame captured;
            captured.width = captured.height = captured.source_width = captured.source_height = 320;
            captured.timing.sequence = 100 + i;
            captured.timing.captured_at = start + std::chrono::milliseconds(100 + 4*i);
            auto prepared = runtime::detail::prepare_aim_frame(captured,
                {{210,140,250,240,.95f,0}}, reset_clock, reset_estimator, true, false);
            prepared.frame.control_at = captured.timing.captured_at + std::chrono::milliseconds(2);
            if (i == 0 || i == 36 || prepared.reset_aim) reset_aim.reset();
            const auto result = reset_aim.process(prepared.frame);
            expect(result.status == AimStatus::SUCCESS,"生产重置回归输入必须有效");
            if (i == 0) expect(!result.has_target,"首个激活帧必须实际经过目标待确认");
            if (i == 1) expect(result.has_target && !result.has_command,
                "Runtime重置后首次确认也须从零额度接管，不能满幅冷启动");
            if (i == 36) expect(!result.has_target,"运行中完整reset须清旧目标历史");
            if (i == 37) expect(result.has_target && !result.has_command,
                "已经输出后再次完整reset也不得绕过首次确认缓入");
            const int active_steps = i < 36 ? i-1 : i-37;
            if (active_steps > 0 && active_steps < 25) expect(std::hypot(result.control.shaped_x_counts,
                result.command.dy_counts) <= 14.0f * active_steps*.004f/.1f + 1.0f,
                "Runtime重置后的后续请求必须遵守整段有效时间额度");
            if (i > 1) emitted |= result.has_command;
            if (i > 62) emitted_after_reset |= result.has_command;
        }
        expect(emitted,"重置过渡后必须实际恢复输出，不能恒零通过");
        expect(emitted_after_reset,"再次重置完整过渡后仍须恢复输出");
    }
    {
        weapon::GsiConfig gsi_config;
        gsi_config.enabled = true;
        weapon::detail::GsiState gsi;
        AimConfig session_config;
        session_config.min_confirmed_hits = 1;
        session_config.deadzone_pixels = 0;
        Aim session_aim(session_config);
        runtime::detail::AimWeaponSessionGate session_gate;
        const source_context::SourceContextSnapshot focus{true, true, 1, 1, 0};
        for (int step = 0; step != 6; ++step) {
            const auto now = start + std::chrono::milliseconds(step * 4);
            gsi.ingest(weapon_payload(step == 1 ? "reloading" : "active", step == 2 ? 0 : 30 - step,
                step >= 4 ? "weapon_deagle" : "weapon_ak47"),
                gsi_config, now, 1700000000000);
            const auto weapon = gsi.snapshot(now);
            expect(weapon.status == (step == 1 ? weapon::Status::RELOADING :
                step == 2 ? weapon::Status::EMPTY : weapon::Status::READY),
                "生产 GSI 正确发布 READY、RELOADING 和 EMPTY");
            const auto session = session_gate.update(weapon, true, focus, true, true, now);
            if (session.reset_aim) session_aim.reset();
            if (step == 1 || step == 3 || step == 4)
                expect(session.reset_aim, "普通暂停、恢复及主动切枪必须重选目标和清理控制历史");
            AimFrame frame;
            frame.sequence = step + 1;
            frame.roi_width = frame.roi_height = 320;
            frame.control_center_x = frame.control_center_y = 160;
            frame.captured_at = now;
            frame.control_at = now + std::chrono::milliseconds(1);
            frame.lock_active = session.allowed;
            if (step != 4) frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
            const auto result = session_aim.process(frame);
            const auto current_session = session_gate.update(gsi.snapshot(now), true, focus, true, true, now);
            const bool dispatched = runtime::detail::aim_frame_dispatch_allowed(frame, true, session, current_session);
            if (step == 4) {
                expect(!result.has_target && !result.has_command,
                    "步枪切到手枪时空的新观测不能继承旧枪滑行目标或命令");
                expect(dispatched, "正常切枪保留持键恢复资格，但仍须新目标才能生成命令");
                continue;
            }
            expect(result.has_command, "生产 GSI 回归经实际 Aim 生成命令");
            expect(dispatched == (step == 0 || step >= 3),
                "持续持键时换弹和空弹暂停 Aim，恢复 READY 后自动恢复");
            expect(session_aim.record_backend_completed_command(result.command.sequence, frame.control_at,
                dispatched ? result.command.dx_counts : 0, dispatched ? result.command.dy_counts : 0),
                "武器暂停发送零反馈，不遗留预计算命令库存");
        }
    }
    {
        weapon::GsiConfig gsi_config;
        gsi_config.enabled = true;
        weapon::detail::GsiState gsi;
        runtime::detail::AimWeaponSessionGate gate;
        const source_context::SourceContextSnapshot focus{true, true, 1, 1, 0};
        gsi.ingest(weapon_payload("active", 30), gsi_config, start, 1700000000000);
        const auto prepared = gate.update(gsi.snapshot(start), true, focus, true, true, start);
        AimConfig delayed_config;
        delayed_config.min_confirmed_hits = 1;
        delayed_config.deadzone_pixels = 0;
        Aim delayed_aim(delayed_config);
        AimFrame frame;
        frame.sequence = 1; frame.roi_width = frame.roi_height = 320;
        frame.control_center_x = frame.control_center_y = 160;
        frame.captured_at = start; frame.control_at = start + std::chrono::milliseconds(1);
        frame.lock_active = prepared.allowed;
        frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
        const auto result = delayed_aim.process(frame);
        expect(result.has_command, "发送前切枪回归先计算真实 Aim 命令");
        gsi.ingest(weapon_payload("active", 7, "weapon_deagle"), gsi_config, frame.control_at, 1700000000000);
        // 消费者跳过中间手枪状态，回到步枪仍必须撤销已计算的旧会话命令。
        gsi.ingest(weapon_payload("active", 29), gsi_config, frame.control_at, 1700000000000);
        const auto current = gate.update(gsi.snapshot(frame.control_at), true, focus, true, true, frame.control_at);
        expect(current.allowed && current.reset_aim &&
            !runtime::detail::aim_frame_dispatch_allowed(frame, true, prepared, current),
            "发送前 A→B→A 也须拒绝旧命令，但不要求正常切枪松键");
        expect(delayed_aim.record_backend_completed_command(result.command.sequence, frame.control_at, 0, 0),
            "发送前会话撤销先完成零反馈再 reset，不制造未知历史");
        delayed_aim.reset();
        ++frame.sequence; frame.captured_at += std::chrono::milliseconds(4);
        frame.control_at += std::chrono::milliseconds(4); frame.detections.clear();
        expect(!delayed_aim.process(frame).has_target, "切枪后的新帧不得继承被撤销命令对应目标");
    }
    for (const auto& item : std::array<std::pair<const char*, const char*>, 3>{{
            {"weapon_knife", "Knife"}, {"weapon_flashbang", "Grenade"}, {"weapon_c4", "C4"}}}) {
        weapon::GsiConfig gsi_config;
        gsi_config.enabled = true;
        weapon::detail::GsiState gsi;
        runtime::detail::AimWeaponSessionGate gate;
        const source_context::SourceContextSnapshot focus{true, true, 1, 1, 0};
        AimConfig local_config;
        local_config.min_confirmed_hits = 1;
        local_config.deadzone_pixels = 0;
        Aim current_aim(local_config);
        gsi.ingest(weapon_payload("active", 30), gsi_config, start, 1700000000000);
        const auto initial_weapon = gsi.snapshot(start);
        const auto initial_session = gate.update(initial_weapon, true, focus, true, true, start);
        AimFrame frame;
        frame.sequence = 1; frame.roi_width = frame.roi_height = 320;
        frame.control_center_x = frame.control_center_y = 160;
        frame.captured_at = start; frame.control_at = start + std::chrono::milliseconds(1);
        frame.lock_active = initial_session.allowed;
        frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
        const auto prepared = current_aim.process(frame);
        expect(initial_session.allowed && prepared.has_command, "非枪切换前实际Aim已有旧武器命令");
        auto nonfirearm_payload = weapon_payload("active", 0, item.first);
        const auto insertion = nonfirearm_payload.find(",\"ammo_clip\"");
        nonfirearm_payload.replace(insertion, nonfirearm_payload.size() - insertion,
            std::string(",\"type\":\"") + item.second + "\"}}}}");
        const auto changed_at = start + std::chrono::milliseconds(2);
        gsi.ingest(nonfirearm_payload, gsi_config, changed_at, 1700000000000);
        const auto nonfirearm = gsi.snapshot(changed_at);
        const auto paused = gate.update(nonfirearm, true, focus, true, true, changed_at);
        expect(!nonfirearm.valid && nonfirearm.control_safety_epoch == initial_weapon.control_safety_epoch &&
            runtime::detail::weapon_session_trusted(nonfirearm, changed_at),
            "已识别刀手雷C4无需弹匣字段且仅暂停开火，不打断控制会话信任");
        expect(!paused.allowed && paused.reset_aim &&
            !runtime::detail::aim_frame_dispatch_allowed(frame, true, initial_session, paused),
            "切非枪立即拒绝已计算的旧枪Aim命令并撤销旧目标");
        expect(current_aim.record_backend_completed_command(prepared.command.sequence, changed_at, 0, 0),
            "被非枪撤销的Aim命令记录零反馈");
        current_aim.reset();
        const auto ready_at = start + std::chrono::milliseconds(4);
        gsi.ingest(weapon_payload("active", 29), gsi_config, ready_at, 1700000000000);
        const auto recovered = gate.update(gsi.snapshot(ready_at), true, focus, true, true, ready_at);
        expect(recovered.allowed && recovered.reset_aim,
            "非枪回枪持续许可直接恢复新Aim会话，不要求松方向或功能键");
        if (recovered.reset_aim) current_aim.reset();
        ++frame.sequence; frame.captured_at = ready_at; frame.control_at = ready_at + std::chrono::milliseconds(1);
        frame.lock_active = recovered.allowed; frame.detections.clear();
        expect(!current_aim.process(frame).has_target, "非枪恢复空观测不能继承旧枪目标");
        ++frame.sequence; frame.captured_at += std::chrono::milliseconds(4); frame.control_at += std::chrono::milliseconds(4);
        frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
        const auto fresh = current_aim.process(frame);
        expect(fresh.has_command && runtime::detail::aim_frame_dispatch_allowed(frame, true, recovered, recovered),
            "恢复后新观测经实际Aim产生可发送新命令");
    }
    for (int interruption = 0; interruption != 3; ++interruption) {
        runtime::detail::AimWeaponSessionGate gate;
        const source_context::SourceContextSnapshot initial_source{true, true, 41, 1, 1, 1};
        const auto first = gate.update({}, false, initial_source,
            true, true, start + std::chrono::milliseconds(1));
        expect(first.allowed, "来源断点前真实健康前台必须有非空许可");
        runtime::detail::CollectionFrameGate collection_gate;
        FrameTiming old_timing; old_timing.captured_at = start + std::chrono::milliseconds(1);
        expect(collection_gate.accept(true, initial_source, old_timing,
            old_timing.captured_at, false), "采样前健康焦点建立实际时间边界");
        TriggerController trigger;
        TriggerConfig trigger_config; trigger_config.enabled = true; trigger_config.hold_virtual_key = 5;
        trigger_config.fire_delay_ms = 0; trigger_config.fire_mode = TriggerFireMode::AUTOMATIC;
        trigger_config.max_observation_age_ms = 500;
        expect(trigger.configure(trigger_config), "来源回归扳机配置有效");
        TriggerPermit permit; permit.enabled = permit.healthy = permit.focused = permit.armed = true;
        permit.context.source_context_epoch = initial_source.control_safety_epoch;
        trigger.tick(permit, start);
        permit.held = true;
        TriggerObservation observed; observed.valid = observed.timing_valid = true;
        observed.observed_at = old_timing.captured_at; observed.epoch = observed.sequence = 1;
        observed.roi_width = observed.roi_height = 100; observed.center_x = observed.center_y = 50;
        observed.detections = {{30,30,70,70,.9f,0}};
        const auto down = trigger.observe(observed, permit, old_timing.captured_at);
        expect(down.button_action == TriggerButtonAction::DOWN, "来源断点前真实Trigger必须产生DOWN意图");
        trigger.acknowledge({down.command_id, down.button_action, TriggerReceiptStatus::ACKNOWLEDGED,
            old_timing.captured_at}, old_timing.captured_at);
        auto profile = std::make_shared<RecoilProfile>();
        std::string profile_error;
        expect(load_recoil_profile(R"({"schema_version":3,"id":"source_fixture","revision":1,
            "weapon_id":"cz75","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
            "events":[[200,0,2]]})", *profile, profile_error), "来源回归曲线经过真实Loader");
        expect(confirm_recoil_profile(*profile,profile_error),"来源断点执行夹具显式人工确认");
        RecoilController recoil;
        RecoilInput recoil_input; recoil_input.enabled = recoil_input.healthy = recoil_input.focused =
            recoil_input.permission = recoil_input.profile_conditions_match = true;
        recoil_input.weapon_generation = recoil_input.device_epoch = 1; recoil_input.profile = profile;
        recoil_input.source_context_epoch = initial_source.control_safety_epoch;
        expect(recoil.advance(recoil_input, start).snapshot.phase == RecoilPhase::READY,
            "来源断点前Recoil健康释放建立READY");
        recoil_input.held = true; recoil_input.firing_started_at = old_timing.captured_at;
        expect(recoil.advance(recoil_input, old_timing.captured_at).snapshot.phase == RecoilPhase::FIRING,
            "来源断点前Recoil真实控制器已进入活动会话");
        if (interruption == 0) {
            const source_context::SourceContextSnapshot lost_focus{true, false, 41, 2, 1, 2};
            gate.update({}, false, lost_focus, true, true, start + std::chrono::milliseconds(2));
        } else if (interruption == 1) {
            const source_context::SourceContextSnapshot unavailable{false, false, 41, 2, -1, 2};
            gate.update({}, false, unavailable, true, true, start + std::chrono::milliseconds(2));
        } else {
            const source_context::SourceContextSnapshot switched_session{true, true, 42, 2, 1, 2};
            gate.update({}, false, switched_session, true, true, start + std::chrono::milliseconds(2));
        }
        const auto now = start + std::chrono::milliseconds(5);
        const source_context::SourceContextSnapshot source{true, true, 41, 3, 1, 2};
        expect(!collection_gate.accept(true, source, old_timing, now, false),
            "跳过焦点断点仍不得采集旧信任时间内的积压帧");
        FrameTiming fresh_timing; fresh_timing.captured_at = now;
        expect(collection_gate.accept(true, source, fresh_timing, now, false), "新焦点边界之后的帧可正常采样");
        permit.context.source_context_epoch = source.control_safety_epoch;
        const auto up = trigger.tick(permit, now);
        expect(up.button_action == TriggerButtonAction::UP, "来源断点撤销实际Trigger旧按钮债务");
        trigger.acknowledge({up.command_id, up.button_action, TriggerReceiptStatus::ACKNOWLEDGED, now}, now);
        expect(trigger.tick(permit, now).snapshot.reason == TriggerReason::WAIT_RELEASE,
            "来源断点不能被健康末态抹去，Trigger持续持键仍等待释放");
        recoil_input.source_context_epoch = source.control_safety_epoch;
        expect(recoil.advance(recoil_input, now).snapshot.reason == RecoilReason::WAIT_RELEASE,
            "来源断点不能被健康末态抹去，Recoil持续持键仍等待释放");
        recoil_input.held = false;
        expect(recoil.advance(recoil_input, now).snapshot.phase == RecoilPhase::READY,
            "Recoil在来源健康的真实松键后可恢复");
        permit.held = false; trigger.tick(permit, now);
        const auto next_shot = now + std::chrono::milliseconds(200);
        permit.held = true; observed.observed_at = next_shot; ++observed.sequence;
        expect(trigger.observe(observed, permit, next_shot).button_action == TriggerButtonAction::DOWN,
            "Trigger在来源健康的真实松键后可建立新候选");
        const auto held = gate.update({}, false, source, true, true, now);
        expect(!held.allowed && held.reset_aim && held.generation != first.generation,
            "跳过已接受的坏快照仍应撤销旧代际并等待健康松键");
        gate.update({}, false, source, true, false, now);
        expect(gate.update({}, false, source, true, true, now).allowed,
            "断点后健康松键恢复新的来源许可");
    }
    for (int failure = 0; failure != 7; ++failure) {
        weapon::GsiConfig gsi_config;
        gsi_config.enabled = true;
        weapon::detail::GsiState gsi;
        runtime::detail::AimWeaponSessionGate gate;
        source_context::SourceContextSnapshot focus{true, true, 1, 1, 0};
        gsi.ingest(weapon_payload("active", 30), gsi_config, start, 1700000000000);
        expect(gate.update(gsi.snapshot(start), true, focus, true, true, start).allowed,
            "安全负例先建立健康武器会话");
        auto now = start + std::chrono::milliseconds(1);
        if (failure == 0) now = start + std::chrono::seconds(3);
        if (failure == 1) gsi.ingest(weapon_payload("active", 29, "weapon_ak47", 100, "76561198000000001"),
            gsi_config, now, 1700000000000);
        if (failure == 2) gsi.ingest(weapon_payload("active", 29, "weapon_unknown"), gsi_config, now, 1700000000000);
        if (failure == 3 || failure == 6)
            gsi.ingest(weapon_payload("active", 29, "weapon_ak47", 0), gsi_config, now, 1700000000000);
        if (failure == 4) focus.focused = false;
        if (failure == 5) focus.session_id = 2;
        if (failure != 6) expect(!gate.update(gsi.snapshot(now), true, focus, true, true, now).allowed,
            "过期、身份异常、未知武器、死亡、失焦和来源会话变化均撤销 Aim 许可");
        // 新报文恢复健康；case 6 的消费者完全未看到中间死亡快照。
        now += std::chrono::milliseconds(1);
        gsi.ingest(weapon_payload("active", 28, "weapon_ak47", 100, "76561198000000000", 1700000004),
            gsi_config, now, 1700000004000);
        focus.focused = true;
        expect(!gate.update(gsi.snapshot(now), true, focus, true, true, now).allowed,
            "信任中断恢复后持续持键仍不得自启动，跳过死亡也由持久代际保护");
        gate.update(gsi.snapshot(now), true, focus, true, false, now);
        expect(gate.update(gsi.snapshot(now), true, focus, true, true, now).allowed,
            "健康时真实松键后允许新 Aim 会话");
    }
    {
        runtime::detail::AimWeaponSessionGate gate;
        expect(gate.update({}, false, {}, false, true, start).allowed,
            "未启用 GSI 和源焦点的纯视觉配置保留现有许可路径");
    }
    {
        AimFrame delayed;
        delayed.captured_at = start;
        delayed.control_at = start + std::chrono::milliseconds(200);
        const auto deadline = runtime::detail::aim_output_slot_deadline(delayed, std::chrono::milliseconds(305));
        expect(deadline == start + AimFrame::kObservationHorizon && deadline < delayed.control_at,
               "后端预算不能放行超出既有模型帧龄的旧观测");
        delayed.control_at = start + std::chrono::milliseconds(2);
        expect(runtime::detail::aim_output_slot_deadline(delayed, std::chrono::milliseconds(5)) ==
                   start + std::chrono::milliseconds(7), "较短事务预算仍限制输出等待，不能被帧龄预算放大");
    }
    {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        using namespace runtime::detail;
        const auto fresh_frame = [] (std::uint64_t sequence) {
            AimFrame frame;
            frame.sequence = sequence;
            frame.captured_at = frame.control_at = Clock::now();
            frame.lock_active = true;
            frame.roi_width = frame.roi_height = 320;
            frame.control_center_x = frame.control_center_y = 160;
            frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
            return frame;
        };
        for (bool occupied : {false, true}) {
            SafetyGate gate;
            gate.set_input_health(true);
            expect(gate.arm(), "时隙回归必须建立健康武装前置");
            gate.set_hold(true);
            AutoStopOutputArbiter arbiter;
            auto frame = fresh_frame(400);
            AimOutputSlot rejected;
            if (occupied) {
                auto owner = arbiter.try_enter_cleanup();
                expect(owner.owns_lock(), "超时回归必须实际持有共享事务锁");
                auto waiter = std::async(std::launch::async, [&] {
                    frame = fresh_frame(400);
                    return acquire_aim_output_slot(frame, gate, arbiter, 5ms);
                });
                rejected = waiter.get();
                owner.unlock();
            } else {
                frame.captured_at -= 101ms;
                rejected = acquire_aim_output_slot(frame, gate, arbiter, 305ms);
            }
            expect(!rejected.guard.owns_lock() && !frame.lock_active &&
                (rejected.rejection.reason == AimDispatchRejection::ENTRY_DEADLINE_EXPIRED ||
                    (occupied && rejected.rejection.reason == AimDispatchRejection::WAIT_DEADLINE_EXPIRED)),
                "旧观察与真实锁超期须分类拒绝且当前帧禁发");
            expect(gate.can_dispatch() && !gate.visual_output_blocked() && !gate.emergency_stopped(),
                "单帧时隙超期不得锁存视觉阻断或制造急停");
            expect(rejected.reset_aim_only, "普通时限拒绝仅重置Aim控制状态，不请求源世代重建");
            auto next = fresh_frame(401);
            auto resumed = acquire_aim_output_slot(next, gate, arbiter, 305ms);
            expect(resumed.guard.owns_lock() && aim_frame_dispatch_allowed(next, gate.can_dispatch()),
                "时限拒绝后新观察必须重新获得真实事务门，无需重新武装");
            SlotFakeMouse mouse;
            AimConfig resumed_config;
            resumed_config.min_confirmed_hits = 1;
            resumed_config.deadzone_pixels = 0;
            resumed_config.smoothing = 1;
            Aim resumed_aim(resumed_config);
            const auto result = resumed_aim.process(next);
            expect(result.has_command, "恢复帧须通过公开Aim生成实际非零命令");
            if (result.has_command && resumed.guard.owns_lock() &&
                    aim_frame_dispatch_allowed(next, gate.can_dispatch()) &&
                    aim_output_fresh_before_send(next, gate, resumed, Clock::now())) {
                const auto receipt = mouse.move({result.command.dx_counts, result.command.dy_counts});
                expect(resumed_aim.record_backend_completed_command(result.command.sequence,
                    receipt.backend_completed_at, result.command.dx_counts, result.command.dy_counts),
                    "恢复帧Fake输出须通过真实Aim完成回执");
            }
            expect(mouse.calls == 1, "普通拒绝后的新鲜帧须实际经过Fake输出一次");
            AimDispatchRejectionSummary summary;
            record_aim_dispatch_rejection(summary, rejected.rejection);
            record_aim_dispatch_rejection(summary, resumed.rejection);
            expect(summary.total == 1 && summary.first.sequence == 400 && summary.last.sequence == 400 &&
                summary.first.reason == rejected.rejection.reason && summary.first.wait_ms >= 0 &&
                summary.first.observation_age_ms >= 0,
                "拒绝累计须保留原帧与原因，不把随后成功写为拒绝");
        }
        for (bool during_wait : {false, true}) {
            SafetyGate gate;
            gate.set_input_health(true); gate.arm(); gate.set_hold(true);
            AutoStopOutputArbiter arbiter;
            auto frame = fresh_frame(500);
            AimOutputSlot rejected;
            if (during_wait) {
                auto owner = arbiter.try_enter_cleanup();
                std::promise<void> started;
                auto ready = started.get_future();
                auto waiter = std::async(std::launch::async, [&] {
                    started.set_value();
                    return acquire_aim_output_slot(frame, gate, arbiter, 305ms);
                });
                ready.wait();
                arbiter.latch_output_fault();
                owner.unlock();
                rejected = waiter.get();
            } else {
                arbiter.latch_output_fault();
                rejected = acquire_aim_output_slot(frame, gate, arbiter, 305ms);
            }
            expect(!rejected.guard.owns_lock() && rejected.rejection.reason == AimDispatchRejection::OUTPUT_FAULT &&
                gate.emergency_stopped() && !gate.can_dispatch(), "共享未知输出仍须急停，不能按瞬时丢帧恢复");
            expect(!rejected.reset_aim_only, "硬故障不能误归类为Aim局部恢复");
            auto next = fresh_frame(501);
            auto refused = acquire_aim_output_slot(next, gate, arbiter, 305ms);
            expect(!refused.guard.owns_lock() && !gate.arm(), "新观察不得清除共享故障或重新武装");
            expect(arbiter.try_enter_cleanup().owns_lock(), "硬故障仍须保留设备清理入口");
        }
        SafetyGate gate;
        gate.set_input_health(true); gate.arm(); gate.set_hold(true);
        AutoStopOutputArbiter arbiter;
        auto frame = fresh_frame(600);
        AimConfig feedback_config;
        feedback_config.min_confirmed_hits = 1;
        feedback_config.deadzone_pixels = 0;
        feedback_config.smoothing = 1;
        feedback_config.counts_per_pixel_x = feedback_config.counts_per_pixel_y = 1;
        feedback_config.max_counts_per_frame = 100;
        feedback_config.enable_delay_compensation = true;
        feedback_config.control_delay_ms = 15;
        Aim feedback(feedback_config);
        Aim completion_witness(feedback_config);
        auto slot = acquire_aim_output_slot(frame, gate, arbiter, 305ms);
        expect(slot.guard.owns_lock(), "计算后过期回归必须先实际获锁");
        const auto calculated = feedback.process(frame);
        const auto witness_command = completion_witness.process(frame);
        expect(calculated.has_command, "计算后过期回归须存在真实Aim预计算命令");
        const auto expired_at = slot.deadline + 1ns;
        expect(!aim_output_fresh_before_send(frame, gate, slot, expired_at) && !frame.lock_active &&
            slot.rejection.reason == AimDispatchRejection::COMPUTE_DEADLINE_EXPIRED,
            "计算跨deadline必须拒绝本帧发送");
        expect(feedback.record_backend_completed_command(calculated.command.sequence, expired_at, 0, 0),
            "计算超期未发送仍须以零完成原位结算，不能留下虚构库存");
        expect(witness_command.has_command && completion_witness.record_backend_completed_command(
            witness_command.command.sequence, expired_at, 0, 0),
            "独立库存见证必须接受同一未发送命令的零完成记录");
        slot.guard.unlock();
        finish_aim_output_slot(feedback, slot);
        frame = fresh_frame(601);
        frame.captured_at = expired_at + 1ms;
        frame.control_at = frame.captured_at;
        auto resumed = acquire_aim_output_slot(frame, gate, arbiter, 305ms);
        const auto after = feedback.process(frame);
        const auto unreset_after = completion_witness.process(frame);
        expect(after.control.pending_net_x_counts == 0 && unreset_after.control.pending_net_x_counts == 0,
            "超期零回执本身不得形成净库存，不能仅靠后续reset掩盖未发送命令");
        expect(resumed.guard.owns_lock() && gate.can_dispatch(), "计算超期后的新帧同样须保留恢复资格");
        resumed.guard.unlock();
        gate.block_visual_output();
        auto blocked_frame = fresh_frame(602);
        auto blocked = acquire_aim_output_slot(blocked_frame, gate, arbiter, 305ms);
        expect(!blocked.guard.owns_lock() && gate.visual_output_blocked(),
            "瞬时拒绝恢复不得清除其他原因已建立的视觉硬阻断");

        RuntimeObservationClock observation_clock;
        CameraMotionEstimator camera;
        Aim local_aim(feedback_config);
        std::uint64_t epoch = 0;
        const auto observed_at = Clock::now() - 200ms;
        for (int i = 0; i < 3; ++i) {
            CapturedFrame captured;
            captured.width = captured.height = captured.source_width = captured.source_height = 320;
            captured.bgr = texture;
            captured.timing.sequence = 700 + i;
            captured.timing.captured_at = observed_at + i * 4ms;
            auto prepared = prepare_aim_frame(captured, {}, observation_clock, camera, true);
            if (i == 0) epoch = prepared.frame.observation_epoch;
            else expect(!prepared.reset_aim && prepared.frame.observation_epoch == epoch &&
                    prepared.frame.background_motion_x.status == AimBackgroundMotionStatus::VALID,
                "普通时限拒绝后的连续图像必须保持观察世代和背景测量，不自造Trigger换源");
            SafetyGate local_gate;
            local_gate.set_input_health(true); local_gate.arm(); local_gate.set_hold(true);
            AutoStopOutputArbiter local_arbiter;
            auto expired = acquire_aim_output_slot(prepared.frame, local_gate, local_arbiter, 305ms);
            expect(expired.reset_aim_only, "连续观察回归必须真实经过旧帧拒绝");
            local_aim.process(prepared.frame);
            finish_aim_output_slot(local_aim, expired);
        }
    }
    for (bool frame_permission : {false, true}) {
        for (bool current_permission : {false, true}) {
            AimConfig feedback_config;
            feedback_config.min_confirmed_hits = 1;
            feedback_config.deadzone_pixels = 0;
            feedback_config.smoothing = 1;
            feedback_config.counts_per_pixel_x = feedback_config.counts_per_pixel_y = 1;
            feedback_config.max_counts_per_frame = 100;
            feedback_config.enable_delay_compensation = true;
            feedback_config.control_delay_ms = 15;
            Aim feedback_aim(feedback_config);
            AimFrame frame;
            frame.sequence = 1;
            frame.roi_width = frame.roi_height = 320;
            frame.control_center_x = frame.control_center_y = 160;
            frame.captured_at = start;
            frame.control_at = start + std::chrono::milliseconds(1);
            frame.lock_active = frame_permission;
            frame.detections = {{180, 120, 220, 200, 0.95f, 0}};
            const auto result = feedback_aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_command,
                   "反馈回归必须通过公开Aim接口生成非零预计算命令");
            // 同步改变发送时许可，复现组帧后按键变化，无需线程时序或真实设备。
            const bool dispatched = runtime::detail::aim_frame_dispatch_allowed(frame, current_permission);
            expect(dispatched == (frame_permission && current_permission),
                   "帧计算时未许可不得被后来按键追溯发送；发送前撤销仍必须拒绝");
            expect(feedback_aim.record_backend_completed_command(result.command.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       dispatched ? result.command.dx_counts : 0,
                       dispatched ? result.command.dy_counts : 0),
                   "Runtime生产发送门后的实际反馈必须与Aim预计算历史一致");
            if (!frame_permission && current_permission) {
                ++frame.sequence;
                frame.captured_at += std::chrono::milliseconds(4);
                frame.control_at += std::chrono::milliseconds(4);
                frame.lock_active = current_permission;
                const auto next = feedback_aim.process(frame);
                expect(next.has_target && !next.has_command &&
                           runtime::detail::aim_frame_dispatch_allowed(frame, current_permission),
                       "新按键许可生效但接管首步零额度，不追溯发送旧帧");
                bool recovered = false;
                for (int i=0;i<30;++i) {
                    ++frame.sequence;
                    frame.captured_at += std::chrono::milliseconds(4);
                    frame.control_at += std::chrono::milliseconds(4);
                    const auto continued = feedback_aim.process(frame);
                    expect(continued.has_target && runtime::detail::aim_frame_dispatch_allowed(frame,current_permission),
                           "持续按住保持许可和目标，不要求松键重按");
                    if (continued.has_command) {
                        recovered = true;
                        expect(feedback_aim.record_backend_completed_command(continued.command.sequence,
                            frame.control_at + std::chrono::microseconds(100),
                            continued.command.dx_counts,continued.command.dy_counts),"接管后真实发送记录须可确认");
                    }
                }
                expect(recovered,"持续按住须在过渡后恢复非零输出");
            }
        }
    }
    {
        TeamFilterConfig policy;
        policy.enabled = true;
        const std::vector<Detection> raw{{145, 120, 175, 205, .99f, 0},
            {190, 110, 230, 210, .95f, 2}, {195, 110, 225, 135, .94f, 3},
            {20, 20, 40, 40, .9f, 7}};
        auto enemy = runtime::detail::enemy_detections(raw, policy, weapon::Team::CT, weapon::GamePhase::ACTIVE, true);
        expect(enemy.size() == 2 && enemy[0].class_id == 2 && enemy[1].class_id == 3,
            "CT只允许T身体和头部，友军和未映射类别被过滤");
        expect(raw.size() == 4 && raw[0].class_id == 0, "过滤不改变原始采集和预览的双方检测");
        expect(runtime::detail::enemy_detections(raw, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true).size() == 1,
            "换边到T自动选择CT");
        expect(runtime::detail::enemy_detections(raw, policy, weapon::Team::UNKNOWN, weapon::GamePhase::PREPARATION, true).size() == raw.size(),
            "可信准备阶段保留全部原候选");
        expect(runtime::detail::enemy_detections(raw, policy, weapon::Team::CT, weapon::GamePhase::UNKNOWN, true).empty() &&
            runtime::detail::enemy_detections(raw, policy, weapon::Team::CT, weapon::GamePhase::ACTIVE, false).empty(),
            "未知或过期策略不回退全部");
        AimConfig options;
        options.person_class_ids = {0, 2}; options.head_class_ids = {1, 3};
        options.min_confirmed_hits = 1;
        Aim controlled(options);
        AimFrame frame;
        frame.sequence = 1; frame.roi_width = frame.roi_height = 320;
        frame.control_center_x = frame.control_center_y = 160;
        frame.captured_at = frame.control_at = start;
        frame.lock_active = true; frame.detections = enemy;
        const auto result = controlled.process(frame);
        expect(result.has_target && result.target.x1 > 175, "生产Aim不能选更靠近准星的友军");
        options.person_class_ids = {0}; options.head_class_ids = {1};
        Aim user_selection(options);
        expect(!user_selection.process(frame).has_target, "敌方筛选与用户类别取交集，不扩大原选择");
        weapon::WeaponSnapshot current;
        current.valid = current.identity_match = current.player_playing = true;
        current.player_health = 100; current.source_epoch = current.control_safety_epoch = current.team_epoch = 1;
        current.status = weapon::Status::READY; current.state = weapon::WeaponState::ACTIVE;
        current.canonical_id = "AK47"; current.ammo_clip = 30;
        current.received_at = start; current.valid_until = start + std::chrono::seconds(2);
        current.team = weapon::Team::CT; current.game_phase = weapon::GamePhase::PREPARATION;
        runtime::detail::AimWeaponSessionGate gate;
        const auto prepared = gate.update(current, true, {}, false, true, start, true);
        expect(prepared.allowed && prepared.team_valid, "准备阶段保留健康持键许可");
        current.game_phase = weapon::GamePhase::ACTIVE; ++current.team_epoch;
        const auto live = gate.update(current, true, {}, false, true, start, true);
        expect(live.allowed && live.reset_aim && !runtime::detail::aim_frame_dispatch_allowed(frame, true, prepared, live),
            "开局立即清理准备阶段旧帧，不强制松键");
        current.team = weapon::Team::T; ++current.team_epoch;
        const auto switched = gate.update(current, true, {}, false, true, start, true);
        expect(switched.allowed && switched.reset_aim && !runtime::detail::aim_frame_dispatch_allowed(frame, true, live, switched),
            "发送前换边拒绝旧命令并保留正常持键");
        current.game_phase = weapon::GamePhase::UNKNOWN; ++current.team_epoch;
        expect(!gate.update(current, true, {}, false, true, start, true).allowed, "未知阶段暂停");
        current.game_phase = weapon::GamePhase::ACTIVE; ++current.team_epoch;
        expect(gate.update(current, true, {}, false, true, start, true).allowed, "新可信阶段可自动恢复");
        expect(!runtime::detail::team_context_valid(current, current.valid_until), "过期阶段不得放行");
        policy.enabled = false;
        expect(runtime::detail::enemy_detections(raw, policy, weapon::Team::UNKNOWN, weapon::GamePhase::UNKNOWN, false).size() == raw.size(),
            "关闭过滤保留原语义");
        // 练习服/自定义服可能缺少 player_playing/health；与 recoil_weapon_block 对齐，
        // 仅明确 health == 0 才视为死亡阻断 Aim/Trigger/AutoStop。
        auto training_weapon = current;
        training_weapon.player_playing = false;
        training_weapon.player_health.reset();
        expect(runtime::detail::weapon_session_trusted(training_weapon, start) &&
                   runtime::detail::weapon_ready(training_weapon, start),
               "缺少 player_playing/health 但武器有效 Ready 且有弹时应通过 weapon_session_trusted");
        training_weapon.player_health = 0;
        expect(!runtime::detail::weapon_session_trusted(training_weapon, start) &&
                   !runtime::detail::weapon_ready(training_weapon, start),
               "明确 player_health == 0 仍必须视为死亡阻断");
        // 正式对局 freezetime 回归：手枪局/半场换边开局冻结期必须过滤友军，不得对队友开火。
        weapon::GsiConfig gsi_cfg; gsi_cfg.enabled = true;
        weapon::detail::GsiState freeze_gsi;
        const std::string freeze_payload =
            R"({"provider":{"appid":730,"steamid":"76561198000000000","timestamp":1700000000},)"
            R"("map":{"phase":"live"},"round":{"phase":"freezetime"},)"
            R"("player":{"steamid":"76561198000000000","activity":"playing","team":"CT",)"
            R"("state":{"health":100},"weapons":{"weapon_0":{"name":"weapon_ak47","state":"active",)"
            R"("ammo_clip":30,"ammo_clip_max":30,"ammo_reserve":90}}}})";
        expect(freeze_gsi.ingest(freeze_payload, gsi_cfg, start, 1700000000000) == weapon::Status::READY,
               "正式局 freezetime 完整快照解析就绪");
        const auto freeze_snap = freeze_gsi.snapshot(start);
        policy.enabled = true;
        const bool freeze_team_valid = runtime::detail::team_context_valid(freeze_snap, start);
        const auto freeze_enemies = runtime::detail::enemy_detections(
            raw, policy, freeze_snap.team, freeze_snap.game_phase, freeze_team_valid);
        expect(freeze_snap.game_phase == weapon::GamePhase::ACTIVE && freeze_team_valid &&
                   freeze_enemies.size() == 2 && freeze_enemies[0].class_id == 2 && freeze_enemies[1].class_id == 3,
               "正式局 freezetime 下 CT 方必须过滤己方队友检测框，仅保留 T 方目标");
    }
    {
        AimConfig aim_cfg;
        aim_cfg.person_class_ids = {0, 2};
        aim_cfg.head_class_ids = {1, 3};
        TeamFilterConfig factions;
        factions.ct_class_ids = {0, 1};
        factions.t_class_ids = {2, 3};

        // 1) 孤立巨型幻影头框（宽 > 0.45*ROI / 高 > 0.45*ROI / 面积 > 0.20*ROI^2）应被过滤且保留原始快照。
        std::vector<Detection> isolated{{10.0f, 10.0f, 170.0f, 150.0f, 0.85f, 1},
                                        {200.0f, 200.0f, 224.0f, 224.0f, 0.90f, 3}};
        std::vector<Detection> raw_copy;
        const auto filtered = runtime::detail::filter_giant_phantom_heads(
            isolated, aim_cfg, factions, 320, 320, &raw_copy);
        expect(filtered == 1 && isolated.size() == 1 && isolated[0].class_id == 3 && raw_copy.size() == 2,
               "孤立巨型幻影头框必须被过滤并保留原始检测用于诊断与采集");

        // 2) 高或面积超标但无更大同阵营身体框包容：小身体或异阵营身体均不能放行。
        std::vector<Detection> wrong_faction{{20.0f, 20.0f, 300.0f, 300.0f, 0.92f, 2},
                                             {40.0f, 40.0f, 190.0f, 190.0f, 0.78f, 1}};
        expect(runtime::detail::filter_giant_phantom_heads(wrong_faction, aim_cfg, factions, 320, 320) == 1 &&
                   wrong_faction.size() == 1 && wrong_faction[0].class_id == 2,
               "异阵营巨大身体框不得保护巨型幻影头框");

        // 3) 极近距离被更大同阵营身体框包容的真实大头框必须保留。
        std::vector<Detection> close_enemy{{20.0f, 10.0f, 300.0f, 310.0f, 0.96f, 0},
                                           {70.0f, 20.0f, 230.0f, 180.0f, 0.91f, 1}};
        std::vector<Detection> normal_raw;
        expect(runtime::detail::filter_giant_phantom_heads(close_enemy, aim_cfg, factions, 320, 320, &normal_raw) == 0 &&
                   close_enemy.size() == 2 && normal_raw.empty(),
               "被更大同阵营身体框包容的超大头框不应误杀，且无过滤时不复制原始容器");

        // 4) 仅面积超标 (>0.20*ROI^2，宽=0.45 / 高=0.45 不超线但 0.45*0.45=0.2025 > 0.20) 同样过滤。
        std::vector<Detection> area_only{{10.0f, 10.0f, 154.0f, 154.0f, 0.80f, 1}};
        expect(runtime::detail::filter_giant_phantom_heads(area_only, aim_cfg, factions, 320, 320) == 1 &&
                   area_only.empty(),
               "面积超过 0.20*ROI^2 的孤立头框即使边长接近 0.45*ROI 也必须过滤");

        // 5) 第 23 轮实局 Mirage B 包点砖墙无头巨型假身体框回归（M1 #09/#10、M2 #12-#14）：
        //    孤立无头低置信巨型身体框（w>50% ROI, h>75% ROI, area>40% ROI^2, conf<0.80）必须过滤。
        std::vector<Detection> wall_only{{2.0f, 3.0f, 243.0f, 320.0f, 0.42f, 2}}; // M1 #09
        std::vector<Detection> wall_raw;
        expect(runtime::detail::filter_giant_phantom_heads(wall_only, aim_cfg, factions, 320, 320, &wall_raw) == 1 &&
                   wall_only.empty() && wall_raw.size() == 1,
               "贴墙无头低置信巨型假身体框必须被过滤且保留原始检测快照");

        // 6) M1 #10 同帧含左侧真敌（T-b 0.91 + T-h 0.88）与右侧砖墙假框（T-b 0.48, 171x249）：
        //    只过滤右墙假框，完整保留左侧真敌。
        std::vector<Detection> wall_and_real{
            {59.0f, 190.0f, 113.0f, 276.0f, 0.91f, 2}, // 左侧真敌身体
            {74.0f, 190.0f, 88.0f, 209.0f, 0.88f, 3},  // 左侧真敌头部
            {149.0f, 0.0f, 320.0f, 249.0f, 0.48f, 2},  // 右侧砖墙巨型无头假框
        };
        expect(runtime::detail::filter_giant_phantom_heads(wall_and_real, aim_cfg, factions, 320, 320) == 1 &&
                   wall_and_real.size() == 2 && wall_and_real[0].confidence > 0.90f && wall_and_real[1].class_id == 3,
               "同帧真敌与右墙无头巨型假身体框并存时只过滤墙体假框、完整保留真敌");

        // 7) 贴脸真敌对照：带同阵营头框（M2 #07）或高置信无头贴脸（conf>=0.85）不得误过滤。
        std::vector<Detection> close_with_head{
            {130.0f, 14.0f, 320.0f, 312.0f, 0.72f, 2}, // 即使 <0.85 但伴同阵营头框
            {158.0f, 12.0f, 229.0f, 97.0f, 0.88f, 3},
        };
        expect(runtime::detail::filter_giant_phantom_heads(close_with_head, aim_cfg, factions, 320, 320) == 0 &&
                   close_with_head.size() == 2,
               "伴随同阵营头框的近距超大真实身体框不得误过滤");
        std::vector<Detection> close_high_conf{{20.0f, 0.0f, 240.0f, 310.0f, 0.86f, 2}};
        expect(runtime::detail::filter_giant_phantom_heads(close_high_conf, aim_cfg, factions, 320, 320) == 0 &&
                   close_high_conf.size() == 1,
               "高置信度(>=0.85)贴脸大身体框即使头框被ROI上缘截断也不得误过滤");

        // 8) 第 24 轮实局 Mirage 11-10 丛林拱门右侧石柱无头竖条（A062: 53x300, 0.62）与
        //    11-12 终局 A 区三箱迷彩捆绑带（#50: 95x319 0.77, #53: 97x217 0.63, #56: 146x297 0.78）必须全部过滤。
        std::vector<Detection> r24_pillar_and_crate{
            {267.0f, 20.0f, 320.0f, 320.0f, 0.62f, 2}, // 丛林拱门右侧石柱 (53x300, h>85%)
            {144.0f, 0.0f, 239.0f, 319.0f, 0.77f, 2},  // A区三箱竖向捆绑带 (95x319)
            {110.0f, 102.0f, 207.0f, 319.0f, 0.63f, 2}, // A区三箱中段捆绑带 (97x217, w>25%, h>65%)
            {152.0f, 1.0f, 211.0f, 320.0f, 0.48f, 0},  // 导弹架金属立柱 (59x319, h>85%)
        };
        expect(runtime::detail::filter_giant_phantom_heads(r24_pillar_and_crate, aim_cfg, factions, 320, 320) == 4 &&
                   r24_pillar_and_crate.empty(),
               "第24轮丛林石柱、A区三箱迷彩捆绑带与导弹架立柱等无头高大背景假框必须全部过滤");

        // 9) 第 24 轮门洞近距无头真敌对照（M2 #42: 46x254, 0.87 及窄身 40x255, 0.81）：
        //    宽 <= 25% ROI 且高 <= 85% ROI 且高置信（>=0.80）不得误杀。
        std::vector<Detection> doorway_real{
            {116.0f, 56.0f, 162.0f, 310.0f, 0.87f, 2},
            {120.0f, 55.0f, 160.0f, 310.0f, 0.81f, 2},
        };
        expect(runtime::detail::filter_giant_phantom_heads(doorway_real, aim_cfg, factions, 320, 320) == 0 &&
                   doorway_real.size() == 2,
               "门洞真实窄身探身真敌不得被贴墙/三箱守卫误杀");

        // 10) 第 25 轮实局 Inferno 香蕉道石墙（83x174 0.48, 58x199 0.48）、A二楼墙（194x204 0.46）、
        //     酒窖木桶架（107x184 0.56）与 B 商店门缝/外墙石柱（16x171 0.78, 27x199 0.51）必须过滤。
        std::vector<Detection> r25_walls_and_slits{
            {118.0f, 70.0f, 201.0f, 244.0f, 0.48f, 2},
            {130.0f, 60.0f, 188.0f, 259.0f, 0.48f, 2},
            {62.0f, 58.0f, 256.0f, 262.0f, 0.46f, 2},
            {106.0f, 68.0f, 213.0f, 252.0f, 0.56f, 2},
            {152.0f, 74.0f, 168.0f, 245.0f, 0.78f, 0},
            {280.0f, 60.0f, 307.0f, 259.0f, 0.51f, 2},
        };
        expect(runtime::detail::filter_giant_phantom_heads(r25_walls_and_slits, aim_cfg, factions, 320, 320) == 6 &&
                   r25_walls_and_slits.empty(),
               "第25轮中低置信贴墙/桶架与极端瘦高无头门缝/石柱假框必须全部过滤");

        // 11) 两阶段过滤回归：同一位置同时出现孤立幻影头框与无头幻影身体框时，
        //     必须先清幻影头框，再清失去伪装头框保护的幻影身体框。
        std::vector<Detection> coexisting_phantom{
            {10.0f, 10.0f, 190.0f, 250.0f, 0.55f, 2}, // 巨大低置信身体框 (180x240, w>25%, h>65%)
            {20.0f, 12.0f, 175.0f, 170.0f, 0.45f, 3}, // 巨大幻影头框 (155x158 > 45% ROI, 面积 < body 但不被 body 包含因未超出? 调整使头不被身体完全包容)
        };
        coexisting_phantom[1].x1 = 5.0f; // 略超出 body.x1 使之不被包含 -> 阶段1先清头 -> 阶段2 body 无头随之清除
        expect(runtime::detail::filter_giant_phantom_heads(coexisting_phantom, aim_cfg, factions, 320, 320) == 2 &&
                   coexisting_phantom.empty(),
               "两阶段过滤必须先滤除幻影头框再滤除失去虚假头框保护的幻影身体框");

        // 12) 远古遗迹 VIP 匪口细长墙边（14x155, h=48.4%, h/w=11.1, conf=0.54）与大尺寸无头横躺尸体
        //     （140x80, w/h=1.75, conf=0.55; 120x60, w/h=2.0, conf=0.65）必须过滤；
        //     中远距紧凑半墙头肩露头框（22x18, 35x28）、伴随头框或高置信度目标必须保留。
        std::vector<Detection> wall_and_flat_props{
            {165.0f, 100.0f, 179.0f, 255.0f, 0.54f, 2}, // VIP 墙边细长竖条 (14x155)
            {100.0f, 180.0f, 240.0f, 260.0f, 0.55f, 0}, // 大尺寸横躺尸体 (140x80, w/h=1.75)
            {100.0f, 180.0f, 220.0f, 240.0f, 0.65f, 0}, // 极扁横躺尸体 (120x60, w/h=2.00)
        };
        expect(runtime::detail::filter_giant_phantom_heads(wall_and_flat_props, aim_cfg, factions, 320, 320) == 3 &&
                   wall_and_flat_props.empty(),
               "VIP细长墙边与大尺寸无头低置信横躺尸体假框必须全部过滤");
        std::vector<Detection> head_glitch_shoulders{
            {150.0f, 150.0f, 172.0f, 168.0f, 0.42f, 0}, // 紧凑露头肩框 (22x18, w/h=1.22)
            {140.0f, 145.0f, 175.0f, 173.0f, 0.40f, 2}, // 半墙露肩框 (35x28, w/h=1.25)
        };
        expect(runtime::detail::filter_giant_phantom_heads(head_glitch_shoulders, aim_cfg, factions, 320, 320) == 0 &&
                   head_glitch_shoulders.size() == 2,
               "半墙/箱体后紧凑头肩露头目标不得被扁平假框守卫误杀");
        std::vector<Detection> flat_with_head_or_high_conf{
            {120.0f, 180.0f, 188.0f, 228.0f, 0.62f, 0}, // 带头框
            {145.0f, 178.0f, 160.0f, 194.0f, 0.55f, 1},
            {100.0f, 140.0f, 160.0f, 185.0f, 0.78f, 2}, // 高置信度 >= 0.70
        };
        expect(runtime::detail::filter_giant_phantom_heads(flat_with_head_or_high_conf, aim_cfg, factions, 320, 320) == 0 &&
                   flat_with_head_or_high_conf.size() == 3,
               "伴随头框或高置信度目标不得被扁平假框守卫误杀");
    }
    {
        // 跨阵营冲突守卫回归（基于第 22 轮实局 #10 T 队友误锁与 #16 真敌双阵营重框）：
        TeamFilterConfig policy;
        policy.enabled = true;
        policy.ct_class_ids = {0, 1};
        policy.t_class_ids = {2, 3};
        const std::vector<int> persons = {0, 2};
        const std::vector<int> heads = {1, 3};

        // 1) 规则 A + 规则 C（实局 #10 seq=52863）：T 队友同时检出 T-head(0.62) 与重合 CT-head(0.57)，
        //    以及裹住 T-head 的小局部 CT-body(0.40, h=23) 与 T-body(0.52, h=115) -> CT 误框全部抑制。
        const std::vector<Detection> teammate_shot{
            {173.7f, 144.8f, 188.0f, 159.1f, 0.62f, 3}, // T-head
            {173.9f, 144.7f, 188.1f, 159.0f, 0.57f, 1}, // CT-head (重合且低于 T-head)
            {183.0f, 146.0f, 197.0f, 261.0f, 0.52f, 2}, // T-body
            {156.0f, 145.0f, 194.0f, 168.0f, 0.40f, 0}, // 局部 CT-body 包裹 T-head
        };
        const auto filtered_teammate = runtime::detail::enemy_detections(
            teammate_shot, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(filtered_teammate.empty(),
               "同位置更高分友军头及包裹友军头的局部敌方肩框必须被跨阵营冲突守卫过滤");

        // 2) 规则 B（实局 #10 seq=52752）：强 T-body(0.85) 头部区域内的孤立 CT-head(0.64)，
        //    即使短暂高于 T-head(0.52)，只要无更强 CT-body 归属就必须抑制。
        const std::vector<Detection> orphan_head_on_teammate{
            {141.6f, 136.2f, 190.7f, 274.3f, 0.85f, 2}, // T-body
            {146.3f, 136.1f, 163.3f, 155.7f, 0.64f, 1}, // CT-head inside T-body upper zone
            {146.5f, 136.4f, 163.5f, 155.4f, 0.52f, 3}, // T-head
        };
        const auto filtered_orphan = runtime::detail::enemy_detections(
            orphan_head_on_teammate, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(filtered_orphan.empty(),
               "强友军身体框顶部孤立异阵营头框在无更强敌方身体包容时必须抑制");

        // 3) 实局 #16（火烟逆光真 CT 敌人）：CT-body(0.43) + CT-head(0.74) 同时伴生较弱 T-body(0.28) -> 完整保留真敌。
        const std::vector<Detection> real_enemy_overlap{
            {120.2f, 138.8f, 175.0f, 320.0f, 0.43f, 0}, // CT-body (高于 T-body)
            {120.5f, 139.0f, 175.0f, 319.6f, 0.28f, 2}, // 弱 T-body 误检 (<0.35)
            {133.5f, 138.3f, 155.6f, 168.6f, 0.74f, 1}, // CT-head
        };
        const auto kept_real = runtime::detail::enemy_detections(
            real_enemy_overlap, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(kept_real.size() == 2 && kept_real[0].class_id == 0 && kept_real[1].class_id == 1,
               "真实敌方置信度高于重合弱友军误框时必须完整保留敌方身体与头框");

        // 4) 规则 D 收紧验证：真正强重叠高歧义（enemy=0.65, friendly=0.45, fb/eb=0.69>=0.65）必须抑制；
        //    敌我分差悬殊的极弱友军残影（enemy=0.75, friendly=0.27, fb/eb=0.36）不得误杀真敌。
        const std::vector<Detection> backlit_teammate{
            {142.1f, 144.2f, 160.8f, 195.5f, 0.65f, 0}, // CT-body (<0.72)
            {147.2f, 144.4f, 152.6f, 151.6f, 0.48f, 1}, // weak CT-head (<0.72)
            {141.9f, 144.0f, 160.6f, 195.3f, 0.45f, 2}, // T-body (>=0.34, >=0.65*eb, IoU=0.97)
        };
        const auto filtered_backlit = runtime::detail::enemy_detections(
            backlit_teammate, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(filtered_backlit.empty(),
               "规则D：同框强重叠(IoU>=0.70)且友军>=0.34及>=0.65*敌方、敌方<0.72且无高置信敌方头时必须抑制");
        const std::vector<Detection> clear_enemy_weak_ghost{
            {142.1f, 144.2f, 160.8f, 195.5f, 0.75f, 0}, // CT-body (clear enemy)
            {141.9f, 144.0f, 160.6f, 195.3f, 0.27f, 2}, // weak T-body ghost (<0.34)
        };
        const auto kept_clear_enemy = runtime::detail::enemy_detections(
            clear_enemy_weak_ghost, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(kept_clear_enemy.size() == 1 && kept_clear_enemy[0].class_id == 0,
               "规则D：极弱友军残影(0.27)不得抑制明确敌人(0.75)");

        // 5) 规则 D 安全边界：高置信敌方（CT-body>=0.80 或 CT-head>=0.75）伴随友军重框仍完整放行真敌。
        const std::vector<Detection> high_conf_enemy_overlap{
            {142.1f, 144.2f, 160.8f, 195.5f, 0.86f, 0},
            {147.2f, 144.4f, 152.6f, 151.6f, 0.82f, 1},
            {141.9f, 144.0f, 160.6f, 195.3f, 0.42f, 2},
        };
        const auto kept_high_conf = runtime::detail::enemy_detections(
            high_conf_enemy_overlap, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(kept_high_conf.size() == 2 && kept_high_conf[0].class_id == 0 && kept_high_conf[1].class_id == 1,
               "高置信真实敌方即使出现友军重框噪声也不得被规则D误过滤");

        // 5b) 雷达视锥队友先验联动规则 D：
        //     - 逆光重框 (enemy=0.74, friendly=0.42, fb/eb=0.568>=0.55) 与中低分重框 (enemy=0.50, friendly=0.30)
        //       在 radar_teammate_in_front_cone=false 时放行真敌，在 true 时保守拦截保护队友。
        const std::vector<Detection> radar_borderline_high{
            {142.1f, 144.2f, 160.8f, 195.5f, 0.74f, 0},
            {141.9f, 144.0f, 160.6f, 195.3f, 0.42f, 2},
        };
        expect(runtime::detail::enemy_detections(
                   radar_borderline_high, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads, false).size() == 1,
               "无雷达视锥队友先验时，0.74 vs 0.42 应放行真敌");
        expect(runtime::detail::enemy_detections(
                   radar_borderline_high, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads, true).empty(),
               "雷达视锥内存在队友时，0.74 vs 0.42 应联动规则D保守拦截");

        const std::vector<Detection> radar_borderline_mid{
            {142.1f, 144.2f, 160.8f, 195.5f, 0.50f, 0},
            {141.9f, 144.0f, 160.6f, 195.3f, 0.30f, 2},
        };
        expect(runtime::detail::enemy_detections(
                   radar_borderline_mid, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads, false).size() == 1,
               "无雷达视锥队友先验时，0.50 vs 0.30 应放行");
        expect(runtime::detail::enemy_detections(
                   radar_borderline_mid, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads, true).empty(),
               "雷达视锥内存在队友时，0.50 vs 0.30 应联动规则D保守拦截");

        // 6) 规则 E（第 25 轮 M07 AIM#08 深色皮肤 T 队友蹲姿）：CT-body(0.69) 头区含更高分 T-head(0.56)
        //    压掉同位 CT-head(0.53) 且无其他存活敌方头 -> 保守抑制该歧义 CT-body。
        const std::vector<Detection> dark_skin_teammate{
            {136.0f, 133.0f, 184.0f, 187.0f, 0.69f, 0}, // CT-body (<0.80)
            {151.0f, 134.0f, 168.0f, 152.0f, 0.56f, 3}, // T-head (>=0.45, 高于 CT-head)
            {151.5f, 134.5f, 168.5f, 151.5f, 0.53f, 1}, // CT-head (被规则A抑制)
        };
        const auto filtered_dark = runtime::detail::enemy_detections(
            dark_skin_teammate, policy, weapon::Team::T, weapon::GamePhase::ACTIVE, true, persons, heads);
        expect(filtered_dark.empty(),
               "规则E：中低置信敌方身体头区内存在压倒敌方头的明确友军头且无存活敌方头时必须抑制");
    }
    // 闪光白屏状态感知守卫回归：
    {
        // 1) 全白闪光帧（BGR 约 250）：必须触发白屏抑制并清空幽灵检测框。
        cv::Mat whiteout(320, 320, CV_8UC3, cv::Scalar(251, 250, 249));
        std::vector<Detection> whiteout_dets{{140.0f, 140.0f, 180.0f, 200.0f, 0.72f, 0}};
        detector::detail::SceneStateMetrics m_white{};
        const bool suppressed = runtime::detail::suppress_flashbang_whiteout(
            whiteout, whiteout_dets, &m_white);
        expect(suppressed && whiteout_dets.empty() && m_white.evaluated && m_white.flashbang_whiteout,
               "全白闪光帧必须触发白屏守卫并清空本帧检测框");

        // 2) 明亮天空/雪地但含暗部人物轮廓：高方差或亮像素不足，必须放行不误杀。
        cv::Mat bright_scene(320, 320, CV_8UC3, cv::Scalar(246, 246, 246));
        cv::rectangle(bright_scene, cv::Rect(110, 80, 100, 180), cv::Scalar(45, 55, 60), cv::FILLED);
        std::vector<Detection> bright_dets{{110.0f, 80.0f, 210.0f, 260.0f, 0.88f, 0}};
        detector::detail::SceneStateMetrics m_bright{};
        const bool bright_suppressed = runtime::detail::suppress_flashbang_whiteout(
            bright_scene, bright_dets, &m_bright);
        expect(!bright_suppressed && bright_dets.size() == 1 && m_bright.evaluated && !m_bright.flashbang_whiteout,
               "明亮场景包含暗部人物轮廓时不得被闪光白屏守卫误拦截");

        // 3) 正常灰暗对战帧：放行。
        cv::Mat normal_scene(320, 320, CV_8UC3, cv::Scalar(90, 95, 100));
        std::vector<Detection> normal_dets{{145.0f, 145.0f, 175.0f, 210.0f, 0.90f, 2}};
        expect(!runtime::detail::suppress_flashbang_whiteout(normal_scene, normal_dets) &&
                   normal_dets.size() == 1,
               "正常亮度对战帧必须放行");

        // 4) 空图像（例如 GPU-only 互操作无 CPU 缓冲）：安全放行。
        cv::Mat empty_img;
        std::vector<Detection> gpu_dets{{145.0f, 145.0f, 175.0f, 210.0f, 0.90f, 2}};
        expect(!runtime::detail::suppress_flashbang_whiteout(empty_img, gpu_dets) &&
                   gpu_dets.size() == 1,
               "空 CPU 图像帧必须安全放行不得误清空");

        // 5) 浓烟盲区态：低置信噪声框(<0.55)被滤除，高置信清晰敌人(>=0.55)保留。
        cv::Mat smoke_scene(320, 320, CV_8UC3, cv::Scalar(132, 134, 136));
        std::vector<Detection> smoke_dets{
            {120.0f, 120.0f, 150.0f, 180.0f, 0.42f, 0},
            {170.0f, 110.0f, 200.0f, 185.0f, 0.78f, 2},
        };
        detector::detail::SceneStateMetrics m_smoke{};
        const bool smoke_modified = runtime::detail::apply_scene_state_guard(
            smoke_scene, smoke_dets, &m_smoke);
        expect(smoke_modified && m_smoke.dense_smoke_occluded && !m_smoke.flashbang_whiteout &&
                   m_smoke.smoke_suppressed_count == 1 && smoke_dets.size() == 1 &&
                   smoke_dets[0].confidence == 0.78f,
               "浓烟盲区态必须抑制低置信框并完整保留高置信清晰敌人");

        // 6) 高方差灰墙场景（stddev > 16）：不得误触发浓烟守卫。
        cv::Mat high_var_gray(320, 320, CV_8UC3, cv::Scalar(100, 100, 100));
        cv::rectangle(high_var_gray, cv::Rect(0, 0, 160, 320), cv::Scalar(170, 170, 170), cv::FILLED);
        std::vector<Detection> wall_dets{{120.0f, 120.0f, 150.0f, 180.0f, 0.42f, 0}};
        detector::detail::SceneStateMetrics m_wall{};
        const bool wall_modified = runtime::detail::apply_scene_state_guard(
            high_var_gray, wall_dets, &m_wall);
        expect(!wall_modified && !m_wall.dense_smoke_occluded && wall_dets.size() == 1,
               "高方差正常灰墙场景不得误触发浓烟守卫");

        // 7) 火焰强光诊断比例统计（不误清空高置信检测）。
        cv::Mat molotov_scene(320, 320, CV_8UC3, cv::Scalar(30, 120, 235));
        std::vector<Detection> fire_dets{{140.0f, 140.0f, 180.0f, 210.0f, 0.75f, 0}};
        detector::detail::SceneStateMetrics m_fire{};
        const bool fire_modified = runtime::detail::apply_scene_state_guard(
            molotov_scene, fire_dets, &m_fire);
        expect(!fire_modified && !m_fire.flashbang_whiteout && !m_fire.dense_smoke_occluded &&
                   m_fire.molotov_glare_ratio > 0.90f &&
                   m_fire.molotov_glare_ratio >= detector::detail::kMolotovGlareLogThreshold &&
                   fire_dets.size() == 1,
               "火焰强光像素必须正确统计 molotov_glare_ratio 且不误抑制清晰目标");

        // 8) 浓烟盲区全低置信框被清空：smoke_suppressed_count 必须等于原数量。
        std::vector<Detection> all_low_smoke{
            {100.0f, 100.0f, 130.0f, 170.0f, 0.35f, 0},
            {180.0f, 100.0f, 210.0f, 170.0f, 0.49f, 2},
        };
        detector::detail::SceneStateMetrics m_smoke_all{};
        const bool smoke_all_modified = runtime::detail::apply_scene_state_guard(
            smoke_scene, all_low_smoke, &m_smoke_all);
        expect(smoke_all_modified && m_smoke_all.dense_smoke_occluded &&
                   m_smoke_all.smoke_suppressed_count == 2 && all_low_smoke.empty(),
               "浓烟盲区下全为低置信框时必须全部抑制并准确计数");
    }
    // 开镜十字线预处理修补与 SSG08/AWP 部位分流回归：
    {
        // 1) 未开镜背景帧：UNSCOPED，不产出修改副本
        cv::Mat unscoped(320, 320, CV_8UC3, cv::Scalar(120, 125, 130));
        cv::Mat repaired;
        const auto g_unscoped = detector::detail::evaluate_and_repair_scope_crosshair(unscoped, repaired);
        expect(g_unscoped.state == detector::detail::ScopeCrosshairState::UNSCOPED && repaired.empty(),
               "未开镜常规图像必须判为 UNSCOPED 且零拷贝");

        // 2) 清晰开镜黑十字：SCOPED_SHARP，工作副本十字暗带被插值消除，源图像严格零改动
        cv::Mat scoped_sharp = unscoped.clone();
        cv::line(scoped_sharp, cv::Point(0, 160), cv::Point(319, 160), cv::Scalar(0, 0, 0), 2);
        cv::line(scoped_sharp, cv::Point(160, 0), cv::Point(160, 319), cv::Scalar(0, 0, 0), 2);
        const cv::Mat sharp_before = scoped_sharp.clone();
        const auto g_sharp = detector::detail::evaluate_and_repair_scope_crosshair(scoped_sharp, repaired);
        expect(g_sharp.state == detector::detail::ScopeCrosshairState::SCOPED_SHARP &&
                   cv::norm(scoped_sharp, sharp_before, cv::NORM_INF) == 0.0 &&
                   !repaired.empty() && repaired.at<cv::Vec3b>(160, 160)[1] > 100,
               "清晰开镜黑十字必须判 SCOPED_SHARP 并仅在工作副本上消除中心黑线");

        // 3) 模糊开镜暗十字：SCOPED_BLURRY
        cv::Mat scoped_blurry = unscoped.clone();
        cv::line(scoped_blurry, cv::Point(0, 160), cv::Point(319, 160), cv::Scalar(48, 48, 48), 5);
        cv::line(scoped_blurry, cv::Point(160, 0), cv::Point(160, 319), cv::Scalar(48, 48, 48), 5);
        cv::Mat repaired_blur;
        const auto g_blur = detector::detail::evaluate_and_repair_scope_crosshair(scoped_blurry, repaired_blur);
        expect(g_blur.state == detector::detail::ScopeCrosshairState::SCOPED_BLURRY && !repaired_blur.empty(),
               "移动模糊开镜黑十字必须判为 SCOPED_BLURRY 供栓动狙击阻断提前走火");

        // 4) 亮墙背景细十字线（亮度 82 vs 侧翼 190）也必须识别并修补，且 SSG08/AWP 统一默认 BODY 上胸
        cv::Mat bright_scoped(320, 320, CV_8UC3, cv::Scalar(190, 190, 190));
        cv::line(bright_scoped, cv::Point(0, 160), cv::Point(319, 160), cv::Scalar(82, 82, 82), 1);
        cv::line(bright_scoped, cv::Point(160, 0), cv::Point(160, 319), cv::Scalar(82, 82, 82), 1);
        cv::Mat repaired_bright;
        const auto g_bright = detector::detail::evaluate_and_repair_scope_crosshair(bright_scoped, repaired_bright);
        expect(g_bright.state != detector::detail::ScopeCrosshairState::UNSCOPED &&
                   !repaired_bright.empty() && repaired_bright.at<cv::Vec3b>(160, 160)[1] > 175,
               "亮墙背景 NDI 细十字暗线（luma~82, drop>100）必须识别开镜并插值修补");

        runtime::detail::AimWeaponSessionGate session_gate;
        const auto now_tp = std::chrono::steady_clock::now();
        weapon::WeaponSnapshot ssg_snap;
        ssg_snap.valid = true;
        ssg_snap.identity_match = true;
        ssg_snap.source_epoch = 1;
        ssg_snap.control_safety_epoch = 1;
        ssg_snap.received_at = now_tp;
        ssg_snap.valid_until = now_tp + std::chrono::seconds(5);
        ssg_snap.status = weapon::Status::READY;
        ssg_snap.state = weapon::WeaponState::ACTIVE;
        ssg_snap.ammo_clip = 10;
        ssg_snap.canonical_id = "ssg08";
        ssg_snap.weapon_class = weapon::WeaponClass::SNIPER;
        const auto ssg_dec = session_gate.update(
            ssg_snap, true, source_context::disabled_focused_snapshot(), false, false, now_tp, false);
        expect(ssg_dec.allowed && !ssg_dec.is_headshot_sniper && ssg_dec.is_bolt_sniper,
               "SSG08 与 AWP 生产会话门统一走上胸狙击 (is_headshot_sniper=false)");

        runtime::detail::AimPartGate sniper_gate;
        AimConfig scfg;
        scfg.head_class_ids = {1};
        const std::vector<Detection> no_head;
        expect(sniper_gate.update(weapon::WeaponClass::SNIPER, false, no_head, 160, 160, scfg, 320, 320, {}, 1, ssg_dec.is_headshot_sniper) ==
                   AimFrame::PreferredPart::BODY,
               "SSG08 必须返回 PreferredPart::BODY 瞄准上胸");
        expect(sniper_gate.update(weapon::WeaponClass::SNIPER, false, no_head, 160, 160, scfg, 320, 320, {}, 1, false) ==
                   AimFrame::PreferredPart::BODY,
               "AWP/连狙保持 PreferredPart::BODY 瞄准上胸");
    }
    {
        // Rule D 回归：被更高分友军头（规则 A）压制的 >=0.72 假敌头不得免疫 Rule D。
        TeamFilterConfig tf;
        tf.enabled = true;
        tf.ct_class_ids = {0, 1};
        tf.t_class_ids = {2, 3};
        const std::vector<int> person_ids{0, 2};
        const std::vector<int> head_ids{1, 3};
        const std::vector<Detection> boxes{
            {100, 100, 160, 240, 0.50f, 0}, // 友军身体
            {100, 100, 160, 240, 0.65f, 2}, // 敌方身体（IoU=1.0，友军>=0.34且>=0.65x）
            {118, 102, 142, 130, 0.85f, 1}, // 友军头（更高分）
            {118, 102, 142, 130, 0.78f, 3}, // 被规则 A 压制的假敌头（>=0.72）
        };
        const auto filtered = runtime::detail::enemy_detections(
            boxes, tf, weapon::Team::CT, weapon::GamePhase::ACTIVE, true, person_ids, head_ids, false);
        expect(filtered.empty(),
               "Rule D 必须忽略已被规则 A 压制的假敌头并抑制重叠躯干误锁");
    }
    {
        // GSI × 场景守卫融合回归
        cv::Mat dark(320, 320, CV_8UC3, cv::Scalar(40, 40, 40));
        cv::Mat white(320, 320, CV_8UC3, cv::Scalar(252, 252, 252));
        cv::Mat gray_smoke(320, 320, CV_8UC3, cv::Scalar(140, 140, 140));
        const Detection low_box{100, 100, 140, 180, 0.40f, 2};
        const Detection high_box{180, 100, 220, 180, 0.82f, 2};

        std::vector<Detection> d1{high_box};
        detector::detail::GsiSceneHints flash_on{true, true, false, 220, 0, 0};
        runtime::detail::apply_scene_state_guard(dark, d1, nullptr, flash_on);
        expect(d1.empty(), "GSI flashed>=200 即使在暗画面下也必须清空检测框");

        std::vector<Detection> d2{high_box};
        detector::detail::GsiSceneHints flash_off{true, true, false, 0, 0, 0};
        runtime::detail::apply_scene_state_guard(white, d2, nullptr, flash_off);
        expect(d2.size() == 1, "GSI flashed==0 必须保护亮白墙/天空不被视觉白屏守卫误清");

        std::vector<Detection> d3{low_box, high_box};
        detector::detail::GsiSceneHints smoke_on{true, false, true, 0, 180, 0};
        runtime::detail::apply_scene_state_guard(dark, d3, nullptr, smoke_on);
        expect(d3.size() == 1 && d3[0].confidence == high_box.confidence,
               "GSI smoked>=150 必须抑制 <0.55 低置信框并保留高置信敌人");

        std::vector<Detection> d4{low_box, high_box};
        detector::detail::GsiSceneHints smoke_zero{true, false, true, 0, 0, 0};
        runtime::detail::apply_scene_state_guard(gray_smoke, d4, nullptr, smoke_zero);
        expect(d4.size() == 1 && d4[0].confidence == high_box.confidence,
               "GSI smoked==0 不得关闭烟外直视烟墙的视觉浓烟抑制");
    }
    expect(failures == 0, "Runtime/Aim 组装合同失败");
    return failures ? 1 : 0;
}
