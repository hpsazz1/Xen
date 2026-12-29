#include "overlay/overlay_impl_internal.h"
#include "weapon/weapon_catalog.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <string>
#include <vector>

#include <misc/cpp/imgui_stdlib.h>

using namespace overlay::detail;

void Overlay::Impl::render_aim_config(
        const RuntimeSnapshot& snapshot, AppConfig& app_config, bool can_edit) {
    ImGui::TextWrapped("停止运行后可编辑并保存参数；下次启动生效。");
    ImGui::BeginDisabled(!can_edit);
    begin_config_panel("aim_only_mode_panel", "仅自瞄测试模式");
    const bool currently_aim_only =
        !app_config.trigger.enabled && !app_config.auto_stop.enabled && !app_config.recoil.enabled;
    bool aim_only_checked = currently_aim_only;
    if (ImGui::Checkbox("启用仅自瞄测试（自动关闭扳机 / 急停 / 压枪）", &aim_only_checked)) {
        if (aim_only_checked) {
            aim_only_backup.valid = true;
            aim_only_backup.trigger_enabled = app_config.trigger.enabled;
            aim_only_backup.trigger_require_stop = app_config.trigger.require_stop;
            aim_only_backup.trigger_calibrated_speed_allow = app_config.trigger.calibrated_speed_allow;
            aim_only_backup.auto_stop_enabled = app_config.auto_stop.enabled;
            aim_only_backup.auto_stop_cycle_enabled = app_config.auto_stop.cycle_enabled;
            aim_only_backup.auto_stop_corrected_cycle_timing = app_config.auto_stop.corrected_cycle_timing;
            aim_only_backup.auto_stop_ak47_stable_speed = app_config.auto_stop.ak47_stable_speed;
            aim_only_backup.recoil_enabled = app_config.recoil.enabled;
            app_config.trigger.enabled = false;
            app_config.trigger.require_stop = false;
            app_config.trigger.calibrated_speed_allow = false;
            app_config.auto_stop.enabled = false;
            app_config.auto_stop.cycle_enabled = false;
            app_config.auto_stop.corrected_cycle_timing = false;
            app_config.recoil.enabled = false;
        } else if (aim_only_backup.valid) {
            app_config.trigger.enabled = aim_only_backup.trigger_enabled;
            app_config.trigger.require_stop = aim_only_backup.trigger_require_stop;
            app_config.trigger.calibrated_speed_allow = aim_only_backup.trigger_calibrated_speed_allow;
            app_config.auto_stop.enabled = aim_only_backup.auto_stop_enabled;
            app_config.auto_stop.cycle_enabled = aim_only_backup.auto_stop_cycle_enabled;
            app_config.auto_stop.corrected_cycle_timing = aim_only_backup.auto_stop_corrected_cycle_timing;
            app_config.auto_stop.ak47_stable_speed = aim_only_backup.auto_stop_ak47_stable_speed;
            app_config.recoil.enabled = aim_only_backup.recoil_enabled;
        } else {
            // 启动时即处于仅自瞄状态：取消勾选时一键恢复最新急停 + 自动扳机 + 压枪组合
            app_config.gsi.enabled = true;
            app_config.auto_stop.enabled = true;
            app_config.auto_stop.experimental_hud_model = true;
            app_config.auto_stop.calibrated_speed_shadow = true;
            if (app_config.auto_stop.ak47_stable_speed == 0) {
                app_config.auto_stop.ak47_stable_speed = kDefaultAk47StableSpeed;
            }
            app_config.auto_stop.cycle_enabled = true;
            app_config.auto_stop.corrected_cycle_timing = true;
            if (app_config.auto_stop_cycle_file.empty()) {
                app_config.auto_stop_cycle_file = std::string(kDefaultAutoStopCycleProfilesFile);
            }
            auto& t = app_config.auto_stop.cycle_timing;
            if (t.first_move_ms == 0 && t.first_counter_ms == 0 && t.cycle_move_ms == 0 && t.cycle_counter_ms == 0) {
                t = default_auto_stop_cycle_timing();
            }
            app_config.trigger.enabled = true;
            app_config.trigger.fire_enabled = true;
            app_config.trigger.require_stop = true;
            app_config.trigger.allow_estimated_stop = true;
            app_config.trigger.calibrated_speed_allow = false;
            app_config.trigger.fire_mode = TriggerFireMode::SINGLE;
            if (app_config.auto_stop.activation_virtual_key == 0 && app_config.trigger.hold_virtual_key > 0) {
                app_config.auto_stop.activation_virtual_key = app_config.trigger.hold_virtual_key;
            }
            app_config.trigger.hold_virtual_key = app_config.auto_stop.activation_virtual_key;
            app_config.recoil.enabled = true;
        }
    }
    show_help_tooltip("勾选后联动关闭自动扳机、急停与压枪便于单独测试自瞄；取消勾选恢复原有或默认辅助组合，保存配置后生效。");
    ImGui::SameLine();
    draw_badge(currently_aim_only ? "仅自瞄测试中" : "正常联合模式",
        currently_aim_only ? kWarning : kSuccess,
        currently_aim_only ? kWarningSoft : kSuccessSoft);
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_basic_aim_form(app_config);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    begin_config_panel("aim_target_filter_panel", "目标与敌我筛选");
    const auto& player = snapshot.weapon_snapshot;
    const bool gsi_current = snapshot.state == RuntimeState::RUNNING && player.identity_match &&
        !(player.player_health && *player.player_health == 0) &&
        weapon::Clock::now() < player.valid_until;
    const bool team_current = gsi_current && player.team != weapon::Team::UNKNOWN;
    if (begin_form("aim_target_filter_form", 170.0f)) {
        form_row("搜索范围", "ROI 内的目标获取范围圆比例（%）。");
        slider_float_control("aim_acquisition_range_percent", &app_config.aim.acquisition_range_percent, 5.0f, 150.0f, "%.0f%%");
        form_row("身体瞄准高度", "身体框内从顶部向下的基础比例（0=头顶，0.20=锁骨/上胸正中）。");
        slider_float_control("body_aim_height_ratio", &app_config.aim.body_aim_height_ratio, 0.0f, 1.0f, "%.2f");
        form_row("目标置信度", "Aim 接受新目标的最低置信度。");
        if (slider_float_control("aim_high_confidence", &app_config.aim.high_confidence, 0.05f, 1.0f, "%.2f")) {
            app_config.aim.low_confidence = std::clamp(
                app_config.aim.high_confidence * 0.4f, 0.05f, app_config.aim.high_confidence);
        }
        form_row("自动排除友军", "正式回合自动仅锁敌方（默认 CT 0/1、T 2/3），热身/冻结阶段不限。");
        if (toggle_switch("##team_filter_enabled", &app_config.team_filter.enabled) && app_config.team_filter.enabled)
            app_config.gsi.enabled = true;
        ImGui::SameLine();
        ImGui::TextDisabled("GSI 阵营：%s", team_current ? weapon::team_name(player.team) : "未知 / 未就绪");
        ImGui::EndTable();
    }
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_prediction_form(app_config);
    ImGui::EndDisabled();
}

