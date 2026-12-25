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
    if (ImGui::CollapsingHeader("自动敌我筛选", ImGuiTreeNodeFlags_DefaultOpen)) {
        const auto& player = snapshot.weapon_snapshot;
        const bool gsi_current = snapshot.state == RuntimeState::RUNNING && player.identity_match &&
            !(player.player_health && *player.player_health == 0) &&
            weapon::Clock::now() < player.valid_until;
        const bool team_current = gsi_current && player.team != weapon::Team::UNKNOWN;
        ImGui::TextWrapped("GSI 本方阵营：%s", team_current ? weapon::team_name(player.team) : "未知 / 未就绪");
        const char* phase = "未知 / 未就绪";
        if (gsi_current && player.game_phase == weapon::GamePhase::PREPARATION) phase = "准备：原已选全部类别";
        if (gsi_current && player.game_phase == weapon::GamePhase::ACTIVE) phase = "正式 / 回合结束：仅敌方";
        ImGui::TextWrapped("GSI 比赛阶段：%s", phase);
        ImGui::TextWrapped("热身/冻结：已选类别；正式/回合结束：仅敌方。阶段失效或正式阶段阵营未知时暂停输出。");
        show_help_tooltip("开启后，热身与回合冻结阶段允许原已选全部类别；正式及回合结束仅敌方，换边跟随 GSI。阶段未知或过期、正式阶段阵营未知时暂停目标输出。");
        ImGui::BeginDisabled(!can_edit);
        if (begin_form("team_filter_form", 170.0f)) {
            form_row("自动排除友军", "依据本机玩家 GSI 阵营和比赛阶段筛选 Aim 与扳机候选；准备阶段保留原已选类别，正式开始及回合结束仅敌方。开启同时启用 GSI，不启动物理输出。停止后修改，下次启动生效。");
            if (toggle_switch("##team_filter_enabled", &app_config.team_filter.enabled) && app_config.team_filter.enabled)
                app_config.gsi.enabled = true;
            const auto render_ids = [&](const char* label, const char* id, std::vector<int>& ids) {
                form_row(label, "填写实际模型中属于该阵营的类别 ID，包含身体与头部；类别不得为负、重复或同时属于两队。默认 CT 为 0、1，T 为 2、3。");
                ImGui::PushID(id);
                for (std::size_t i = 0; i < ids.size(); ++i) {
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::SetNextItemWidth(110.0f);
                    ImGui::InputInt("##class_id", &ids[i]);
                    ImGui::SameLine();
                    const bool remove = ImGui::SmallButton("移除");
                    ImGui::PopID();
                    if (remove) { ids.erase(ids.begin() + i); break; }
                }
                if (ImGui::SmallButton("添加类别")) ids.push_back(-1);
                ImGui::PopID();
            };
            render_ids("CT 模型类别", "ct_classes", app_config.team_filter.ct_class_ids);
            render_ids("T 模型类别", "t_classes", app_config.team_filter.t_class_ids);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    ImGui::BeginDisabled(!can_edit);
    render_basic_aim_form(app_config);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_prediction_form(app_config);
    ImGui::EndDisabled();
}

void Overlay::Impl::render_basic_aim_form(AppConfig& app_config) {
    begin_config_panel("basic_aim_panel", "基础瞄准");
    if (begin_form("basic_aim_form", 170.0f)) {
        form_row(
            "目标置信度",
            "Aim 接受新目标的最低置信度；弱观测阈值、确认帧、丢失窗口、关联门槛和多目标切换迟滞由内部自动处理。");
        if (slider_float_control(
            "aim_high_confidence",
            &app_config.aim.high_confidence,
            0.05f, 1.0f, "%.2f")) {
            app_config.aim.low_confidence = std::clamp(
                app_config.aim.high_confidence * 0.4f,
                0.05f, app_config.aim.high_confidence);
        }
        form_row(
            "搜索范围",
            "当前真实检测框与范围圆相交即可参与获取、切换和控制，贴脸大框不因瞄点在圆外而被排除；丢失观测的预测轨迹仍按瞄点判定。不裁剪检测画面或改变瞄点。按住瞄准键后按目标距离与框尺寸自动收缩，当前范围显示在检测预览中。");
        slider_float_control(
            "aim_acquisition_range_percent",
            &app_config.aim.acquisition_range_percent,
            5.0f, 150.0f, "%.0f%%");
        form_row(
            "身体瞄准高度",
            "身体框内从顶部向下的基础比例；检测到框内头部时会换算为身体框归一化坐标，头框连续缺失期间也不会上下跳回身体默认点。");
        slider_float_control(
            "body_aim_height_ratio",
            &app_config.aim.body_aim_height_ratio,
            0.0f, 1.0f, "%.2f");
        form_row(
            "身体瞄准范围",
            "基础瞄点在身体框内允许使用的横向有效范围；头框仅用于归一化头身关联，不直接瞄准头中心。静止目标仍使用瞄准高度，移动时基础点不会超出该范围。单位为身体框宽度百分比。");
        slider_float_control(
            "body_aim_range_percent",
            &app_config.aim.body_aim_range_percent,
            1.0f, 100.0f, "%.0f%%");
        form_row(
            "X 移动比例",
            "水平主机 FOV 像素误差到鼠标 counts 的比例，单位 counts/px；仅修改 X，不覆盖 Y。数值越大，同等误差对应的控制请求越大。");
        slider_float_control(
            "counts_per_pixel_x", &app_config.aim.counts_per_pixel_x,
            0.01f, 4.0f, "%.3f");
        form_row(
            "Y 移动比例",
            "垂直主机 FOV 像素误差到鼠标 counts 的比例，单位 counts/px；仅修改 Y，不覆盖 X。数值越大，同等误差对应的控制请求越大。");
        slider_float_control(
            "counts_per_pixel_y", &app_config.aim.counts_per_pixel_y,
            0.01f, 4.0f, "%.3f");
        form_row(
            "平滑更新比例",
            "控制滤波每次更新采用当前请求的比例，范围 0～1；越大越快跟随当前请求，越小保留更多历史滤波值。它不改变当前控制路径的保护与输出上限。");
        slider_float_control(
            "smoothing", &app_config.aim.smoothing,
            0.0f, 1.0f, "%.3f");
        form_row(
            "中心死区 / px",
            "接近控制中心时用于衰减误差控制的范围，单位为主机 FOV 像素；也参与几何运动证据判定。不是强制停止全部运动的开关，目标运动维持仍按当前控制路径处理。");
        slider_float_control(
            "deadzone_pixels", &app_config.aim.deadzone_pixels,
            0.0f, 50.0f, "%.2f");
        form_row(
            "软化区范围 / %",
            "以控制中心为圆心，半径按 ROI 短边一半的百分比计算，范围 0～100%；0 关闭。区内只减弱 Aim，向边缘连续恢复原强度，不产生随机晃动。停止 Runtime 后修改。");
        slider_float_control(
            "soft_zone_radius_percent", &app_config.aim.soft_zone_radius_percent,
            0.0f, 100.0f, "%.1f%%");
        form_row(
            "中心保留强度",
            "软化区中心保留的位置纠偏比例，范围 0～1；越小减弱越多，1 不减弱。开启时斜向位置纠偏协调双轴进度，减少中途折线；远Y接管同步收紧向量，可信横向运动维护独立保留。仍受最大步长约束。范围为0或强度1沿用原分轴控制，停止Runtime后修改。");
        slider_float_control(
            "soft_zone_min_strength", &app_config.aim.soft_zone_min_strength,
            0.0f, 1.0f, "%.2f");
        form_row(
            "最大步长",
            "限制每帧二维相对移动总 counts。基础追踪点始终在当前模型框内；启用预测时可移动到框外提前点，但历史动量不得背离当前控制点或越过它。");
        slider_float_control(
            "max_counts",
            &app_config.aim.max_counts_per_frame,
            1.0f, 200.0f, "%.0f");
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_prediction_form(AppConfig& app_config) {
    begin_config_panel("prediction_panel", "预测与延迟补偿");
    if (begin_form("prediction_form", 170.0f)) {
        form_row(
            "启用延迟补偿",
            "新生成的 App 配置默认开启。开启目标运动的延迟提前。关闭后，基础控制仍核算已发出但尚未反映到画面的命令，避免重复纠偏；控制延迟参数仍然生效。是否显示预测提前点由预测开关控制。");
        toggle_switch(
            "##enable_delay_compensation",
            &app_config.aim.enable_delay_compensation);
        form_row(
            "控制延迟",
            "控制时刻之后的固定延迟，单位 ms。所有开关组合均用它核算已发命令；应按实际设备测量设置，关闭目标提前时也不要将它改为零。");
        slider_float_control(
            "control_delay_ms", &app_config.aim.control_delay_ms,
            0.0f, 100.0f, "%.1f ms");
        form_row(
            "最大补偿延迟",
            "目标提前采用的最大补偿时长，单位 ms；不得小于控制延迟。它不截短基础控制对已发命令的记账时长。");
        slider_float_control(
            "max_delay_compensation_ms",
            &app_config.aim.max_delay_compensation_ms,
            0.0f, 100.0f, "%.1f ms");
        form_row(
            "最大补偿距离",
            "用于限制延迟补偿模式下的预测提前距离，以目标框对角线的百分比表示。预测关闭时不改变基础瞄点。");
        slider_float_control(
            "max_delay_compensation_percent",
            &app_config.aim.max_delay_compensation_percent,
            1.0f, 50.0f, "%.0f%%");
        form_row(
            "启用预测",
            "根据可靠背景与人物运动证据生成提前点；证据不足时回到基础追踪。当前背景观测只支持X轴提前，Y轴仍进行基础纠偏。关闭预测时瞄点保持基础点。");
        toggle_switch(
            "##enable_prediction", &app_config.aim.enable_prediction);
        form_row(
            "最大提前距离",
            "预测提前向量相对当前目标框对角线的最大比例；提前点允许位于目标框外，但不能越过该距离上限。预测关闭时可预先编辑，此项不生效。");
        slider_float_control(
            "max_prediction_lead_percent",
            &app_config.aim.max_prediction_lead_percent,
            1.0f, 50.0f, "%.0f%%");
        form_row(
            "目标短时丢失",
            "保留轨迹供重新关联；丢失期间停止移动输出，重新检测到目标后恢复。预测开关不改变此行为。");
        ImGui::TextWrapped("停止输出，等待重新检测");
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
