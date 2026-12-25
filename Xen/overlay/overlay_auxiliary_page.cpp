#include "overlay/overlay_impl_internal.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include <misc/cpp/imgui_stdlib.h>

using namespace overlay::detail;

void Overlay::Impl::render_auxiliary_config(
        const RuntimeSnapshot& snapshot, AppConfig& app_config,
        bool can_edit, OverlayActions& actions) {
    begin_config_panel("movement_panel", "身法");
    auto& move = app_config.movement;
    const auto previous_movement = move;
    const char* movement_state = "已停止";
    switch (snapshot.movement.state) {
        case movement::State::STOPPED: movement_state = "已停止"; break;
        case movement::State::IDLE: movement_state = "等待身法触发"; break;
        case movement::State::WAITING_DIRECTION: movement_state = "等待单独按 A 或 D 选侧"; break;
        case movement::State::COOLDOWN: movement_state = "动作后保护中，忽略新触发"; break;
        case movement::State::DELAY: movement_state = "起跳后等待"; break;
        case movement::State::TURNING: movement_state = "转动中"; break;
        case movement::State::CTRL_PENDING: movement_state = "等待Ctrl完成"; break;
        case movement::State::CLEANING: movement_state = "释放接管中"; break;
        case movement::State::FAULT: movement_state = "输出故障"; break;
    }
    ImGui::TextWrapped("状态：%s；设备：%s", movement_state,
        snapshot.movement_available ? "可用" : "未就绪");
    ImGui::TextWrapped("开始 %llu / 完成 %llu / 取消 %llu；本次水平净计数 %d",
        static_cast<unsigned long long>(snapshot.movement.started),
        static_cast<unsigned long long>(snapshot.movement.completed),
        static_cast<unsigned long long>(snapshot.movement.canceled), snapshot.movement.sent_dx);
    if (!snapshot.movement.error.empty())
        ImGui::TextWrapped("%s", snapshot.movement.error.c_str());
    ImGui::TextWrapped("触发须与游戏跳跃绑定；旋转跳期间接管 W/A/D。");
    show_help_tooltip("两项可同时启用，须使用不同触发。触发键或滚轮方向须在游戏中绑定跳跃；这里不会修改游戏绑定。旋转跳由物理 A/D 选侧并锁定；动作期间临时屏蔽 W/A/D，结束后归还。");
    ImGui::TextWrapped("参数下次触发生效；关闭即结束动作并释放接管。");
    show_help_tooltip("运行中可调整，动作参数从下一次触发生效；关闭会结束当前动作并释放接管。");
    if (begin_form("movement_form", 126.0f)) {
        form_row("启用身法", "总开关默认关闭；两项分别启用和绑定。忙碌期间不重复排队；关闭时释放软件方向键并恢复 W/A/D 物理直通。");
        toggle_switch("##movement_enabled", &move.enabled);
        const auto action_settings = [&](bool spin) {
            ImGui::PushID(spin ? "spin" : "large");
            form_row(spin ? "旋转跳" : "Long Jump", "独立开关；旋转跳由物理 A 向左、D 向右选侧，可先按方向再触发；无方向或双按则等待。Long Jump每次固定先A向左，再D向右。程序自动转视角，无需甩鼠标。");
            toggle_switch("##enabled", spin ? &move.spin_enabled : &move.large_enabled);
            auto& trigger = spin ? move.spin_trigger : move.large_trigger;
            auto& key = spin ? move.spin_virtual_key : move.large_virtual_key;
            int selected = trigger == movement::Trigger::WHEEL_DOWN ? 0 :
                trigger == movement::Trigger::WHEEL_UP ? 1 : 2;
            const char* choices[]{"下滚轮", "上滚轮", "按键"};
            form_row("触发方式", "只监听物理输入；游戏须将同一按键或滚轮方向绑定跳跃。两项同时启用时不能占用相同触发。");
            if (ImGui::Combo("##trigger", &selected, choices, 3))
                trigger = selected == 0 ? movement::Trigger::WHEEL_DOWN :
                    selected == 1 ? movement::Trigger::WHEEL_UP : movement::Trigger::KEY;
            if (trigger == movement::Trigger::KEY) {
                form_row("虚拟键码", "使用字母、主键盘数字、F1–F12、方向/编辑键、修饰键或鼠标键的 Windows 虚拟键码；0 未绑定。暂不支持小键盘和标点，勿占用急停或其他功能键。");
                ImGui::InputInt("##key", &key, 1, 16);
            }
            form_row(spin ? "转角 / 度" : "每侧转角 / 度", "大于 0 且不超过 360 度；按转角 ÷（灵敏度 × m_yaw）换算，实际结果需核对。");
            ImGui::InputDouble("##angle", spin ? &move.spin_angle_degrees : &move.large_angle_degrees, 1.0, 5.0, "%.2f");
            form_row(spin ? "转动时长 / ms" : "每侧时长 / ms", "范围 1–5000 ms；Long Jump两侧各使用此时长。");
            ImGui::InputInt("##duration", spin ? &move.spin_duration_ms : &move.large_duration_ms, 1, 10);
            if (!spin) {
                form_row("定时点按 Left Ctrl", "默认开启；Long Jump 每次只短按一次 Left Ctrl。按触发接收时刻定时，不检测落地；后端不支持时拒绝本次 Long Jump。软件释放不会释放用户物理持有的 Ctrl。参数从下次动作生效。");
                toggle_switch("##ctrl_enabled", &move.large_ctrl_enabled);
                form_row("Ctrl 延迟 / ms", "默认650，范围0–2000ms；从本次触发接收时刻起计时，预计落地前按下，并非落地检测。约730ms滞空仅来自同条件录像；设备交接或发送耗时可能推迟实际输出。");
                ImGui::InputInt("##ctrl_delay", &move.large_ctrl_delay_ms, 10, 50);
                form_row("Ctrl 按住 / ms", "默认30，范围1–2000ms；从按下协议ACK完成后计时。两段转向结束先释放软件方向键，物理W/A/D仍屏蔽至Ctrl释放和清理；取消与急停释放软件Ctrl，故障时尝试清理，未确认则保留故障。下次动作生效。");
                ImGui::InputInt("##ctrl_hold", &move.large_ctrl_hold_ms, 1, 10);
            }
            ImGui::PopID();
        };
        action_settings(true);
        action_settings(false);
        form_row("动作后保护 / ms", "默认150，范围0–2000ms；从清理结束计时，期内滚轮/按键触发直接消耗，不排队；0关闭保护。");
        ImGui::InputInt("##movement_guard", &move.trigger_guard_ms, 10, 50);
        form_row("游戏灵敏度", "填写游戏中的 sensitivity，用于转角换算；必须大于零。镜头缩放或游戏输入设置变化时需调整。");
        ImGui::InputDouble("##movement_sensitivity", &move.sensitivity, 0.01, 0.1, "%.3f");
        ImGui::EndTable();
    }
    if (ImGui::CollapsingHeader("兼容设置##movement_compatibility")) {
        ImGui::TextWrapped("默认按正增量上滚、负增量下滚解释；兼容选项用于不同固件，未自动识别远控输入来源。");
        if (begin_form("movement_compatibility_form", 126.0f)) {
            form_row("触发后延时 / ms", "默认 0，范围 0–2000 ms；仅保留兼容调节，不代表观测到游戏起跳。");
            ImGui::InputInt("##movement_delay", &move.jump_delay_ms, 1, 10);
            form_row("m_yaw", "每鼠标计数的水平角度基数，默认 0.022；与游戏灵敏度相乘后换算转角，可调整标定。");
            ImGui::InputDouble("##movement_yaw", &move.yaw_degrees_per_count, 0.001, 0.01, "%.6f");
            form_row("输入报告形式", "累计坐标使用相邻报告差值；相对报告使用本次增量。NET 固件语义未自动校准，错误选择可能漏触发或重复识别。");
            int report = move.report_mode == movement::ReportMode::CUMULATIVE ? 0 : 1;
            const char* reports[]{"累计坐标", "相对增量"};
            if (ImGui::Combo("##movement_report", &report, reports, 2))
                move.report_mode = report == 0 ? movement::ReportMode::CUMULATIVE : movement::ReportMode::RELATIVE_DELTA;
            form_row("下滚方向为正", "开启表示正滚轮变化是下滚，关闭表示负变化是下滚；此项用于 monitor 输入，未声称与发送 API 方向一致。");
            toggle_switch("##movement_wheel_positive", &move.wheel_down_positive);
            ImGui::EndTable();
        }
    }
    show_help_tooltip("兼容参数只影响后续动作；需根据设备实际报告调整。");
    if (move.enabled && (!movement::valid_config(move) ||
        config::detail::movement_hotkeys_conflict(app_config))) {
        move = previous_movement;
        ImGui::TextWrapped("参数越界或触发与其他功能冲突，已保留上一次有效参数。");
    }
    end_config_panel();
    ImGui::TextWrapped("其他辅助参数停止运行后可编辑并保存；下次启动生效。");
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    begin_config_panel("auto_stop_panel", app_config.auto_stop.experimental_hud_model ? "自动急停（HUD动态制动）" : "自动急停（H40对照）");
    const char* status = "已关闭";
    switch (snapshot.auto_stop.status) {
        case AutoStopStatus::DISABLED: status = "已关闭"; break;
        case AutoStopStatus::UNSUPPORTED_BACKEND: status = "需要 KMBOX NET"; break;
        case AutoStopStatus::UNBOUND: status = "未绑定允许键"; break;
        case AutoStopStatus::AWAITING_VALIDATION: status = "待设备与制动验证"; break;
        case AutoStopStatus::PAUSED: status = "已暂停"; break;
        case AutoStopStatus::READY: status = "待命"; break;
        case AutoStopStatus::WAITING_INPUT: status = "等待有效输入"; break;
        case AutoStopStatus::MASKED: status = "保持中（未制动）"; break;
        case AutoStopStatus::BRAKING: status = "制动中"; break;
        case AutoStopStatus::ESTIMATED: status = "制动预计完成"; break;
        case AutoStopStatus::CANCELED: status = "已取消"; break;
        case AutoStopStatus::FAULT: status = "输出故障"; break;
    }
    if (snapshot.auto_stop.cycle_moving && snapshot.auto_stop.status != AutoStopStatus::FAULT &&
        snapshot.auto_stop.status != AutoStopStatus::PAUSED) status = "移动中，等待下一轮";
    ImGui::TextWrapped("会话：%s", status);
    if (snapshot.state == RuntimeState::RUNNING && snapshot.auto_stop.independent_trigger_enabled &&
        snapshot.auto_stop.status != AutoStopStatus::FAULT && snapshot.auto_stop.status != AutoStopStatus::PAUSED &&
        snapshot.auto_stop.block_reason != AutoStopBlockReason::NONE)
        ImGui::TextWrapped("当前条件：%s", AutoStopBlockReasonName(snapshot.auto_stop.block_reason));
    if (snapshot.auto_stop.cleanup_unknown)
        ImGui::TextWrapped("按键释放未确认，请检查设备连接。");
    if (snapshot.auto_stop.status == AutoStopStatus::FAULT)
        ImGui::TextWrapped("检查设备后停止并重新启动。");
    if (snapshot.auto_stop.speed_shadow_enabled)
        ImGui::TextWrapped("速度影子：%s，模式%s，速度 %.1f / 只读阈值 %d u/s，would_allow=%s；用于 HUD 制动与标定开火前复核，不代表实际停稳。",
            snapshot.auto_stop.speed_shadow_model_valid ? "有效" : "无效",
            snapshot.auto_stop.speed_shadow_mode_stable ? "稳定" : "过渡/未同步",
            snapshot.auto_stop.speed_shadow_horizontal_speed,
            snapshot.auto_stop.speed_shadow_accurate_speed,
            snapshot.auto_stop.speed_shadow_would_allow ? "是" : "否");
    ImGui::Separator();
    ImGui::BeginDisabled(!can_edit);
    const auto key_active = current_virtual_key_state();
    if (can_edit) process_hotkey_capture(app_config, actions, key_active);
    if (begin_form("auto_stop_form", 126.0f)) {
        form_row("启用自动急停", "启用持键急停与松方向键急停，仅支持 KMBOX NET。");
        ImGui::BeginDisabled(app_config.mouse.backend != MouseBackend::KMBOX_NET &&
                             !app_config.auto_stop.enabled);
        toggle_switch("##auto_stop_enabled", &app_config.auto_stop.enabled);
        ImGui::EndDisabled();
        form_row("移动点射循环", "联动开启扳机点射、估计急停与 GSI，共用允许键；保存不会启动输出。");
        if (toggle_switch("##auxiliary_cycle", &app_config.auto_stop.cycle_enabled) && app_config.auto_stop.cycle_enabled) {
            app_config.auto_stop.enabled = true;
            app_config.trigger.enabled = app_config.trigger.fire_enabled = true;
            app_config.trigger.require_stop = app_config.trigger.allow_estimated_stop = true;
            app_config.trigger.fire_mode = TriggerFireMode::SINGLE;
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
            app_config.gsi.enabled = true;
        }
        form_row("纠正时序循环（实验）", "按“首移→首停反向脉冲→首停归零等待→循环横移→循环反向→循环归零等待”固定相位调度，并按武器 accurate_tap_interval_ms 卡住相邻点射；默认关闭。关闭本开关或点“恢复旧站桩模式”即回退旧站桩/既有循环，不改动 End、失焦、清理未知与输入释放防线。");
        if (toggle_switch("##corrected_cycle_timing", &app_config.auto_stop.corrected_cycle_timing) &&
            app_config.auto_stop.corrected_cycle_timing) {
            app_config.auto_stop.enabled = app_config.auto_stop.cycle_enabled = true;
            app_config.trigger.enabled = app_config.trigger.fire_enabled = true;
            app_config.trigger.require_stop = app_config.trigger.allow_estimated_stop = true;
            app_config.trigger.fire_mode = TriggerFireMode::SINGLE;
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
            app_config.gsi.enabled = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("恢复旧站桩模式")) {
            app_config.auto_stop.corrected_cycle_timing = false;
            app_config.auto_stop.cycle_enabled = false;
        }
        show_help_tooltip("一键关闭纠正时序与移动点射循环，回到旧站桩触发/急停联动；不修改其他安全开关。");
        if (app_config.auto_stop.corrected_cycle_timing) {
            form_row("每武器时序资料（可选）", "JSON文件，按武器canonical_id提供a/d方向六段毫秒覆盖；留空仅使用下方通用与A/D档。文件格式与异常会在启动时校验，损坏阻断启动。");
            ImGui::InputText("##auto_stop_cycle_file", &app_config.auto_stop_cycle_file);
            static int cycle_profile_choice = 0;
            form_row("当前编辑的时序档", "通用档用于未覆盖方向；勾选A/D覆盖后该方向优先于通用档，但每武器资料中的对应方向仍最优先。");
            ImGui::RadioButton("通用", &cycle_profile_choice, 0); ImGui::SameLine();
            ImGui::RadioButton("A向", &cycle_profile_choice, 1); ImGui::SameLine();
            ImGui::RadioButton("D向", &cycle_profile_choice, 2);
            AutoStopCycleTiming* timing = cycle_profile_choice == 1 ? &app_config.auto_stop.cycle_timing_a :
                cycle_profile_choice == 2 ? &app_config.auto_stop.cycle_timing_d : &app_config.auto_stop.cycle_timing;
            if (cycle_profile_choice == 1) {
                form_row("启用A向覆盖", "使用A向六段参数替代通用档；跨武器未单独提供A向资料时生效。");
                toggle_switch("##cycle_use_direction_a", &app_config.auto_stop.cycle_use_direction_a);
            } else if (cycle_profile_choice == 2) {
                form_row("启用D向覆盖", "使用D向六段参数替代通用档；跨武器未单独提供D向资料时生效。");
                toggle_switch("##cycle_use_direction_d", &app_config.auto_stop.cycle_use_direction_d);
            }
            form_row("首移 / ms", "首发UP确认并归还横移后，先保持真实方向键的时长；0–800 ms。");
            slider_int_control("cycle_first_move", &timing->first_move_ms, 0, 800);
            form_row("首停反向脉冲 / ms", "首移结束后输出相反方向键的保持时长；0–250 ms。");
            slider_int_control("cycle_first_counter", &timing->first_counter_ms, 0, 250);
            form_row("首停归零等待 / ms", "首停反向归零后至估计完成的等待；0–400 ms。");
            slider_int_control("cycle_first_delay", &timing->first_delay_ms, 0, 400);
            form_row("循环横移 / ms", "后续每发UP确认归还后，保持真实方向键的时长；0–200 ms。");
            slider_int_control("cycle_move", &timing->cycle_move_ms, 0, 200);
            form_row("循环反向脉冲 / ms", "循环横移结束后输出相反方向键的保持时长；0–250 ms。");
            slider_int_control("cycle_counter", &timing->cycle_counter_ms, 0, 250);
            form_row("射后恢复等待 / ms", "点射释放后保持归零，再归还横移。范围 0–700 ms，0 表示立即归还。");
            slider_int_control("cycle_recovery", &timing->recovery_wait_ms, 0, kMaxCycleRecoveryWaitMs);
            form_row("循环归零等待 / ms", "反向归零后的等待。");
            slider_int_control("cycle_delay", &timing->cycle_delay_ms, 0, 400);
            if (snapshot.auto_stop.cycle_phase != AutoStopCyclePhase::NONE)
                ImGui::Text("纠正循环相位=%s，横移%d / 反向%d / 等待%d ms，最近迟到%d ms",
                    AutoStopCyclePhaseName(snapshot.auto_stop.cycle_phase),
                    snapshot.auto_stop.cycle_move_ms, snapshot.auto_stop.cycle_counter_ms,
                    snapshot.auto_stop.cycle_wait_ms,
                    static_cast<int>(snapshot.auto_stop.cycle_last_overrun_ns / 1000000));
        }
        form_row("GSI自动识别", "读取当前武器状态；源端连接在设置页配置。");
        toggle_switch("##auxiliary_gsi_enabled", &app_config.gsi.enabled);
        const int key = app_config.auto_stop.activation_virtual_key;
        render_hotkey_row("允许键（按住）", "##auto_stop_activation_key",
            "可与瞄准、扳机共用；不能绑定 WASD、运行启停或安全急停键。Esc 清空。",
            HotkeyBindingTarget::AUTO_STOP,
            key == 0 ? std::vector<int>{} : std::vector<int>{key}, key_active);
        if (app_config.auto_stop.cycle_enabled)
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
        render_hotkey_row("释放急停按键", "##auto_stop_release_keys",
            "任意一键取消接管；可追加多个键，Esc 清空。不能绑定 WASD 或允许键。",
            HotkeyBindingTarget::AUTO_STOP_RELEASE,
            app_config.auto_stop.release_virtual_keys, key_active);
        form_row("反向保持 / ms", "从反向按下确认起算；默认 40 ms。");
        ImGui::BeginDisabled(app_config.auto_stop.experimental_hud_model);
        slider_int_control("auto_stop_counter_hold", &app_config.auto_stop.counter_hold_ms, 1, 200);
        ImGui::EndDisabled();
        if (app_config.auto_stop.experimental_hud_model)
            show_help_tooltip("HUD参考实验按输入模型逐轴计算制动时长，此固定参数不参与实验制动。");
        form_row("反向释放后等待 / ms", "从反向释放确认起算；默认 18 ms，仅表示预计完成。");
        slider_int_control("auto_stop_after_release", &app_config.auto_stop.shot_after_release_ms, 0, 200);
        form_row("速度影子", "仅在 HUD 制动路径估算运动速度。单独启用只作显示。扳机复核和 AK 横移标定使用此模型，失信时不能提前松开。");
        ImGui::BeginDisabled(!app_config.auto_stop.experimental_hud_model);
        toggle_switch("##calibrated_speed_shadow", &app_config.auto_stop.calibrated_speed_shadow);
        ImGui::EndDisabled();
        form_row("AK-47 横移稳定速度", "填入私人训练场测得的稳定速度（u/s），实际制动目标减 5。仅目标触发的普通单轴 A/D 横移，需启用 HUD 和速度影子；人工松开方向键仍走旧时序。启用扳机时还需等待急停；仅标定提前释放的请求会在开火前复核速度，影子失效、落后于当前输入或超过本次目标即拒绝。保存并重启运行后生效。");
        auto& stable = app_config.auto_stop.ak47_stable_speed;
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputInt("##ak47_stable_speed", &stable, 0, 0);
        ImGui::SameLine();
        if (ImGui::Button("恢复旧制动")) stable = 0;
        show_help_tooltip("设为 0，恢复原 0.08 归一化制动裕度，保留已有扳机和安全设置。");
        if (snapshot.auto_stop.ak47_target_speed > 0)
            ImGui::Text("本次目标 %d u/s，已采用%s", snapshot.auto_stop.ak47_target_speed,
                snapshot.auto_stop.ak47_threshold_used ? "是" : "否");
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    if (!hotkey_capture_message.empty()) {
        ImGui::TextWrapped("%s", hotkey_capture_message.c_str());
    }
    if (app_config.mouse.backend != MouseBackend::KMBOX_NET) {
        ImGui::TextWrapped("需要 KMBOX NET；当前后端不可启用自动急停。");
    }
    const bool paused = snapshot.auto_stop.status == AutoStopStatus::PAUSED;
    ImGui::BeginDisabled(snapshot.state != RuntimeState::RUNNING ||
                         !app_config.auto_stop.enabled);
    if (ImGui::Button(paused ? "恢复本次会话" : "暂停本次会话")) {
        actions.runtime_intents.push_back(
            {RuntimeIntentType::SET_AUTO_STOP_PAUSED, !paused});
    }
    ImGui::EndDisabled();
    show_help_tooltip("暂停会释放当前接管；恢复仅接受新请求。");
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_trigger_config(snapshot, app_config, can_edit, key_active);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    begin_config_panel("recoil_panel", "自动压枪");
    recoil_panel.render(snapshot, app_config, can_edit);
    end_config_panel();
}

void Overlay::Impl::render_trigger_config(
        const RuntimeSnapshot& snapshot, AppConfig& app_config,
        bool can_edit, const std::array<bool, 256>& key_active) {
    auto& trigger = app_config.trigger;
    begin_config_panel("trigger_panel", "自动扳机");
    ImGui::TextWrapped("按目标范围与 GSI 武器资料点射；检测框不保证命中。");
    show_help_tooltip("准星进入有效头部或人体检测框的设定范围即判断开火；100%覆盖完整目标框，按共享GSI武器资料点射。检测框不保证弹道命中。");
    ImGui::BeginDisabled(!can_edit);
    if (begin_form("trigger_form", 150.0f)) {
        form_row("启用自动扳机", "默认关闭；启用后需全局武装、按住绑定键、健康输入与有效图像（若已启用源端焦点则须游戏在前台）。启用GSI时还需有效武器上下文；正常切枪、换弹和空弹暂停旧会话，持键可在重新核验后恢复；失焦、输入异常或GSI信任中断仍须松键再按下。仅支持 KMBOX NET。");
        ImGui::BeginDisabled(app_config.mouse.backend != MouseBackend::KMBOX_NET && !trigger.enabled);
        toggle_switch("##trigger_enabled", &trigger.enabled);
        ImGui::EndDisabled();
        render_hotkey_row("开火许可（按住）", "##trigger_hold_key",
            "可以与瞄准键或自动急停快捷键共用；禁止左键、WASD、安全急停和运行启停键。安全中断或重新启动后须先松开再按下；正常武器状态恢复不要求松键。Esc 清空。",
            HotkeyBindingTarget::TRIGGER,
            trigger.hold_virtual_key == 0 ? std::vector<int>{} : std::vector<int>{trigger.hold_virtual_key}, key_active);
        form_row("移动急停联动", "按住移动键或存在制动事务时等待急停完成；无WASD且无制动事务时直接按目标范围判断，不等待停稳资格。");
        if (toggle_switch("##trigger_require_stop", &trigger.require_stop) && trigger.require_stop)
            trigger.allow_estimated_stop = true;
        form_row("校准速度门禁（P4-C）", "默认关闭；启用后自动扳机开火还要求当前 HUD 速度影子模型有效且预测水平速度不高于武器 34% 阈值。保留全部现有停止/安全门；必须同时启用 HUD 急停和 calibrated_speed_shadow。模型失效、Shift/Ctrl 过渡、未知武器或状态不同步时拒绝开火；不是真实停稳证据。");
        toggle_switch("##trigger_calibrated_speed_allow", &trigger.calibrated_speed_allow);
        if (trigger.calibrated_speed_allow &&
            (!app_config.auto_stop.enabled || !app_config.auto_stop.experimental_hud_model ||
             !app_config.auto_stop.calibrated_speed_shadow))
            ImGui::TextWrapped("P4-C 需要同时启用自动急停、HUD 急停和 calibrated_speed_shadow；当前依赖未满足，保存会被拒绝。");
        form_row("发弹周期实测表", "共享九把武器 accurate_tap_interval_ms 来源；默认 assets/weapon_fire_intervals.json，缺失时使用内置同源实测值，自定义路径不存在或损坏会阻止启动。保存并重启后生效。");
        ImGui::InputText("##weapon_fire_intervals_file", &app_config.weapon_fire_intervals_file);
        form_row("触发范围 / %", "以检测框中心等比缩小宽高，100%为完整目标框；1%到100%，只允许框内触发。随机时序关闭时不追加首发等待，急停联动与有效输入条件仍须满足。停止运行后修改生效。");
        slider_float_control("trigger_range", &trigger.range_percent, 1.0f, 100.0f, "%.0f");
        form_row("随机开火时序", "默认关闭；仅影响自动左键：开火条件满足后随机等待45–65毫秒；释放确认后到下一次按下至少等待120–180毫秒。加入不超过±15毫秒的随机抖动，最终仍在各自区间内。按住时长不变，实际开火仍受目标、武器和急停条件限制；松开许可键、End或故障立即取消等待，不延迟安全释放。停止运行后修改生效。");
        toggle_switch("##trigger_random_timing", &trigger.random_timing_enabled);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    if (trigger.require_stop) ImGui::TextWrapped(
        "移动急停联动：移动或制动期间等待急停完成；无WASD且无制动事务时不等待停稳资格。急停完成是时序估计，组合效果需前台复测。");
    if (!trigger.fire_enabled) ImGui::TextWrapped("开枪已关闭：仅调试检测与联动，不发送自动扳机按下。");
    const char* reason = "待命";
    switch (snapshot.trigger.reason) {
        case TriggerReason::NONE: reason = "当前条件满足"; break;
        case TriggerReason::DISABLED: reason = "已关闭"; break;
        case TriggerReason::FIRE_DISABLED: reason = "条件满足，开枪开关已关闭"; break;
        case TriggerReason::SPEED_GATE: reason = "校准速度门禁未放行（模型无效、过渡或超过阈值）"; break;
        case TriggerReason::INVALID_CONFIG: reason = "配置无效"; break;
        case TriggerReason::WAIT_RELEASE: reason = "请先松开许可键再按下"; break;
        case TriggerReason::PERMISSION:
            switch (snapshot.trigger.permission_block) {
            case TriggerPermissionBlock::INPUT_UNHEALTHY: reason = "KMBOX 输入监听未就绪或失联"; break;
            case TriggerPermissionBlock::NOT_FOCUSED:
                reason = "焦点会话未就绪或已变化，请松开许可键再按下";
                break;
            case TriggerPermissionBlock::NOT_ARMED: reason = "输出许可未满足，请检查允许输出与全局武装"; break;
            case TriggerPermissionBlock::MANUAL_FIRE: reason = "正在手动射击，自动扳机待命"; break;
            default: reason = "输入、焦点或武装许可未满足"; break;
            }
            break;
        case TriggerReason::INVALID_OBSERVATION: reason = "图像版本或坐标无效"; break;
        case TriggerReason::TIMING_UNAVAILABLE: reason = "缺少有效源图像时序"; break;
        case TriggerReason::STALE: reason = "图像已过期"; break;
        case TriggerReason::NO_CANDIDATE: reason = "准星未进入有效内域"; break;
        case TriggerReason::TARGET_CHANGED: reason = "目标改变，重新计时"; break;
        case TriggerReason::DELAY: reason = "等待连续命中时间"; break;
        case TriggerReason::COOLDOWN: reason = "等待再次按下间隔"; break;
        case TriggerReason::WAIT_NEW_FRAME: reason = "等待新图像"; break;
        case TriggerReason::STOP_UNVERIFIED: reason = "等待移动急停完成"; break;
        case TriggerReason::STOP_EXPIRED: reason = "停稳资格或制动期限已失效"; break;
        case TriggerReason::COMMAND_PENDING: reason = "等待设备回执"; break;
        case TriggerReason::RELEASED: reason = "已发起释放或等待按下"; break;
        case TriggerReason::UNKNOWN_RECEIPT: reason = "设备结果未知，检查释放状态"; break;
        case TriggerReason::CANCELED: reason = "已取消"; break;
        case TriggerReason::COUNTER_EXHAUSTED: reason = "会话序号耗尽，需重新启动"; break;
        case TriggerReason::CONTEXT_CHANGED: reason = "武器上下文已改变，重新核验会话；安全中断后须松键再按下"; break;
        case TriggerReason::CONTEXT_UNAVAILABLE: reason = "等待有效武器上下文；正常换弹或切枪可在持键下恢复，安全中断后须松键再按下"; break;
    }
    ImGui::TextWrapped("扳机会话：%s",
        trigger_session_status(snapshot.trigger, reason));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::Text("实时原因：%s", reason);
        ImGui::TextUnformatted("待命摘要合并等待许可与等待目标；不表示已经满足开火条件。");
        ImGui::EndTooltip();
    }
    if (snapshot.trigger.button_may_be_down) ImGui::TextWrapped("软件左键可能仍按下；以释放回执与设备实际状态为准。");
    if (snapshot.trigger.faulted) ImGui::TextWrapped("故障已锁存；完成设备清理并停止会话后再启动。");
    end_config_panel();
}

void Overlay::Impl::render_trigger_debug(AppConfig& app_config, bool can_edit) {
    auto& trigger = app_config.trigger;
    ImGui::TextWrapped("扳机功能在辅助页配置；此处停止运行后修改诊断设置。");
    show_help_tooltip("生产扳机的启用、许可键、触发范围与移动急停联动在辅助页设置；此处调整诊断开关和筛选条件，停止 Runtime 后修改并保存，下次启动生效。");
    ImGui::TextWrapped("先查看实时阻断原因。关闭开枪仍可能执行已启用的急停。");
    show_help_tooltip("定位顺序：查看辅助页实时阻断原因 → 检查源端焦点、GSI 武器状态与目标范围 → 必要时关闭“允许开枪”观察检测及急停联动。关闭开枪仍可能执行已启用的急停。");
    ImGui::BeginDisabled(!can_edit);
    if (begin_form("trigger_debug_form", 150.0f)) {
        form_row("允许开枪", "关闭后保留目标检测、资格判断和急停联动调试，不发送自动扳机左键按下；不会阻止你手动开枪。停止运行后修改，下次启动生效。");
        toggle_switch("##trigger_fire_enabled", &trigger.fire_enabled);
        form_row("通用类别（可选）", "仅将明确添加的模型类别纳入通用内域；不得与头部或人体类别重复，空列表不会默认接受全部类别。");
        ImGui::SetNextItemWidth(80);
        ImGui::InputInt("##trigger_general_class", &trigger_general_class, 0, 0);
        ImGui::SameLine();
        if (ImGui::Button("添加类别")) {
            const auto contains = [&](const std::vector<int>& ids) { return std::find(ids.begin(), ids.end(), trigger_general_class) != ids.end(); };
            if (trigger_general_class < 0 || contains(app_config.aim.person_class_ids) || contains(app_config.aim.head_class_ids) || contains(trigger.general_class_ids))
                hotkey_capture_message = "通用类别必须非负且不与已有头部、人体或通用类别重复";
            else trigger.general_class_ids.push_back(trigger_general_class);
        }
        for (std::size_t i = 0; i < trigger.general_class_ids.size(); ++i) {
            ImGui::Text("类别 %d", trigger.general_class_ids[i]); ImGui::SameLine(); ImGui::PushID(static_cast<int>(i));
            const bool remove = ImGui::SmallButton("移除"); ImGui::PopID();
            if (remove) { trigger.general_class_ids.erase(trigger.general_class_ids.begin() + i); break; }
        }
        form_row("通用内域宽 / %", "只作用于上方显式通用类别；空类别列表时无效，不改变头部或人体内域。");
        slider_float_control("trigger_general_width", &trigger.general_width_percent, 1.0f, 100.0f, "%.0f");
        form_row("通用内域高 / %", "通用检测框中央矩形的高占比，另受触发范围比例约束，不能从未知类别推断头身身份。");
        slider_float_control("trigger_general_height", &trigger.general_height_percent, 1.0f, 100.0f, "%.0f");
        form_row("最低置信度", "在检测器过滤后进一步筛选；不能恢复已被检测器剔除的框。类别映射沿用瞄准页的模型类别设置。");
        slider_float_control("trigger_confidence", &trigger.min_confidence, 0.0f, 1.0f, "%.2f");
        form_row("图像有效期 / ms", "源图像年龄加时钟不确定性必须小于此值；无图也按原期限释放，重复读取旧帧不会续期。");
        slider_int_control("trigger_age", &trigger.max_observation_age_ms, 1, 5000);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
}

void Overlay::Impl::render_debug(
        const RuntimeSnapshot& snapshot, AppConfig& app_config,
        bool can_edit, OverlayActions& actions,
        const debug_session::Snapshot* debug_snapshot) {
    debug_panel.render_status(debug_snapshot, actions);
    ImGui::BeginDisabled(!can_edit || (debug_snapshot && debug_snapshot->busy));
    const auto key_active = current_virtual_key_state();
    if (can_edit) process_hotkey_capture(app_config, actions, key_active);
    if (begin_form("debug_hotkey_form", 150.0f)) {
        form_row("启用测试快捷键", "这是快捷键路径的物理输出许可；保存配置后生效。仍需先准备测试模板，忙碌时不排队，按住不循环，释放后才能再次按下。");
        toggle_switch("##debug_test_enabled", &app_config.keyboard.debug_test_enabled);
        render_hotkey_row("测试键（按下）", "##debug_test_keys",
            "沿用现有按键绑定：按下追加、Esc清空。本机或已连接后端键均可捕获；拒绝左键、WASD及其他功能冲突。保存配置后生效。",
            HotkeyBindingTarget::DEBUG_TEST, app_config.keyboard.debug_test_virtual_keys, key_active);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::TextWrapped("停止运行后测试，每次执行一组；身法编排与道具测试各自启用，F11只执行最后明确启用的页面。");
    ImGui::TextDisabled("准备与重复测试说明");
    show_help_tooltip("身法编排或道具测试明确启用后，F11使用该页最新有效草稿；浏览另一页不会接管，启用另一页才切换。标定与采集新弹道每组都需重新准备；已有弹道验证、急停和射击节奏可按模板重复，编辑后需重新准备。切换设备、启动 Runtime 或急停会撤销测试许可，无自动循环。生产组合效果在辅助页配置后单独验收。");
    if (!hotkey_capture_message.empty()) ImGui::TextWrapped("%s", hotkey_capture_message.c_str());
    if (!ImGui::BeginTabBar("debug_tabs")) return;
    if (ImGui::BeginTabItem("身法编排")) {
        movement_panel.render(app_config, debug_snapshot, actions);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("道具测试")) {
        ImGui::PushID("grenade_test");
        ImGui::BeginDisabled(!can_edit || (debug_snapshot && debug_snapshot->busy));
        if (ImGui::Button("启用道具上/下/左三键")) {
            if (config::detail::enable_grenade_assist_hotkeys(app_config, true, hotkey_capture_message))
                hotkey_capture_message = "已设置上键对齐、下键投掷、左键取消；主机OBS插件右键呼出道具菜单。保存配置后生效。";
        }
        show_help_tooltip("一次设置方向区上键对齐、下键投掷、左键取消；主机OBS插件负责右键菜单、站位和瞄点参考。与其他已启用功能冲突时整组拒绝，不覆盖其他功能。保存后生效，不立即对齐或投掷。");
        if (begin_form("grenade_hotkey_form", 150.0f)) {
            form_row("启用当前绑定", "只启停上/下/左三个道具绑定，不重设自定义数字区绑定。主机OBS菜单独立处理右键；保存后生效，禁用不会执行动作。");
            bool enabled = app_config.keyboard.grenade_assist_enabled;
            if (toggle_switch("##grenade_assist_enabled", &enabled)) {
                if (!enabled) app_config.keyboard.grenade_assist_enabled = false;
                else if (config::detail::enable_grenade_assist_hotkeys(app_config, false, hotkey_capture_message))
                    hotkey_capture_message = "已启用当前道具按键布局；保存配置后生效。";
            }
            render_hotkey_row("自动对齐（按下）", "##grenade_align_keys",
                "启用道具辅助后，按下启动已选方案的画面对齐；不会自动走位或投掷。默认方向区上键，可捕获后端数字区8；按住不循环，故障恢复先释放，Esc清空。",
                HotkeyBindingTarget::GRENADE_ALIGN, app_config.keyboard.grenade_align_virtual_keys, key_active);
            render_hotkey_row("拉环投掷（按住/松开）", "##grenade_throw_keys",
                "启用道具辅助且当前方案已对齐时，按住下键立即进入拉环动作并保持，松开下键才执行后续投掷动作；只要不松开就不触发后续动作。不再等待下键画面复核；中途按左键或End可取消并释放。默认方向区下键，可捕获后端数字区2；Esc清空。",
                HotkeyBindingTarget::GRENADE_THROW, app_config.keyboard.grenade_throw_virtual_keys, key_active);
            render_hotkey_row("取消道具（按下）", "##grenade_cancel_keys",
                "取消当前对齐或投掷并清理本轮输入。默认方向区左键，可捕获后端数字区4；不替换End全局急停，Esc清空。",
                HotkeyBindingTarget::GRENADE_CANCEL, app_config.keyboard.grenade_cancel_virtual_keys, key_active);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        grenade_panel.render(app_config, debug_snapshot, actions);
        ImGui::PopID();
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("急停测试")) {
        debug_panel.render_counterpulse(app_config, debug_snapshot, actions);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("人工录制与回看")) {
        input_training_panel.render(snapshot.training, actions);
        debug_panel.render_manual(debug_snapshot, actions);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("射击节奏")) {
        debug_panel.render_fire(app_config, debug_snapshot, actions);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("扳机调试")) {
        render_trigger_debug(app_config, can_edit);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("弹道工具")) {
        recoil_panel.render_tools(snapshot, app_config, can_edit, actions, debug_snapshot);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("运行诊断")) {
        ImGui::TextWrapped("当前 Runtime 状态；调试任务报告另列。");
        show_help_tooltip("以下急停与压枪状态来自当前 Runtime；最近调试任务报告另列。先核对实际运行策略和阻断原因，再结合本次报告及人工观察判断。");
        ImGui::Text("Runtime 急停策略：%s", snapshot.state == RuntimeState::RUNNING ?
            (snapshot.auto_stop.experimental_hud_model ? "HUD 动态制动（输入模型估计）" : "固定时长制动（时序估计）") : "Runtime 未运行");
        ImGui::TextWrapped("预计完成和释放回执只表示软件执行状态；HUD 模型阈内也不等于游戏实际停稳。");
        ImGui::Text("请求 %llu | 预计完成 %llu | 取消 %llu",
            static_cast<unsigned long long>(snapshot.auto_stop.requests),
            static_cast<unsigned long long>(snapshot.auto_stop.completed),
            static_cast<unsigned long long>(snapshot.auto_stop.canceled));
        ImGui::Text("清理尝试 %llu | 未确认 %llu",
            static_cast<unsigned long long>(snapshot.auto_stop.cleanup_attempts),
            static_cast<unsigned long long>(snapshot.auto_stop.cleanup_failures));
        if (snapshot.auto_stop.rescue_attempts) {
            ImGui::Text("按键救援 %llu | 释放确认 %llu | 失败 %llu",
                static_cast<unsigned long long>(snapshot.auto_stop.rescue_attempts),
                static_cast<unsigned long long>(snapshot.auto_stop.rescue_succeeded),
                static_cast<unsigned long long>(snapshot.auto_stop.rescue_failed));
            if (snapshot.auto_stop.status == AutoStopStatus::FAULT)
                ImGui::TextWrapped("故障锁存仍保留；清理确认只表示急停按键已归还，检查后停止并重新启动。");
        }
        debug_panel.render_results(debug_snapshot);
        recoil_panel.render_diagnostics(snapshot);
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
}