void Overlay::Impl::render_basic_aim_form(AppConfig& app_config) {
    begin_config_panel("basic_aim_panel", "核心瞄准手感");
    if (begin_form("basic_aim_form", 170.0f)) {
        form_row("X 移动比例", "水平像素误差到鼠标 counts 的比例（counts/px）。");
        slider_float_control("counts_per_pixel_x", &app_config.aim.counts_per_pixel_x, 0.01f, 4.0f, "%.3f");
        form_row("Y 移动比例", "垂直像素误差到鼠标 counts 的比例（counts/px）。");
        slider_float_control("counts_per_pixel_y", &app_config.aim.counts_per_pixel_y, 0.01f, 4.0f, "%.3f");
        form_row("平滑更新比例", "每次更新采用新请求的比例（0～1）；越大越跟手，越小越柔顺。");
        slider_float_control("smoothing", &app_config.aim.smoothing, 0.0f, 1.0f, "%.3f");
        form_row("单帧最大步长", "限制单帧二维相对移动总 counts（240Hz 推荐 12～14）。");
        slider_float_control("max_counts", &app_config.aim.max_counts_per_frame, 1.0f, 200.0f, "%.0f");
        form_row("起手过渡时间", "锁定新目标时的起手爬坡时长（ms，推荐 15～30ms）。");
        slider_float_control("target_transition_ms", &app_config.aim.target_transition_ms, 0.0f, 200.0f, "%.0f ms");
        form_row("中心死区 / px", "接近控制中心时衰减微小抖动的范围（主机 FOV 像素）。");
        slider_float_control("deadzone_pixels", &app_config.aim.deadzone_pixels, 0.0f, 50.0f, "%.2f");
        form_row("类人轨迹引擎", "基于真人 Fitts 耗时、10-bin 钟形加减速、手腕支点微弧与 OU 呼吸波动生成拟人拉枪，终点精确命中且死区静止归零。");
        toggle_switch("##human_trajectory_enabled", &app_config.aim.human_trajectory_enabled);
        if (app_config.aim.human_trajectory_enabled) {
            form_row("人手节奏倍率", "调整类人拉枪耗时与步长倍率（0.75x 更快，1.35x 更从容柔和，1.00x 为真手实测基准）。");
            slider_float_control("human_tempo_scale", &app_config.aim.human_tempo_scale, 0.75f, 1.35f, "%.2fx");
            form_row("手腕圆弧强度", "手腕支点法向微弧拱高强度（1.00 对应实测中位约 6% 拱高，0 为直线，终点精确归零）。");
            slider_float_control("human_arc_strength", &app_config.aim.human_arc_strength, 0.0f, 2.0f, "%.2f");
            form_row("生理微波动强度", "运动中的 OU 连续有色生理微波动幅值倍率（进入死区静止后自动归零）。");
            slider_float_control("human_micro_jitter_scale", &app_config.aim.human_micro_jitter_scale, 0.0f, 2.0f, "%.2f");
        }
        form_row("沙鹰三段式重瞄", "单点手枪开火后 0-125ms 反应不应期允许自然回落，横移期松弛伴随，急停制动窗前短距微弧收拢锁头。");
        toggle_switch("##pistol_three_stage_reaim_enabled", &app_config.aim.pistol_three_stage_reaim_enabled);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_prediction_form(AppConfig& app_config) {
    begin_config_panel("prediction_panel", "延迟补偿与移动预测");
    if (begin_form("prediction_form", 170.0f)) {
        form_row("启用延迟补偿", "开启目标运动的链路延迟补偿，消除高刷跟枪相位滞后。新生成的 App 配置默认开启。");
        toggle_switch("##enable_delay_compensation", &app_config.aim.enable_delay_compensation);
        if (app_config.aim.enable_delay_compensation) {
            form_row("控制延迟", "控制时刻到画面生效的链路延迟（ms，实测推荐 20～24ms）。");
            slider_float_control("control_delay_ms", &app_config.aim.control_delay_ms, 0.0f, 100.0f, "%.1f ms");
        }
        form_row("启用移动预测", "根据 4x3 相机光流与 IMM 速度生成 X 轴提前量；静止目标自动回退基础瞄点。");
        toggle_switch("##enable_prediction", &app_config.aim.enable_prediction);
        if (app_config.aim.enable_prediction) {
            form_row("最大提前距离", "预测提前量相对目标框对角线的上限（%）。");
            slider_float_control("max_prediction_lead_percent", &app_config.aim.max_prediction_lead_percent, 1.0f, 50.0f, "%.0f%%");
            form_row("预测提前时域上限", "预测提前的时间上限（ms，推荐 35～60ms）。");
            slider_float_control("max_prediction_horizon_ms", &app_config.aim.max_prediction_horizon_ms, 10.0f, 80.0f, "%.0f ms");
        }
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::safety_gate_column(const char* label,
                                        const char* value,
                                        const ImVec4& color) {
    ImGui::TextColored(rgba(kMutedInk), "%s", label);
    status_dot_label(value, color);
}

void Overlay::Impl::render_input_config(const RuntimeSnapshot& snapshot,
                                        AppConfig& app_config,
                                        bool can_edit,
                                        OverlayActions& actions) {
    begin_config_panel("safety_panel", "安全门");
    if (ImGui::BeginTable(
            "safety_grid", 5,
            ImGuiTableFlags_SizingStretchSame |
            ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        safety_gate_column(
            "配置门",
            snapshot.output_allowed_by_config ? "允许" : "禁止",
            snapshot.output_allowed_by_config
                ? rgba(kSuccess) : rgba(kMutedInk));
        ImGui::TableSetColumnIndex(1);
        safety_gate_column(
            "输入门",
            snapshot.input_healthy ? "健康" : "未验证",
            snapshot.input_healthy
                ? rgba(kSuccess) : rgba(kDanger));
        ImGui::TableSetColumnIndex(2);
        safety_gate_column(
            "运行门",
            snapshot.output_armed ? "已武装" : "未武装",
            snapshot.output_armed
                ? rgba(kSuccess) : rgba(kWarning));
        ImGui::TableSetColumnIndex(3);
        safety_gate_column(
            "急停门",
            snapshot.emergency_stopped ? "已锁定" : "正常",
            snapshot.emergency_stopped
                ? rgba(kDanger) : rgba(kSuccess));
        ImGui::TableSetColumnIndex(4);
        safety_gate_column(
            "按住门",
            snapshot.aim_hold_active ? "已按下" : "已释放",
            snapshot.aim_hold_active
                ? rgba(kSuccess) : rgba(kMutedInk));
        ImGui::EndTable();
    }
    end_config_panel();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));

    if (snapshot.visual_output_blocked && !snapshot.emergency_stopped) {
        ImGui::TextWrapped("视觉输出已阻断：Aim、扳机和急停辅助等待恢复；普通压枪仍按输入、焦点和武器条件运行。");
        ImGui::BeginDisabled(snapshot.aim_hold_active || !output_arm_available(
            snapshot.state == RuntimeState::RUNNING, snapshot.emergency_stopped,
            snapshot.output_allowed_by_config, snapshot.input_healthy,
            snapshot.detector_reload_state == DetectorReloadState::LOADING));
        if (ImGui::Button("恢复视觉输出")) {
            actions.runtime_intents.push_back({RuntimeIntentType::ARM_OUTPUT, true});
        }
        show_help_tooltip("确认视觉链恢复并松开瞄准键后，重新武装视觉输出。全局急停或设备故障仍需各自复位。");
        ImGui::EndDisabled();
    }
    if (snapshot.emergency_stopped) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kDangerSoft));
        ImGui::PushStyleColor(ImGuiCol_Border, rgba(kDanger, 0.35f));
        ImGui::PushStyleVar(
            ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));
        ImGui::BeginChild(
            "emergency_recovery", ImVec2(0.0f, 56.0f),
            ImGuiChildFlags_Borders);
        ImGui::TextColored(rgba(kDanger), "急停已锁定");
        ImGui::SetCursorPos(ImVec2(
            ImGui::GetWindowWidth() - 110.0f, 9.0f));
        ImGui::BeginDisabled(
            snapshot.aim_hold_active || !snapshot.input_healthy);
        if (ImGui::Button("复位急停", ImVec2(96.0f, 34.0f))) {
            actions.runtime_intents.push_back(
                {RuntimeIntentType::RESET_EMERGENCY, false});
        }
        show_help_tooltip(
            "仅在输入健康可验证且所有瞄准输出按键已释放时清除急停锁存；复位后仍保持未武装，必须再次手动武装。");
        ImGui::EndDisabled();
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
    }

    ImGui::BeginDisabled(!can_edit);
    const bool two_columns =
        ImGui::GetContentRegionAvail().x >= 650.0f;
    if (two_columns && ImGui::BeginTable(
            "input_columns", 2,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        render_mouse_form(app_config);
        ImGui::TableSetColumnIndex(1);
        render_keyboard_form(app_config, actions);
        ImGui::EndTable();
    } else {
        render_mouse_form(app_config);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_keyboard_form(app_config, actions);
    }
    ImGui::EndDisabled();
}

