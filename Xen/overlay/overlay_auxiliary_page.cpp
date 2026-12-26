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
    const auto key_active = current_virtual_key_state();
    if (can_edit) process_hotkey_capture(app_config, actions, key_active);
    ImGui::TextWrapped("停止运行后可编辑并保存；关闭自动扳机或自动急停时将自动联动解除依赖开关。");
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    render_trigger_config(snapshot, app_config, can_edit, key_active);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    begin_config_panel("auto_stop_panel", "自动急停");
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
    if (snapshot.auto_stop.cleanup_unknown)
        ImGui::TextWrapped("按键释放未确认，请检查设备连接。");
    ImGui::Separator();
    ImGui::BeginDisabled(!can_edit);
    if (begin_form("auto_stop_form", 126.0f)) {
        form_row("启用自动急停", "启用持键急停与松方向键急停，仅支持 KMBOX NET；关闭时自动关闭依赖它的循环与门禁。");
        ImGui::BeginDisabled(app_config.mouse.backend != MouseBackend::KMBOX_NET &&
                             !app_config.auto_stop.enabled);
        if (toggle_switch("##auto_stop_enabled", &app_config.auto_stop.enabled) && !app_config.auto_stop.enabled) {
            app_config.auto_stop.cycle_enabled = false;
            app_config.auto_stop.corrected_cycle_timing = false;
            app_config.auto_stop.ak47_stable_speed = 0;
            app_config.trigger.require_stop = false;
            app_config.trigger.calibrated_speed_allow = false;
        }
        ImGui::EndDisabled();
        form_row("移动点射循环", "联动开启扳机点射、估计急停与 GSI，共用允许键。");
        if (toggle_switch("##auxiliary_cycle", &app_config.auto_stop.cycle_enabled)) {
            if (app_config.auto_stop.cycle_enabled) {
                app_config.auto_stop.enabled = true;
                app_config.trigger.enabled = app_config.trigger.fire_enabled = true;
                app_config.trigger.require_stop = app_config.trigger.allow_estimated_stop = true;
                app_config.trigger.fire_mode = TriggerFireMode::SINGLE;
                app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
                app_config.gsi.enabled = true;
            } else {
                app_config.auto_stop.corrected_cycle_timing = false;
            }
        }
        const int key = app_config.auto_stop.activation_virtual_key;
        render_hotkey_row("允许键（按住）", "##auto_stop_activation_key",
            "可与瞄准、扳机共用；Esc 清空。",
            HotkeyBindingTarget::AUTO_STOP,
            key == 0 ? std::vector<int>{} : std::vector<int>{key}, key_active);
        if (app_config.auto_stop.cycle_enabled)
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
        render_hotkey_row("释放急停按键", "##auto_stop_release_keys",
            "任意一键取消接管；Esc 清空。",
            HotkeyBindingTarget::AUTO_STOP_RELEASE,
            app_config.auto_stop.release_virtual_keys, key_active);
        ImGui::EndTable();
    }
    if (ImGui::CollapsingHeader("高级急停与循环时序参数")) {
        if (begin_form("auto_stop_adv_form", 136.0f)) {
            form_row("纠正时序循环", "按六段固定相位调度循环急停；关闭或点击右侧按钮回到旧站桩模式。");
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
            if (app_config.auto_stop.corrected_cycle_timing) {
                form_row("每武器时序资料", "JSON 文件路径，提供各武器 A/D 覆盖。");
                ImGui::InputText("##auto_stop_cycle_file", &app_config.auto_stop_cycle_file);
                static int cycle_profile_choice = 0;
                form_row("编辑时序档", "通用 / A向 / D向。");
                ImGui::RadioButton("通用", &cycle_profile_choice, 0); ImGui::SameLine();
                ImGui::RadioButton("A向", &cycle_profile_choice, 1); ImGui::SameLine();
                ImGui::RadioButton("D向", &cycle_profile_choice, 2);
                AutoStopCycleTiming* timing = cycle_profile_choice == 1 ? &app_config.auto_stop.cycle_timing_a :
                    cycle_profile_choice == 2 ? &app_config.auto_stop.cycle_timing_d : &app_config.auto_stop.cycle_timing;
                if (cycle_profile_choice == 1) {
                    form_row("启用A向覆盖", "");
                    toggle_switch("##cycle_use_direction_a", &app_config.auto_stop.cycle_use_direction_a);
                } else if (cycle_profile_choice == 2) {
                    form_row("启用D向覆盖", "");
                    toggle_switch("##cycle_use_direction_d", &app_config.auto_stop.cycle_use_direction_d);
                }
                form_row("首移 / ms", ""); slider_int_control("cycle_first_move", &timing->first_move_ms, 0, 800);
                form_row("首停反向 / ms", ""); slider_int_control("cycle_first_counter", &timing->first_counter_ms, 0, 250);
                form_row("首停等待 / ms", ""); slider_int_control("cycle_first_delay", &timing->first_delay_ms, 0, 400);
                form_row("循环横移 / ms", ""); slider_int_control("cycle_move", &timing->cycle_move_ms, 0, 200);
                form_row("循环反向 / ms", ""); slider_int_control("cycle_counter", &timing->cycle_counter_ms, 0, 250);
                form_row("射后恢复 / ms", ""); slider_int_control("cycle_recovery", &timing->recovery_wait_ms, 0, kMaxCycleRecoveryWaitMs);
                form_row("循环等待 / ms", ""); slider_int_control("cycle_delay", &timing->cycle_delay_ms, 0, 400);
            }
            form_row("GSI 自动识别", "读取当前武器与弹匣状态。");
            toggle_switch("##auxiliary_gsi_enabled", &app_config.gsi.enabled);
            form_row("反向保持 / ms", "非 HUD 模式下固定反向保持时长。");
            ImGui::BeginDisabled(app_config.auto_stop.experimental_hud_model);
            slider_int_control("auto_stop_counter_hold", &app_config.auto_stop.counter_hold_ms, 1, 200);
            ImGui::EndDisabled();
            form_row("释放后等待 / ms", "反向释放后等待时间。");
            slider_int_control("auto_stop_after_release", &app_config.auto_stop.shot_after_release_ms, 0, 200);
            form_row("速度影子", "HUD 制动路径速度估算。");
            ImGui::BeginDisabled(!app_config.auto_stop.experimental_hud_model);
            toggle_switch("##calibrated_speed_shadow", &app_config.auto_stop.calibrated_speed_shadow);
            ImGui::EndDisabled();
            form_row("AK-47 标定速度", "设为 0 恢复旧制动。");
            auto& stable = app_config.auto_stop.ak47_stable_speed;
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputInt("##ak47_stable_speed", &stable, 0, 0);
            ImGui::SameLine();
            if (ImGui::Button("恢复旧制动")) stable = 0;
            ImGui::EndTable();
        }
    }
    ImGui::EndDisabled();
    if (!hotkey_capture_message.empty()) {
        ImGui::TextWrapped("%s", hotkey_capture_message.c_str());
    }
    const bool paused = snapshot.auto_stop.status == AutoStopStatus::PAUSED;
    ImGui::BeginDisabled(snapshot.state != RuntimeState::RUNNING ||
                         !app_config.auto_stop.enabled);
    if (ImGui::Button(paused ? "恢复本次会话" : "暂停本次会话")) {
        actions.runtime_intents.push_back(
            {RuntimeIntentType::SET_AUTO_STOP_PAUSED, !paused});
    }
    ImGui::EndDisabled();
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    begin_config_panel("recoil_panel", "自动压枪");
    recoil_panel.render(snapshot, app_config, can_edit);
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    if (ImGui::CollapsingHeader("身法（旋转跳 / Long Jump）")) {
        begin_config_panel("movement_panel", "身法控制");
        auto& move = app_config.movement;
        const auto previous_movement = move;
        if (begin_form("movement_form", 126.0f)) {
            form_row("启用身法", "总开关默认关闭；运行中可即时开关。");
            toggle_switch("##movement_enabled", &move.enabled);
            const auto action_settings = [&](bool spin) {
                ImGui::PushID(spin ? "spin" : "large");
                form_row(spin ? "旋转跳" : "Long Jump", "");
                toggle_switch("##enabled", spin ? &move.spin_enabled : &move.large_enabled);
                auto& trigger = spin ? move.spin_trigger : move.large_trigger;
                auto& key = spin ? move.spin_virtual_key : move.large_virtual_key;
                int selected = trigger == movement::Trigger::WHEEL_DOWN ? 0 :
                    trigger == movement::Trigger::WHEEL_UP ? 1 : 2;
                const char* choices[]{"下滚轮", "上滚轮", "按键"};
                form_row("触发方式", "");
                if (ImGui::Combo("##trigger", &selected, choices, 3))
                    trigger = selected == 0 ? movement::Trigger::WHEEL_DOWN :
                        selected == 1 ? movement::Trigger::WHEEL_UP : movement::Trigger::KEY;
                if (trigger == movement::Trigger::KEY) {
                    form_row("虚拟键码", "");
                    ImGui::InputInt("##key", &key, 1, 16);
                }
                form_row(spin ? "转角 / 度" : "每侧转角 / 度", "");
                ImGui::InputDouble("##angle", spin ? &move.spin_angle_degrees : &move.large_angle_degrees, 1.0, 5.0, "%.2f");
                form_row(spin ? "转动时长 / ms" : "每侧时长 / ms", "");
                ImGui::InputInt("##duration", spin ? &move.spin_duration_ms : &move.large_duration_ms, 1, 10);
                if (!spin) {
                    form_row("定时点按 Ctrl", "");
                    toggle_switch("##ctrl_enabled", &move.large_ctrl_enabled);
                    form_row("Ctrl 延迟 / ms", "");
                    ImGui::InputInt("##ctrl_delay", &move.large_ctrl_delay_ms, 10, 50);
                    form_row("Ctrl 按住 / ms", "");
                    ImGui::InputInt("##ctrl_hold", &move.large_ctrl_hold_ms, 1, 10);
                }
                ImGui::PopID();
            };
            action_settings(true);
            action_settings(false);
            form_row("动作后保护 / ms", "");
            ImGui::InputInt("##movement_guard", &move.trigger_guard_ms, 10, 50);
            form_row("游戏灵敏度", "");
            ImGui::InputDouble("##movement_sensitivity", &move.sensitivity, 0.01, 0.1, "%.3f");
            ImGui::EndTable();
        }
        if (move.enabled && (!movement::valid_config(move) ||
            config::detail::movement_hotkeys_conflict(app_config))) {
            move = previous_movement;
            ImGui::TextWrapped("参数越界或触发与其他功能冲突，已保留上一次有效参数。");
        }
        end_config_panel();
    }
}

