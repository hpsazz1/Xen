#include "overlay/overlay_impl_internal.h"
#include "debug/session_archive.h"
#include "model_workspace/loaded_model_schema.h"

#include <array>
#include <cstddef>
#include <string>

#include <misc/cpp/imgui_stdlib.h>

using namespace overlay::detail;

void Overlay::Impl::render_settings(AppConfig& app_config, bool can_edit) {
    ImGui::BeginDisabled(!can_edit);
    const bool two_columns =
        ImGui::GetContentRegionAvail().x >= 650.0f;
    if (two_columns && ImGui::BeginTable(
            "settings_columns", 2,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        render_runtime_settings(app_config);
        ImGui::TableSetColumnIndex(1);
        render_ui_settings(app_config);
        ImGui::EndTable();
    } else {
        render_runtime_settings(app_config);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_ui_settings(app_config);
    }
    ImGui::EndDisabled();
}

void Overlay::Impl::render_log_settings(
        AppConfig& app_config, OverlayActions& actions) {
    begin_config_panel("log_panel", "日志与运行记录");
    if (begin_form("log_form", 126.0f)) {
        form_row("详细运行记录",
            "默认关闭。开启后保存运行报告、会话归档和自动压枪记录；启停立即生效，关闭保留旧数据。停止运行后保存配置可保留选择；显式采集、输入录制和调试任务不受此开关影响。");
        if (ImGui::Checkbox("##diagnostics_enabled", &app_config.runtime.diagnostics_enabled))
            actions.diagnostics_enabled_changed = true;
        form_row(
            "输出等级",
            "控制最近日志、控制台和已启用的常规日志文件。选择最低等级并包含更严重的日志；无会停止新日志，已有记录保留。立即生效，停止运行后保存可保留；详细运行记录由上方开关独立控制。");
        constexpr std::array levels{
            LogLevel::OFF, LogLevel::ERROR, LogLevel::WARN, LogLevel::INFO};
        constexpr std::array labels{
            "无（不输出）", "错误（ERROR）", "警告及以上（WARN）", "信息及以上（INFO）"};
        const char* selected_label = "开发配置（TRACE / DEBUG）";
        for (std::size_t i = 0; i < levels.size(); ++i) {
            if (app_config.log.global_level == levels[i]) selected_label = labels[i];
        }
        if (ImGui::BeginCombo("##log_level", selected_label)) {
            for (std::size_t i = 0; i < levels.size(); ++i) {
                const bool selected = app_config.log.global_level == levels[i];
                if (ImGui::Selectable(labels[i], selected)) {
                    app_config.log.global_level = levels[i];
                    actions.log_level_changed = true;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndTable();
    }
    ImGui::TextWrapped("立即生效，保存配置后保留；关闭记录不会删除已有数据。");
    end_config_panel();
}

void Overlay::Impl::render_runtime_settings(AppConfig& app_config) {
    begin_config_panel("runtime_panel", "运行统计");
    if (begin_form("runtime_form", 126.0f)) {
        form_row(
            "分位数窗口",
            "Runtime 用于计算滚动延迟分位数的最近成功样本数量；失败帧单独计数，不进入 P50/P95。");
        slider_int_control(
            "profile_window",
            &app_config.runtime.profile_window,
            64, 4096);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_ui_settings(AppConfig& app_config) {
    begin_config_panel("ui_panel", "窗口与外观");
    if (begin_form("ui_form", 126.0f)) {
        form_row(
            "外观主题",
            "切换控制台浅色或深色配色；只影响界面显示，不改变 Runtime 或检测参数。");
        theme_selector("ui_theme", &app_config.ui.theme);
        form_row(
            "宽度",
            "主控制台启动时的客户区宽度；仍受最小窗口尺寸约束并可在运行时拖动缩放。");
        ImGui::InputInt("##ui_width", &app_config.ui.width);
        form_row(
            "高度",
            "主控制台启动时的客户区高度；仍受最小窗口尺寸约束并可在运行时拖动缩放。");
        ImGui::InputInt("##ui_height", &app_config.ui.height);
        form_row(
            "垂直同步",
            "控制 Overlay 交换链 Present 是否等待显示器垂直同步；不改变 Capture、Detector 或控制线程频率。");
        toggle_switch(
            "##enable_vsync", &app_config.ui.enable_vsync);
        form_row(
            "移动数据显示",
            "独立顶层只读 HUD：显示输入模型估计的水平/垂直速度、按键、最近开火估计速度与 setpos 34% 参考判定；不参与 Aim、扳机或急停许可。输入监视不可用时，Win32 后端可用 OS 按键作为仅显示回退，KMBOX/MAKCU 不启用该回退。");
        toggle_switch(
            "##movement_hud_enabled", &app_config.ui.movement_hud_enabled);
        form_row(
            "移动 HUD 横坐标 / 像素",
            "屏幕坐标，范围 -16384～16384；显示时限制在虚拟桌面范围内。HUD 点击穿透，位置在此或配置文件修改；仅在该模块启用时可见。");
        ImGui::InputInt(
            "##movement_hud_x", &app_config.ui.movement_hud_x);
        form_row(
            "移动 HUD 纵坐标 / 像素",
            "屏幕坐标，范围 -16384～16384；显示时限制在虚拟桌面范围内。修改后仅影响只读 HUD 的位置，不改变游戏输入。");
        ImGui::InputInt(
            "##movement_hud_y", &app_config.ui.movement_hud_y);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::workspace_button(
        const char* label, const char* help,
        model_workspace::Action action, bool enabled,
        OverlayActions& actions) {
    ImGui::BeginDisabled(!enabled);
    if (ImGui::Button(label)) actions.workspace_action = action;
    show_help_tooltip(help);
    ImGui::EndDisabled();
}

void Overlay::Impl::workspace_status(
        const model_workspace::Snapshot& workspace,
        OverlayActions& actions) {
    // 两页共用同一个后台作业；恢复入口先于长消息和表单，且不随训练区折叠。
    if (workspace.job_operation.empty() && !workspace.job_running)
        ImGui::TextDisabled("尚未启动后台作业");
    else
        ImGui::TextWrapped("作业：%s / %s", workspace.job_operation.c_str(), workspace.job_state.c_str());
    workspace_button("取消后台作业", "请求终止当前后台作业；保留已有产物和记录用于排查，不把取消结果视为成功。", model_workspace::Action::CANCEL_JOB, workspace.job_running, actions);
    ImGui::SameLine();
    workspace_button("打开当前作业", "打开当前作业目录，查看 process.log、status.json 和本次产物；失败或取消后仍可排查。", model_workspace::Action::OPEN_JOB_DIRECTORY, !workspace.job_directory.empty(), actions);
    ImGui::SameLine();
    workspace_button("保存采集与训练设置", "保存独立模型工作区设置，不写入 Runtime 的 config.ini。", model_workspace::Action::SAVE_SETTINGS,
        !workspace.job_running && !workspace.collection.active && !workspace.collection.draining, actions);
    render_notice("job_message", workspace.job_message,
        workspace.job_state == "FAILED" ? kDanger : kMutedInk,
        workspace.job_state == "FAILED" ? kDangerSoft : kFieldSurface);
    render_notice("workspace_notice", workspace.message, kAccentStrong, kAccentSoft);
    render_notice("collection_error", workspace.collection.error, kDanger, kDangerSoft);
    if (!workspace.job_directory.empty())
        ImGui::TextWrapped("作业目录：%s", workspace.job_directory.c_str());
    if (!workspace.candidate_path.empty())
        ImGui::TextWrapped("候选模型：%s", workspace.candidate_path.c_str());
    ImGui::Separator();
}

void Overlay::Impl::render_collection(
        const RuntimeSnapshot& runtime,
        model_workspace::Settings& settings,
        const model_workspace::Snapshot& workspace,
        OverlayActions& actions) {
    using Action = model_workspace::Action;
    const auto& collection = workspace.collection;
    const bool cpu_running = runtime.state == RuntimeState::RUNNING &&
        runtime.detector_reload_state != DetectorReloadState::LOADING &&
        !runtime.d3d11_cuda_interop && !runtime.d3d11_directml_interop;
    const bool idle = !collection.active && !collection.draining && !workspace.job_running;
    const auto schema_state = model_workspace::loaded_schema_state(
        settings.schema_model_path, settings.schema_model_sha256, settings.class_names,
        settings.class_schema_confirmed, runtime.active_model_path,
        runtime.active_model_sha256, runtime.active_model_class_names);

    begin_config_panel("collection_simple_panel", "训练素材采集");
    ImGui::TextWrapped("采集目录已固化至程序目录 cache/datasets，启动 Runtime 后默认自动开启。");
    ImGui::Spacing();
    if (collection.active) {
        push_danger_button();
        if (ImGui::Button("停止采集", ImVec2(140.0f, 34.0f))) {
            actions.workspace_action = Action::STOP_COLLECTION;
        }
        pop_colored_button();
    } else {
        const bool can_start = idle && cpu_running && settings.class_schema_confirmed &&
            schema_state != model_workspace::LoadedSchemaState::NAMES_MISMATCH;
        ImGui::BeginDisabled(!can_start);
        push_primary_button();
        if (ImGui::Button("开始采集", ImVec2(140.0f, 34.0f))) {
            actions.workspace_action = Action::START_COLLECTION;
        }
        pop_colored_button();
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    workspace_button("打开素材目录", "打开程序目录下的 cache/datasets 素材目录。", Action::OPEN_DATA_DIRECTORY,
        !settings.root_directory.empty(), actions);
    if (schema_state != model_workspace::LoadedSchemaState::MATCHED &&
        schema_state != model_workspace::LoadedSchemaState::UNAVAILABLE &&
        schema_state != model_workspace::LoadedSchemaState::NAMES_INVALID &&
        idle && cpu_running) {
        ImGui::SameLine();
        workspace_button("同步当前模型类别", "换模型后一键同步当前已加载 ONNX 的类别映射。",
            Action::SYNC_LOADED_MODEL_SCHEMA, true, actions);
    }
    ImGui::Spacing();
    render_notice("collection_error", workspace.collection.error, kDanger, kDangerSoft);
    render_notice("workspace_notice", workspace.message, kAccentStrong, kAccentSoft);
    ImGui::Text("采集状态：%s", collection.draining ? "正在完成写入" : collection.active ? "采集中" : "未采集");
    ImGui::Text("已保存：%llu 张 | 排队：%llu | 去重：%llu | 写入：%.2f MiB",
        static_cast<unsigned long long>(collection.saved),
        static_cast<unsigned long long>(collection.queued),
        static_cast<unsigned long long>(collection.duplicates),
        static_cast<double>(collection.bytes) / (1024.0 * 1024.0));
    ImGui::TextDisabled("保存目录：%s", settings.root_directory.c_str());
    end_config_panel();
}

void Overlay::Impl::render_workspace(
        const RuntimeSnapshot& snapshot,
        const std::shared_ptr<const RuntimePreviewFrame>& preview,
        const OverlayModelCatalog& model_catalog,
        const OverlayBackendCatalog& backend_catalog,
        AppConfig& app_config,
        model_workspace::Settings& workspace_settings,
        const model_workspace::Snapshot& workspace_snapshot,
        const std::string& app_message,
        OverlayActions& actions,
        const debug_session::Snapshot* debug_snapshot,
        const SessionArchiveStatus* archive_status) {
    const bool can_edit = editable(snapshot) && !(debug_snapshot && debug_snapshot->busy);
    const bool can_save = can_edit ||
        (active_page == WorkspacePage::DETECTION &&
         snapshot.state == RuntimeState::RUNNING &&
         snapshot.detector_reload_state !=
             DetectorReloadState::LOADING);
    const WorkspacePage capture_page =
        (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP ||
         hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP_RELEASE ||
         hotkey_binding_target == HotkeyBindingTarget::TRIGGER)
            ? WorkspacePage::AUXILIARY : WorkspacePage::SETTINGS;
    if (hotkey_capture_state.active &&
        (active_page != capture_page || !can_edit || show_log_panel)) {
        hotkey_capture_state = {};
        hotkey_binding_target = HotkeyBindingTarget::NONE;
        hotkey_capture_message.clear();
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kSurface));
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 16.0f));
    ImGui::BeginChild(
        "content", ImVec2(0.0f, 0.0f),
        ImGuiChildFlags_AlwaysUseWindowPadding);

    render_page_heading(can_save, actions);
    render_notice(
        "app_notice", app_message, kAccentStrong, kAccentSoft);
    render_notice(
        "runtime_error", snapshot.last_error, kDanger, kDangerSoft);
    render_notice(
        "gsi_error", snapshot.gsi_error, kWarning, kWarningSoft);
    render_notice(
        "detector_reload_error", snapshot.detector_reload_error,
        kDanger, kDangerSoft);

    if (archive_status) {
        ImGui::BeginDisabled(!app_config.runtime.diagnostics_enabled || !archive_status->active);
        if (ImGui::Button("标记异常")) actions.anomaly_mark_requested = true;
        show_help_tooltip(app_config.runtime.diagnostics_enabled
            ? "标记当前时刻，关联前后各30秒的数据；默认快捷键F9。需要正在记录，不改变武装或发送输入。"
            : "详细运行记录已关闭；可在设置页开启后再标记异常。");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (!app_config.runtime.diagnostics_enabled) ImGui::TextDisabled("详细运行记录已关闭");
        else ImGui::TextWrapped("归档%s | 已保存 %llu 段 / %llu 帧 | 标记 %llu",
            archive_status->active ? "进行中" : "已停止",
            static_cast<unsigned long long>(archive_status->written_segments),
            static_cast<unsigned long long>(archive_status->written_samples),
            static_cast<unsigned long long>(archive_status->marker_count));
        if (archive_status->dropped_samples || archive_status->trigger_events_dropped || archive_status->dropped_batches) {
            ImGui::TextColored(rgba(kDanger), "归档缺口：帧 %llu，事件 %llu，批次 %llu",
                static_cast<unsigned long long>(archive_status->dropped_samples),
                static_cast<unsigned long long>(archive_status->trigger_events_dropped),
                static_cast<unsigned long long>(archive_status->dropped_batches));
        }
        render_notice("archive_error", archive_status->last_error, kDanger, kDangerSoft);
    }

    if (show_log_panel) {
        render_log_panel();
    } else {
        switch (active_page) {
            case WorkspacePage::OVERVIEW:
                render_overview(snapshot, archive_status);
                break;
            case WorkspacePage::DETECTION:
                render_detection_config(
                    snapshot, preview, model_catalog, backend_catalog,
                    app_config, can_edit, actions);
                break;
            case WorkspacePage::AIM:
                render_aim_config(snapshot, app_config, can_edit);
                break;
            case WorkspacePage::AUXILIARY:
                render_auxiliary_config(snapshot, app_config, can_edit, actions);
                break;
            case WorkspacePage::COLLECTION:
                render_collection(snapshot, workspace_settings, workspace_snapshot, actions);
                break;
            case WorkspacePage::SETTINGS:
                // 记录与日志可实时切换，放在设置首屏，不进入设备参数编辑锁。
                render_log_settings(app_config, actions);
                ImGui::Dummy(ImVec2(0.0f, 8.0f));
                recoil_panel.render_connections(app_config, can_edit);
                render_input_config(
                    snapshot, app_config, can_edit, actions);
                ImGui::Dummy(ImVec2(0.0f, 12.0f));
                render_settings(app_config, can_edit);
                break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}