void Overlay::Impl::render_mouse_form(AppConfig& app_config) {
    const bool kmbox =
        app_config.mouse.backend == MouseBackend::KMBOX_NET;
    const bool makcu =
        app_config.mouse.backend == MouseBackend::MAKCU;
    begin_config_panel(
        "mouse_panel", "键鼠后端");
    if (begin_form("mouse_form", 126.0f)) {
        const char* backends[] = {
            "Win32 SendInput", "KMBOX NET", "MAKCU"};
        int backend = static_cast<int>(app_config.mouse.backend);
        form_row(
            "后端",
            "同时选择物理鼠标输出和键鼠监听来源；Win32 读取本机键鼠，KMBOX NET/MAKCU 读取连接在对应设备上的物理键鼠并等待输出协议确认。");
        if (ImGui::Combo(
                "##mouse_backend", &backend, backends,
                static_cast<int>(std::size(backends)))) {
            app_config.mouse.backend =
                static_cast<MouseBackend>(backend);
        }
        if (kmbox) {
            form_row(
                "设备 IPv4",
                "KMBOX NET 设备的固定 IPv4 地址；命令 ACK 只接受来自该地址和配置端口的响应。");
            ImGui::InputText(
                "##kmbox_ip", &app_config.mouse.kmbox_ip);
            form_row(
                "设备端口",
                "KMBOX NET 设备监听的 UDP 端口；超出有效端口范围时配置会被拒绝。");
            ImGui::InputInt(
                "##kmbox_port", &app_config.mouse.kmbox_port);
            form_row(
                "设备 UUID",
                "KMBOX 屏幕显示的 8 位十六进制 UUID；仓库不提供或保存设备凭据默认值。");
            ImGui::InputText(
                "##kmbox_uuid", &app_config.mouse.kmbox_uuid,
                ImGuiInputTextFlags_CharsHexadecimal);
            form_row(
                "连接超时 / ms",
                "等待 KMBOX connect 确认的最长时间；失败时设备保持不可用且不发送移动。");
            ImGui::InputInt(
                "##kmbox_connect_timeout_ms",
                &app_config.mouse.kmbox_connect_timeout_ms);
            form_row(
                "命令超时 / ms",
                "等待 KMBOX move ACK 的最长时间；超时或 ACK 校验失败会触发 Runtime 物理输出急停。");
            ImGui::InputInt(
                "##kmbox_command_timeout_ms",
                &app_config.mouse.kmbox_command_timeout_ms);
        } else if (makcu) {
            form_row(
                "串口",
                "MAKCU 设备所在的 Windows 串口名称，例如 COM3；打开失败时不会允许物理输出。");
            ImGui::InputText(
                "##makcu_port", &app_config.mouse.makcu_port);
            form_row(
                "波特率",
                "MAKCU 物理鼠标和键盘流要求至少 1 Mbps；Xen 固定使用设备稳定档 4,000,000 bps，115,200 只支持输出命令，不能作为完整输入后端。");
            ImGui::BeginDisabled();
            ImGui::InputInt(
                "##makcu_baud_rate", &app_config.mouse.makcu_baud_rate);
            ImGui::EndDisabled();
            form_row(
                "连接超时 / ms",
                "打开并握手 MAKCU 串口的最长时间；失败时设备保持不可用。");
            ImGui::InputInt(
                "##makcu_connect_timeout_ms",
                &app_config.mouse.makcu_connect_timeout_ms);
            form_row(
                "命令超时 / ms",
                "等待 MAKCU 移动命令确认的最长时间；超时或畸形响应会触发 Runtime 物理输出急停。");
            ImGui::InputInt(
                "##makcu_command_timeout_ms",
                &app_config.mouse.makcu_command_timeout_ms);
        }
        form_row(
            "物理输出",
            "配置级总开关。开启后启动 Runtime 并在输入健康就绪后自动武装，按住瞄准输出键且急停未锁定时 Mouse 才会收到命令。");
        toggle_switch(
            "##allow_send_input",
            &app_config.mouse.allow_send_input);
        ImGui::EndTable();
    }
    end_config_panel();
}

