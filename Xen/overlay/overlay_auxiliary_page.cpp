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
    const auto apply_latest_auto_stop = [&](bool enable_cycle) {
        app_config.auto_stop.enabled = true;
        app_config.auto_stop.experimental_hud_model = true;
        app_config.auto_stop.calibrated_speed_shadow = true;
        if (app_config.auto_stop.ak47_stable_speed == 0) {
            app_config.auto_stop.ak47_stable_speed = kDefaultAk47StableSpeed;
        }
        app_config.auto_stop.cycle_enabled = enable_cycle;
        app_config.auto_stop.corrected_cycle_timing = enable_cycle;
        if (app_config.auto_stop_cycle_file.empty()) {
            app_config.auto_stop_cycle_file = std::string(kDefaultAutoStopCycleProfilesFile);
        }
        auto& t = app_config.auto_stop.cycle_timing;
        if (t.first_move_ms == 0 && t.first_counter_ms == 0 && t.cycle_move_ms == 0 && t.cycle_counter_ms == 0) {
            t = default_auto_stop_cycle_timing();
        }
        app_config.gsi.enabled = true;
        if (enable_cycle) {
            app_config.trigger.enabled = app_config.trigger.fire_enabled = true;
            app_config.trigger.require_stop = app_config.trigger.allow_estimated_stop = true;
            app_config.trigger.calibrated_speed_allow = false;
            app_config.trigger.fire_mode = TriggerFireMode::SINGLE;
            if (app_config.auto_stop.activation_virtual_key == 0 && app_config.trigger.hold_virtual_key > 0) {
                app_config.auto_stop.activation_virtual_key = app_config.trigger.hold_virtual_key;
            }
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
        }
    };
    if (begin_form("auto_stop_form", 150.0f)) {
        form_row("启用自动急停", "自动启用最新阶段二 HUD 速度模型 + 多武器纠正循环急停（仅支持 KMBOX NET）。");
        ImGui::BeginDisabled(app_config.mouse.backend != MouseBackend::KMBOX_NET &&
                             !app_config.auto_stop.enabled);
        if (toggle_switch("##auto_stop_enabled", &app_config.auto_stop.enabled)) {
            if (app_config.auto_stop.enabled) {
                apply_latest_auto_stop(true);
            } else {
                app_config.auto_stop.cycle_enabled = false;
                app_config.auto_stop.corrected_cycle_timing = false;
                app_config.trigger.require_stop = false;
                app_config.trigger.calibrated_speed_allow = false;
            }
        }
        ImGui::EndDisabled();
        form_row("移动点射循环", "按最新每武器实测纠正时序循环急停并联动自动扳机（AK 300ms / M4A1-S 260ms / Deagle 600ms 等）。");
        if (toggle_switch("##auxiliary_cycle", &app_config.auto_stop.cycle_enabled)) {
            if (app_config.auto_stop.cycle_enabled) {
                apply_latest_auto_stop(true);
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