void Overlay::Impl::render_trigger_config(
        const RuntimeSnapshot& snapshot, AppConfig& app_config,
        bool can_edit, const std::array<bool, 256>& key_active) {
    auto& trigger = app_config.trigger;
    begin_config_panel("trigger_panel", "自动扳机");
    ImGui::BeginDisabled(!can_edit);
    if (begin_form("trigger_form", 150.0f)) {
        form_row("启用自动扳机", "关闭时将自动解除移动点射循环与纠正时序依赖，直接保存即可单独测试自瞄。");
        ImGui::BeginDisabled(app_config.mouse.backend != MouseBackend::KMBOX_NET && !trigger.enabled);
        if (toggle_switch("##trigger_enabled", &trigger.enabled) && !trigger.enabled) {
            app_config.auto_stop.cycle_enabled = false;
            app_config.auto_stop.corrected_cycle_timing = false;
        }
        ImGui::EndDisabled();
        render_hotkey_row("开火许可（按住）", "##trigger_hold_key",
            "可与瞄准键或自动急停共用；Esc 清空。",
            HotkeyBindingTarget::TRIGGER,
            trigger.hold_virtual_key == 0 ? std::vector<int>{} : std::vector<int>{trigger.hold_virtual_key}, key_active);
        form_row("移动急停联动", "移动或制动期间等待急停完成；静止时直接判断开火。");
        if (toggle_switch("##trigger_require_stop", &trigger.require_stop) && trigger.require_stop)
            trigger.allow_estimated_stop = true;
        form_row("触发范围 / %", "以检测框中心等比缩小宽高（100% 为完整目标框）。");
        slider_float_control("trigger_range", &trigger.range_percent, 1.0f, 100.0f, "%.0f");
        ImGui::EndTable();
    }
    if (ImGui::CollapsingHeader("高级扳机参数")) {
        if (begin_form("trigger_adv_form", 150.0f)) {
            form_row("校准速度门禁", "仅在 HUD 急停 + 速度影子开启时生效。");
            toggle_switch("##trigger_calibrated_speed_allow", &trigger.calibrated_speed_allow);
            form_row("发弹周期实测表", "武器射速与点射间隔表路径。");
            ImGui::InputText("##weapon_fire_intervals_file", &app_config.weapon_fire_intervals_file);
            form_row("随机开火时序", "开启后叠加随机拟人延迟。");
            toggle_switch("##trigger_random_timing", &trigger.random_timing_enabled);
            ImGui::EndTable();
        }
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