std::vector<int>* Overlay::Impl::hotkey_binding(AppConfig& app_config) noexcept {
    switch (hotkey_binding_target) {
        case HotkeyBindingTarget::RUNTIME_TOGGLE:
            return &app_config.keyboard.runtime_toggle_virtual_keys;
        case HotkeyBindingTarget::AIM_HOLD:
            return &app_config.keyboard.aim_hold_virtual_keys;
        case HotkeyBindingTarget::EMERGENCY:
            return &app_config.keyboard.emergency_virtual_keys;
        case HotkeyBindingTarget::DEBUG_TEST:
            return &app_config.keyboard.debug_test_virtual_keys;
        case HotkeyBindingTarget::ANOMALY_MARK:
            return &app_config.keyboard.anomaly_mark_virtual_keys;
        case HotkeyBindingTarget::GRENADE_MENU:
            return &app_config.keyboard.grenade_menu_virtual_keys;
        case HotkeyBindingTarget::GRENADE_ALIGN:
            return &app_config.keyboard.grenade_align_virtual_keys;
        case HotkeyBindingTarget::GRENADE_THROW:
            return &app_config.keyboard.grenade_throw_virtual_keys;
        case HotkeyBindingTarget::GRENADE_CANCEL:
            return &app_config.keyboard.grenade_cancel_virtual_keys;
        case HotkeyBindingTarget::MOVEMENT_ASSIST:
            return &app_config.keyboard.movement_assist_virtual_keys;
        case HotkeyBindingTarget::AUTO_STOP_RELEASE:
            return &app_config.auto_stop.release_virtual_keys;
        case HotkeyBindingTarget::AUTO_STOP:
        case HotkeyBindingTarget::TRIGGER:
        case HotkeyBindingTarget::NONE:
            return nullptr;
    }
    return nullptr;
}

void Overlay::Impl::begin_hotkey_binding(
        HotkeyBindingTarget target,
        const std::array<bool, 256>& key_active) noexcept {
    hotkey_binding_target = target;
    hotkey_capture_message.clear();
    begin_hotkey_capture(
        hotkey_capture_state, key_active,
        capture_device_valid ? &capture_device_keys : nullptr);
}

void Overlay::Impl::render_hotkey_row(
        const char* label,
        const char* id,
        const char* help,
        HotkeyBindingTarget target,
        const std::vector<int>& binding,
        const std::array<bool, 256>& key_active) {
    form_row(label, help);
    const bool capturing = hotkey_capture_state.active &&
        hotkey_binding_target == target;
    const std::string text = capturing
        ? "等待按键（Esc 清空）"
        : format_hotkey_binding(binding);
    if (ImGui::Button(id, ImVec2(-1.0f, 30.0f))) {
        begin_hotkey_binding(target, key_active);
    }
    const ImVec2 minimum = ImGui::GetItemRectMin();
    const ImVec2 maximum = ImGui::GetItemRectMax();
    const ImVec2 text_size = ImGui::CalcTextSize(text.c_str());
    ImGui::GetWindowDrawList()->AddText(
        ImVec2(
            minimum.x + 10.0f,
            minimum.y + (maximum.y - minimum.y - text_size.y) * 0.5f),
        ImGui::GetColorU32(rgba(capturing ? kAccentStrong : kInk)),
        text.c_str());
    show_help_tooltip(help);
}

void Overlay::Impl::process_hotkey_capture(
        AppConfig& app_config, OverlayActions& actions,
        const std::array<bool, 256>& key_active) {
    const bool capture_was_active = hotkey_capture_state.active;
    const auto capture_result = update_hotkey_capture(
        hotkey_capture_state, key_active,
        capture_device_valid ? &capture_device_keys : nullptr);
    if (capture_was_active) actions.hotkey_capture_consumed = true;
    if (capture_result.type != HotkeyCaptureResultType::NONE) {
        std::vector<int>* binding = hotkey_binding(app_config);
        if (hotkey_binding_target == HotkeyBindingTarget::DEBUG_TEST && binding) {
            if (capture_result.type == HotkeyCaptureResultType::CLEARED) {
                binding->clear(); hotkey_capture_message = "调试测试快捷键已清空";
            } else if (capture_result.type == HotkeyCaptureResultType::ASSIGNED) {
                const int key = capture_result.virtual_key;
                if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key))
                    hotkey_capture_message = "调试测试键不能使用左键、WASD或其他已绑定功能键";
                else if (std::find(binding->begin(), binding->end(), key) == binding->end()) {
                    binding->push_back(key); hotkey_capture_message = "调试测试键已追加；保存配置后生效，每次按下只执行一组";
                } else hotkey_capture_message = "该按键已在调试测试绑定中";
            }
        } else if (hotkey_binding_target == HotkeyBindingTarget::TRIGGER) {
            if (capture_result.type == HotkeyCaptureResultType::CLEARED) {
                app_config.trigger.hold_virtual_key = 0;
                hotkey_capture_message = "扳机许可键已清空";
            } else if (capture_result.type == HotkeyCaptureResultType::ASSIGNED) {
                const int key = capture_result.virtual_key;
                if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key)) {
                    hotkey_capture_message = "扳机许可键非法或与其他已启用功能冲突";
                } else {
                    app_config.trigger.hold_virtual_key = key;
                    hotkey_capture_message = "扳机许可键已设置，可与瞄准共用";
                }
            }
        } else if (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP) {
            if (capture_result.type == HotkeyCaptureResultType::CLEARED) {
                app_config.auto_stop.activation_virtual_key = 0;
                hotkey_capture_message = "允许键已清空";
            } else if (capture_result.type == HotkeyCaptureResultType::ASSIGNED) {
                const int key = capture_result.virtual_key;
                if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key)) {
                    hotkey_capture_message = "允许键非法或与其他已启用功能冲突";
                } else {
                    app_config.auto_stop.activation_virtual_key = key;
                    hotkey_capture_message = "允许键已设置，可与瞄准输出或自动扳机共用";
                }
            }
        } else if (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP_RELEASE && binding) {
            if (capture_result.type == HotkeyCaptureResultType::CLEARED) {
                binding->clear();
                hotkey_capture_message = "急停释放键已清空";
            } else if (capture_result.type == HotkeyCaptureResultType::ASSIGNED) {
                const int key = capture_result.virtual_key;
                if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key))
                    hotkey_capture_message = "释放键非法或与其他已启用功能冲突";
                else if (std::find(binding->begin(), binding->end(), key) == binding->end()) {
                    binding->push_back(key);
                    hotkey_capture_message = "释放键已追加，任意一个键即可释放急停";
                } else hotkey_capture_message = "该按键已在释放键列表中";
            }
        } else if (binding && capture_result.type == HotkeyCaptureResultType::CLEARED) {
            binding->clear();
            hotkey_capture_message = "绑定已清空，该功能已禁用";
        } else if (binding && capture_result.type == HotkeyCaptureResultType::ASSIGNED) {
            const int virtual_key = capture_result.virtual_key;
            if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, virtual_key)) {
                hotkey_capture_message = "该按键已被其他功能占用";
            } else if (std::find(
                    binding->begin(), binding->end(), virtual_key) ==
                    binding->end()) {
                binding->push_back(virtual_key);
                hotkey_capture_message = binding == &app_config.keyboard.aim_hold_virtual_keys
                    ? "瞄准输出键已追加，按住任意一个键即可生效"
                    : "按键已追加";
            } else {
                hotkey_capture_message = "该按键已在当前绑定中";
            }
        }
        hotkey_binding_target = HotkeyBindingTarget::NONE;
    }
}

void Overlay::Impl::render_keyboard_form(
        AppConfig& app_config,
        OverlayActions& actions) {
    const auto key_active = current_virtual_key_state();
    process_hotkey_capture(app_config, actions, key_active);

    begin_config_panel("keyboard_panel", "全局按键");
    if (begin_form("keyboard_form", 126.0f)) {
        render_hotkey_row(
            "运行管线启停", "##runtime_toggle_virtual_keys",
            "由当前键鼠后端监听；按一次启动或停止整个 Runtime 管线，停止会结束截图、检测、瞄准和物理输出。",
            HotkeyBindingTarget::RUNTIME_TOGGLE,
            app_config.keyboard.runtime_toggle_virtual_keys, key_active);
        render_hotkey_row(
            "瞄准输出（按住）", "##aim_hold_virtual_keys",
            "由当前键鼠后端监听；重复点击采集可追加多个键，按住任意一个键即可生效，无需同时按下。可与自动急停、自动扳机共用，不能与运行启停或安全急停重复；Esc 清空。仅在 Runtime 已运行、物理输出已允许且已武装时生效，全部释放或监听失效后立即关闭。",
            HotkeyBindingTarget::AIM_HOLD,
            app_config.keyboard.aim_hold_virtual_keys, key_active);
        render_hotkey_row(
            "物理输出急停", "##emergency_virtual_keys",
            "由当前键鼠后端监听；按下后立即锁定物理输出，但不会停止截图和检测 Runtime，释放后仍需在界面中手动复位。",
            HotkeyBindingTarget::EMERGENCY,
            app_config.keyboard.emergency_virtual_keys, key_active);
        render_hotkey_row(
            "标记异常（按下）", "##anomaly_mark_virtual_keys",
            "由当前键鼠后端监听源端按键，默认F9；每次按下标记归档前后各30秒，不改变武装或发送输入。不能与其他功能键共用；Esc清空，保存后生效。",
            HotkeyBindingTarget::ANOMALY_MARK,
            app_config.keyboard.anomaly_mark_virtual_keys, key_active);
        form_row("启用雷达身法辅助", "靠近启用的身法点位时查看 OBS 提示。任意手持均可启动，许可通过后先点按一次主键盘 3 切刀，再执行身法。按 End 急停。");
        toggle_switch("##movement_assist_enabled", &app_config.keyboard.movement_assist_enabled);
        render_hotkey_row(
            "身法辅助（单击启停）", "##movement_assist_virtual_keys",
            "默认 E。点位内持枪、持道具或持刀都能触发，注意与拾取、拆包共用按键的影响。不能与自瞄、扳机、WASD、左键共用，Esc 清空，保存后生效。",
            HotkeyBindingTarget::MOVEMENT_ASSIST,
            app_config.keyboard.movement_assist_virtual_keys, key_active);
        ImGui::EndTable();
    }
    if (!hotkey_capture_message.empty()) {
        ImGui::TextColored(
            rgba(hotkey_capture_message.find("占用") != std::string::npos
                ? kDanger : kMutedInk),
            "%s", hotkey_capture_message.c_str());
    }
    end_config_panel();
}
