#include "overlay/overlay_impl_internal.h"
#include "debug/session_archive.h"
#include "log/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>

namespace {

using namespace overlay::detail;

struct StageTiming {
    const char* label = "";
    double milliseconds = 0.0;
};

} // namespace

void Overlay::Impl::clear_metric_history() noexcept {
    capture_fps_history.clear();
    total_latency_history.clear();
    target_confidence_history.clear();
    history_sequence = 0;
}

void Overlay::Impl::update_metric_history(
        const RuntimeSnapshot& snapshot) noexcept {
    const bool runtime_active =
        snapshot.state == RuntimeState::STARTING ||
        snapshot.state == RuntimeState::RUNNING;
    if (runtime_active && !history_runtime_active) {
        clear_metric_history();
    }
    history_runtime_active = runtime_active;
    if (!runtime_active || snapshot.last_sequence == 0 ||
        snapshot.last_sequence == history_sequence) {
        return;
    }
    if (history_sequence != 0 &&
        snapshot.last_sequence < history_sequence) {
        clear_metric_history();
    }
    history_sequence = snapshot.last_sequence;

    // 与正式报告保持一致：失败帧不进入成功样本曲线，避免把错误折叠为零耗时。
    if (snapshot.detection_status != DetectionStatus::SUCCESS ||
        snapshot.aim_status != AimStatus::SUCCESS) {
        return;
    }
    const auto nonnegative = [](double value) noexcept {
        return std::isfinite(value) && value > 0.0
            ? static_cast<float>(value)
            : 0.0f;
    };
    capture_fps_history.push(nonnegative(snapshot.capture_fps));
    total_latency_history.push(
        nonnegative(snapshot.last_profile.total_ms));
    const float confidence = snapshot.last_aim.has_target &&
                             std::isfinite(
                                 snapshot.last_aim.target.confidence)
        ? std::clamp(snapshot.last_aim.target.confidence, 0.0f, 1.0f)
        : 0.0f;
    target_confidence_history.push(confidence);
}

void Overlay::Impl::render_title_bar() {
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float width = ImGui::GetWindowWidth();
    draw_list->AddRectFilled(
        origin,
        ImVec2(origin.x + kSidebarWidth,
               origin.y + kWindowTitleBarHeight),
        ImGui::GetColorU32(rgba(kSidebar)));
    draw_list->AddRectFilled(
        ImVec2(origin.x + kSidebarWidth, origin.y),
        ImVec2(origin.x + width,
               origin.y + kWindowTitleBarHeight),
        ImGui::GetColorU32(rgba(kSurface)));
    draw_list->AddRectFilled(
        ImVec2(origin.x + kSidebarWidth,
               origin.y + kWindowTitleBarHeight),
        ImVec2(origin.x + width,
               origin.y + ImGui::GetWindowHeight()),
        ImGui::GetColorU32(rgba(kSurface)));
    const ImVec2 mark(origin.x + 10.0f, origin.y + 9.0f);
    constexpr float kMarkSize = 18.0f;
    draw_list->AddRectFilled(
        mark, ImVec2(mark.x + kMarkSize, mark.y + kMarkSize),
        ImGui::GetColorU32(raw_rgba(
            g_active_theme == UiTheme::DARK ? 0x2b2b2b : 0x1a1c1f)),
        4.0f);
    draw_list->AddLine(
        ImVec2(mark.x + 5.0f, mark.y + 5.0f),
        ImVec2(mark.x + 13.0f, mark.y + 13.0f),
        ImGui::GetColorU32(raw_rgba(kOnAccent)), 2.0f);
    draw_list->AddLine(
        ImVec2(mark.x + 13.0f, mark.y + 5.0f),
        ImVec2(mark.x + 5.0f, mark.y + 13.0f),
        ImGui::GetColorU32(raw_rgba(kOnAccent)), 2.0f);
    draw_list->AddCircleFilled(
        ImVec2(mark.x + 9.0f, mark.y + 9.0f), 1.8f,
        ImGui::GetColorU32(raw_rgba(kAccent)));
    draw_list->AddText(
        medium_font, 14.0f,
        ImVec2(origin.x + 36.0f, origin.y + 9.0f),
        ImGui::GetColorU32(rgba(kInk)), "Xen");

    const auto title_button = [&](const char* id,
                                  int index,
                                  bool danger,
                                  const char* help) {
        const float x = width -
            kTitleButtonWidth * static_cast<float>(3 - index);
        ImGui::SetCursorPos(ImVec2(x, 0.0f));
        ImGui::PushID(id);
        const bool pressed = ImGui::InvisibleButton(
            "button",
            ImVec2(kTitleButtonWidth, kWindowTitleBarHeight));
        ImGui::PopID();
        const bool hovered = ImGui::IsItemHovered();
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        if (hovered) {
            draw_list->AddRectFilled(
                minimum, maximum,
                ImGui::GetColorU32(
                    danger ? rgba(kDanger) : rgba(kNavHovered)));
        }
        const ImU32 icon_color = ImGui::GetColorU32(
            danger && hovered ? raw_rgba(kOnAccent) : rgba(kInk));
        const ImVec2 center(
            (minimum.x + maximum.x) * 0.5f,
            (minimum.y + maximum.y) * 0.5f);
        if (index == 0) {
            draw_list->AddLine(
                ImVec2(center.x - 5.0f, center.y + 3.0f),
                ImVec2(center.x + 5.0f, center.y + 3.0f),
                icon_color, 1.2f);
        } else if (index == 1) {
            if (IsZoomed(window)) {
                draw_list->AddRect(
                    ImVec2(center.x - 3.0f, center.y - 5.0f),
                    ImVec2(center.x + 5.0f, center.y + 3.0f),
                    icon_color, 0.0f, 0, 1.1f);
                draw_list->AddRect(
                    ImVec2(center.x - 5.0f, center.y - 3.0f),
                    ImVec2(center.x + 3.0f, center.y + 5.0f),
                    icon_color, 0.0f, 0, 1.1f);
            } else {
                draw_list->AddRect(
                    ImVec2(center.x - 5.0f, center.y - 5.0f),
                    ImVec2(center.x + 5.0f, center.y + 5.0f),
                    icon_color, 0.0f, 0, 1.1f);
            }
        } else {
            draw_list->AddLine(
                ImVec2(center.x - 4.5f, center.y - 4.5f),
                ImVec2(center.x + 4.5f, center.y + 4.5f),
                icon_color, 1.2f);
            draw_list->AddLine(
                ImVec2(center.x + 4.5f, center.y - 4.5f),
                ImVec2(center.x - 4.5f, center.y + 4.5f),
                icon_color, 1.2f);
        }
        show_help_tooltip(help);
        return pressed;
    };

    if (title_button("minimize", 0, false, "最小化 Xen 主控制台。")) {
        ShowWindow(window, SW_MINIMIZE);
    }
    if (title_button(
            "maximize", 1, false,
            "最大化窗口；已最大化时恢复到先前尺寸。")) {
        ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE);
    }
    if (title_button(
            "close", 2, true,
            "关闭 Xen；退出前会停止 Runtime、收口报告并解除物理输出。")) {
        close_requested = true;
    }
}

bool Overlay::Impl::nav_item(const char* label,
                             WorkspacePage page,
                             const char* help) {
    const bool selected = active_page == page;
    const float start_x = ImGui::GetCursorPosX();
    ImGui::SetCursorPosX(start_x + 4.0f);
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const ImVec2 size(
        std::max(80.0f, ImGui::GetContentRegionAvail().x - 8.0f),
        42.0f);
    ImGui::PushID(static_cast<int>(page));
    const bool pressed = ImGui::InvisibleButton("nav", size, ImGuiButtonFlags_EnableNav);
    const bool focused = ImGui::IsItemFocused() && ImGui::GetIO().NavVisible;
    ImGui::PopID();
    show_help_tooltip(help);

    const bool hovered = ImGui::IsItemHovered();
    if (selected || hovered) {
        ImGui::GetWindowDrawList()->AddRectFilled(
            position,
            ImVec2(position.x + size.x, position.y + size.y),
            ImGui::GetColorU32(
                rgba(selected ? kNavSelected : kNavHovered)),
            6.0f);
    }
    constexpr float kNavFontSize = 16.0f;
    ImGui::PushFont(medium_font);
    const ImVec2 text_size = ImGui::CalcTextSize(label);
    ImGui::PopFont();
    ImGui::GetWindowDrawList()->AddText(
        medium_font, kNavFontSize,
        ImVec2(position.x + (size.x - text_size.x) * 0.5f,
               position.y + (size.y - text_size.y) * 0.5f),
        ImGui::GetColorU32(
            rgba(selected ? kInk : kMutedInk)),
        label);
    if (focused) ImGui::GetWindowDrawList()->AddRect(
        position, ImVec2(position.x + size.x, position.y + size.y),
        ImGui::GetColorU32(ImGuiCol_NavCursor), 6.0f, 2.0f);
    if (pressed) {
        active_page = page;
        show_log_panel = false;
    }
    return pressed;
}

void Overlay::Impl::render_sidebar(const RuntimeSnapshot& snapshot) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kSidebar));
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 12.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::BeginChild(
        "sidebar", ImVec2(kSidebarWidth, 0.0f),
        ImGuiChildFlags_None,
        ImGuiWindowFlags_NoScrollbar);

    nav_item(
        "概览", WorkspacePage::OVERVIEW,
        "查看 Runtime 状态、分段延迟、模块健康、实时算法遥测与录像同步状态。");
    nav_item(
        "检测", WorkspacePage::DETECTION,
        "配置模型、推理后端、采集来源与检测阈值，并查看同帧 ROI 检测预览。");
    nav_item(
        "瞄准", WorkspacePage::AIM,
        "配置追踪手感、跟枪加速度、延迟补偿与预测控制参数。");
    nav_item(
        "辅助", WorkspacePage::AUXILIARY,
        "配置自动扳机、自动急停、自动压枪与身法辅助。");
    nav_item(
        "设置", WorkspacePage::SETTINGS,
        "配置键鼠后端、按键绑定、物理输出安全门、日志、统计和窗口偏好。");

    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::PushFont(small_font);
    if (ImGui::Selectable(show_dev_pages ? "v 开发工具" : "> 开发工具",
                          false, ImGuiSelectableFlags_None, ImVec2(0.0f, 24.0f))) {
        show_dev_pages = !show_dev_pages;
    }
    show_help_tooltip("按需展开采集、训练与调试工具页；日常对局无需打开。");
    ImGui::PopFont();
    if (show_dev_pages || active_page == WorkspacePage::COLLECTION ||
        active_page == WorkspacePage::TRAINING || active_page == WorkspacePage::DEBUG) {
        nav_item(
            "采集", WorkspacePage::COLLECTION,
            "按需保存原图与预标注素材；需要先启动 CPU 画面 Runtime。");
        nav_item(
            "训练", WorkspacePage::TRAINING,
            "检查素材、生成预标注、外部审核、导出数据集、离线训练和评估候选模型。");
        nav_item(
            "调试", WorkspacePage::DEBUG,
            "固定时长急停实验、输入回看、射击节奏、扳机调试、弹道工具及运行诊断。");
    }

    const float footer_y = ImGui::GetWindowHeight() - 72.0f;
    if (ImGui::GetCursorPosY() < footer_y) {
        ImGui::SetCursorPosY(footer_y);
    }
    ImGui::SetCursorPosX(16.0f);
    ImGui::PushFont(medium_font);
    status_dot_label(
        snapshot.output_armed ? "输出已武装" : "输出未武装",
        snapshot.output_armed ? rgba(kSuccess) : rgba(kMutedInk));
    ImGui::PopFont();
    ImGui::SetCursorPosX(16.0f);
    ImGui::PushFont(small_font);
    ImGui::TextColored(rgba(kFaintInk), "Xen 本地控制台");
    ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

void Overlay::Impl::render_global_bar(const RuntimeSnapshot& snapshot,
                                      OverlayActions& actions) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kSurface));
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::BeginChild(
        "global_bar", ImVec2(0.0f, kTopBarHeight),
        ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar);

    ImGui::SetCursorPosY(16.0f);
    if (snapshot.state == RuntimeState::RUNNING) {
        draw_badge(runtime_label(snapshot.state),
                   kSuccess, kSuccessSoft);
    } else if (snapshot.state == RuntimeState::FAILED) {
        draw_badge(runtime_label(snapshot.state),
                   kDanger, kDangerSoft);
    } else if (snapshot.state == RuntimeState::STARTING ||
               snapshot.state == RuntimeState::STOPPING) {
        draw_badge(runtime_label(snapshot.state),
                   kWarning, kWarningSoft);
    } else {
        draw_badge(runtime_label(snapshot.state),
                   kMutedInk, 0xeff1f3);
    }

    const float width = ImGui::GetWindowWidth();
    if (width >= 620.0f) {
        ImGui::SameLine(0.0f, 14.0f);
        ImGui::SetCursorPosY(19.0f);
        std::string_view provider = snapshot.provider.empty()
            ? "后端未就绪" : std::string_view(snapshot.provider);
        constexpr std::string_view suffix = "ExecutionProvider";
        if (provider.ends_with(suffix)) provider.remove_suffix(suffix.size());
        ImGui::TextColored(
            rgba(kMutedInk), "%.*s  |  %.1f FPS  |  P95 %.2f ms",
            static_cast<int>(provider.size()), provider.data(),
            snapshot.capture_fps, snapshot.pipeline_p95_ms);
    }

    constexpr float kButtonWidth = 64.0f;
    constexpr float kButtonGap = 8.0f;
    constexpr float kControlWidth =
        kButtonWidth * 3.0f + kButtonGap * 2.0f;
    ImGui::SetCursorPos(ImVec2(
        width - kControlWidth - 14.0f, 10.0f));

    const bool running = snapshot.state == RuntimeState::RUNNING ||
                         snapshot.state == RuntimeState::STARTING;
    if (running) {
        if (ImGui::Button("停止", ImVec2(kButtonWidth, 32.0f))) {
            actions.stop_requested = true;
        }
        show_help_tooltip(
            "停止整个 Runtime 管线并结束当前 Debug 报告；物理输出会立即解除。快捷键默认为 F8。");
    } else {
        ImGui::BeginDisabled(snapshot.state == RuntimeState::STOPPING);
        push_primary_button();
        if (ImGui::Button("启动", ImVec2(kButtonWidth, 32.0f))) {
            actions.start_requested = true;
        }
        show_help_tooltip(
            "使用当前已保存/编辑配置启动 Capture、Detector、Aim 和安全门；若配置允许物理输出，将在输入健康就绪后自动武装。快捷键默认为 F8。");
        pop_colored_button();
        ImGui::EndDisabled();
    }

    ImGui::SameLine(0.0f, kButtonGap);
    if (snapshot.output_armed) {
        if (ImGui::Button("解除", ImVec2(kButtonWidth, 32.0f))) {
            actions.runtime_intents.push_back(
                {RuntimeIntentType::DISARM_OUTPUT, false});
        }
        show_help_tooltip(
            "解除本次 Runtime 会话的物理输出武装并保持解除状态，直到再次手动武装或重启 Runtime；检测和瞄准计算继续运行。");
    } else {
        ImGui::BeginDisabled(!overlay::detail::output_arm_available(
            running,
            snapshot.emergency_stopped,
            snapshot.output_allowed_by_config,
            snapshot.input_healthy,
            snapshot.detector_reload_state ==
                DetectorReloadState::LOADING));
        if (ImGui::Button("武装", ImVec2(kButtonWidth, 32.0f))) {
            actions.runtime_intents.push_back(
                {RuntimeIntentType::ARM_OUTPUT, true});
        }
        show_help_tooltip(
            "在配置允许、Runtime 运行、输入健康可验证且急停正常时手动武装物理输出（启动后默认随输入健康自动武装；解除或复位急停后可由此重新武装）。");
        ImGui::EndDisabled();
    }

    ImGui::SameLine(0.0f, kButtonGap);
    push_danger_button();
    if (ImGui::Button("急停", ImVec2(kButtonWidth, 32.0f))) {
        actions.runtime_intents.push_back(
            {RuntimeIntentType::EMERGENCY_STOP, true});
    }
    show_help_tooltip(
        "立即锁存物理输出急停并解除武装；不会停止截图和检测，释放急停键后仍需在设置页手动复位。");
    pop_colored_button();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

void Overlay::Impl::render_page_heading(bool can_save, OverlayActions& actions) {
    ImGui::PushFont(small_font);
    ImGui::TextColored(
        rgba(kFaintInk), "%s",
        show_log_panel ? "LOG / RING BUFFER" : page_context(active_page));
    ImGui::PopFont();
    ImGui::PushFont(title_font);
    ImGui::TextUnformatted(
        show_log_panel ? "最近日志" : page_title(active_page));
    ImGui::PopFont();

    if (!show_log_panel && active_page != WorkspacePage::OVERVIEW &&
        active_page != WorkspacePage::COLLECTION &&
        active_page != WorkspacePage::TRAINING) {
        const float button_width = 96.0f;
        ImGui::SetCursorPos(ImVec2(
            ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - button_width, 12.0f));
        ImGui::BeginDisabled(!can_save);
        push_primary_button();
        if (ImGui::Button(
                "保存配置", ImVec2(button_width, 34.0f))) {
            actions.save_config_requested = true;
        }
        show_help_tooltip(
            "严格校验并保存当前配置；快捷键会立即重载，跨隔离运行时切换会先停止 Runtime 再重启目标 Worker。");
        pop_colored_button();
        ImGui::EndDisabled();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
}

void Overlay::Impl::render_notice(const char* id,
                                  const std::string& message,
                                  unsigned int foreground,
                                  unsigned int background) {
    if (message.empty()) return;
    const float text_width =
        std::max(80.0f, ImGui::GetContentRegionAvail().x - 24.0f);
    const float text_height = ImGui::CalcTextSize(
        message.c_str(), nullptr, false, text_width).y;
    const float notice_height = std::max(38.0f, text_height + 18.0f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(background));
    ImGui::PushStyleColor(ImGuiCol_Border, rgba(foreground, 0.20f));
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 9.0f));
    ImGui::BeginChild(
        id, ImVec2(0.0f, notice_height), ImGuiChildFlags_Borders,
        ImGuiWindowFlags_NoScrollbar);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_width);
    ImGui::TextColored(rgba(foreground), "%s", message.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
}

void Overlay::Impl::metric_tile(const char* id,
                                const char* label,
                                const char* value,
                                const ImVec4& value_color) {
    begin_surface(id, ImVec2(0.0f, 76.0f));
    ImGui::TextColored(rgba(kMutedInk), "%s", label);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::PushFont(medium_font);
    ImGui::TextColored(value_color, "%s", value);
    ImGui::PopFont();
    end_surface();
}

void Overlay::Impl::render_latency_panel(const RuntimeSnapshot& snapshot) {
    begin_surface("latency_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("延迟链路");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::TextColored(rgba(kFaintInk), "最近成功帧");
    ImGui::Dummy(ImVec2(0.0f, 5.0f));

    const PipelineProfile& profile = snapshot.last_profile;
    const std::array<StageTiming, 11> stages{{
        {"Capture", profile.capture_ms},
        {"Queue", profile.queue_ms},
        {"Preprocess", profile.detector.preprocess_ms},
        {"H2D", profile.detector.h2d_ms},
        {"GPU preprocess", profile.detector.gpu_preprocess_ms},
        {"Execution", profile.detector.execution_ms},
        {"D2H", profile.detector.d2h_ms},
        {"Postprocess", profile.detector.postprocess_ms},
        {"Aim", profile.aim.total_ms},
        {"Mouse", profile.mouse_ms},
        {"Total", profile.total_ms},
    }};
    double maximum = 0.0;
    float label_width = 0.0f;
    for (const auto& stage : stages)
        label_width = std::max(label_width, ImGui::CalcTextSize(stage.label).x);
    for (std::size_t index = 0; index + 1 < stages.size(); ++index) {
        maximum = std::max(maximum, stages[index].milliseconds);
    }

    if (ImGui::BeginTable(
            "latency_rows", 3, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "阶段", ImGuiTableColumnFlags_WidthFixed, label_width);
        ImGui::TableSetupColumn(
            "条形图", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(
            "耗时", ImGuiTableColumnFlags_WidthFixed, 72.0f);
        for (std::size_t index = 0; index < stages.size(); ++index) {
            const StageTiming& stage = stages[index];
            const bool total = index + 1 == stages.size();
            ImGui::TableNextRow(ImGuiTableRowFlags_None, 27.0f);
            ImGui::TableSetColumnIndex(0);
            ImGui::TextColored(
                total ? rgba(kInk) : rgba(kMutedInk),
                "%s", stage.label);
            ImGui::TableSetColumnIndex(1);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 7.0f);
            draw_timing_bar(
                stage.milliseconds,
                total ? std::max(maximum, stage.milliseconds) : maximum,
                total ? rgba(kSkill) : rgba(kAccent));
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%.3f ms", stage.milliseconds);
        }
        ImGui::EndTable();
    }
    ImGui::Dummy(ImVec2(0.0f, 5.0f));
    ImGui::PushTextWrapPos(0.0f);
    if (snapshot.control_latency_available) {
        ImGui::TextColored(
            rgba(kMutedInk),
            "Capture→鼠标后端完成：最近 %.3f ms | P50 %.3f ms | P95 %.3f ms | 样本 %zu",
            snapshot.control_latency_last_ms,
            snapshot.control_latency_p50_ms,
            snapshot.control_latency_p95_ms,
            snapshot.control_latency_sample_count);
    } else {
        ImGui::TextColored(
            rgba(kFaintInk),
            "Capture→鼠标后端完成：尚无样本（不等于协议 ACK 或物理效果）");
    }
    ImGui::PopTextWrapPos();
    end_surface();
}

void Overlay::Impl::render_module_panel(const RuntimeSnapshot& snapshot) {
    begin_surface("module_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("运行检查");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 5.0f));

    if (ImGui::BeginTable(
            "module_rows", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "模块", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn(
            "状态", ImGuiTableColumnFlags_WidthStretch, 1.1f);
#define XEN_MODULE_ROW(name, value, color) \
        ImGui::TableNextRow(ImGuiTableRowFlags_None, 26.0f); \
        ImGui::TableSetColumnIndex(0); \
        ImGui::TextColored(rgba(kMutedInk), "%s", name); \
        ImGui::TableSetColumnIndex(1); \
        status_dot_label(value, color)
        XEN_MODULE_ROW(
            "Capture", CaptureStatusName(snapshot.capture_status),
            capture_color(snapshot.capture_status));
        XEN_MODULE_ROW(
            "Detector", DetectionStatusName(snapshot.detection_status),
            detector_color(snapshot.detection_status));
        XEN_MODULE_ROW(
            "Aim", AimStatusName(snapshot.aim_status),
            aim_color(snapshot.aim_status));
        XEN_MODULE_ROW(
            "Mouse", MouseStatusName(snapshot.mouse_status),
            mouse_color(snapshot.mouse_status));
#undef XEN_MODULE_ROW
        ImGui::EndTable();
    }
    end_surface();
}

void Overlay::Impl::render_activity_panel(const RuntimeSnapshot& snapshot) {
    begin_surface("activity_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("帧与目标");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    if (ImGui::BeginTable(
            "activity_rows", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "项目", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(
            "数值", ImGuiTableColumnFlags_WidthFixed, 88.0f);
#define XEN_COUNTER_ROW(label, value) \
        ImGui::TableNextRow(ImGuiTableRowFlags_None, 18.0f); \
        ImGui::TableSetColumnIndex(0); \
        ImGui::TextColored(rgba(kMutedInk), "%s", label); \
        ImGui::TableSetColumnIndex(1); \
        ImGui::Text("%llu", static_cast<unsigned long long>(value))
        XEN_COUNTER_ROW("已采集", snapshot.captured_frames);
        XEN_COUNTER_ROW("已处理", snapshot.processed_frames);
        XEN_COUNTER_ROW("采集端淘汰", snapshot.source_dropped_frames);
        XEN_COUNTER_ROW("DXGI 重建", snapshot.duplication_recoveries);
        XEN_COUNTER_ROW("传输丢帧", snapshot.transport_dropped_frames);
        XEN_COUNTER_ROW("传输异常", snapshot.transport_invalid_packets);
        XEN_COUNTER_ROW("覆盖丢帧", snapshot.overwritten_frames);
        XEN_COUNTER_ROW("失败帧", snapshot.failed_frames);
        XEN_COUNTER_ROW("鼠标命令", snapshot.mouse_commands);
#undef XEN_COUNTER_ROW
        ImGui::EndTable();
    }

    ImGui::Separator();
    if (snapshot.last_aim.has_target) {
        ImGui::Text(
            "Track %llu  /  %.3f",
            static_cast<unsigned long long>(
                snapshot.last_aim.target.track_id),
            snapshot.last_aim.target.confidence);
        ImGui::TextColored(
            rgba(kMutedInk), "%.1f, %.1f  /  %s",
            snapshot.last_aim.target.aim_x,
            snapshot.last_aim.target.aim_y,
            snapshot.last_aim.target.predicted ? "预测" : "观测");
    } else {
        ImGui::TextColored(rgba(kFaintInk), "当前无目标");
    }
    end_surface();
}

float Overlay::Impl::metric_history_value(void* data, int index) noexcept {
    const auto* history = static_cast<const OverlayMetricHistory*>(data);
    return history->at(static_cast<std::size_t>(index));
}

void Overlay::Impl::render_metric_plot(const char* id,
                                       const char* label,
                                       const char* value_format,
                                       OverlayMetricHistory& history,
                                       float scale_floor,
                                       float fixed_scale_max,
                                       unsigned int color) {
    ImGui::PushID(id);
    const float column_right =
        ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::TextColored(rgba(kMutedInk), "%s", label);
    char value[32]{};
    std::snprintf(
        value, std::size(value), value_format, history.latest());
    const float value_width = ImGui::CalcTextSize(value).x;
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(
        ImGui::GetCursorPosX(),
        column_right - value_width));
    ImGui::Text("%s", value);

    if (history.empty()) {
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 size(ImGui::GetContentRegionAvail().x, 62.0f);
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        draw_list->AddRectFilled(
            origin, ImVec2(origin.x + size.x, origin.y + size.y),
            ImGui::GetColorU32(rgba(kFieldSurface)), 6.0f);
        draw_list->AddRect(
            origin, ImVec2(origin.x + size.x, origin.y + size.y),
            ImGui::GetColorU32(rgba(kBorder)), 6.0f);
        const char* empty_text = "等待成功帧";
        const ImVec2 text_size = ImGui::CalcTextSize(empty_text);
        draw_list->AddText(
            ImVec2(origin.x + (size.x - text_size.x) * 0.5f,
                   origin.y + (size.y - text_size.y) * 0.5f),
            ImGui::GetColorU32(rgba(kFaintInk)), empty_text);
        ImGui::Dummy(size);
    } else {
        const float scale_max = fixed_scale_max > 0.0f
            ? fixed_scale_max
            : history.maximum(scale_floor) * 1.10f;
        ImGui::PushStyleColor(ImGuiCol_PlotLines, rgba(color));
        ImGui::PlotLines(
            "##history", metric_history_value,
            &history,
            static_cast<int>(history.size()), 0, nullptr,
            0.0f, scale_max,
            ImVec2(ImGui::GetContentRegionAvail().x, 62.0f));
        ImGui::PopStyleColor();
    }
    ImGui::PopID();
}

void Overlay::Impl::render_history_panel() {
    begin_surface("metric_history_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("实时历史");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::PushFont(small_font);
    ImGui::TextColored(
        rgba(kFaintInk), "最近 256 个成功帧 / UI 观测");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 3.0f));

    if (ImGui::BeginTable(
            "metric_history_columns", 3,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        render_metric_plot(
            "capture_fps", "采集 FPS", "%.1f",
            capture_fps_history, 10.0f, 0.0f, kSuccess);
        ImGui::TableSetColumnIndex(1);
        render_metric_plot(
            "total_latency", "端到端延迟", "%.2f ms",
            total_latency_history, 1.0f, 0.0f, kSkill);
        ImGui::TableSetColumnIndex(2);
        render_metric_plot(
            "target_confidence", "目标置信度", "%.3f",
            target_confidence_history, 1.0f, 1.0f, kAccentStrong);
        ImGui::EndTable();
    }
    end_surface();
}

void Overlay::Impl::render_log_panel() {
    const auto lines = Log::get_ring_buffer(64);

    const float height = std::max(
        160.0f, ImGui::GetContentRegionAvail().y);
    begin_surface("recent_log_panel", ImVec2(0.0f, height));
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("运行日志");
    ImGui::PopFont();
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::PushFont(small_font);
    ImGui::TextColored(rgba(kFaintInk), "最近 %zu 条", lines.size());
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 40.0f);
    if (ImGui::Button("×##close_log_panel", ImVec2(24.0f, 22.0f))) {
        show_log_panel = false;
    }
    show_help_tooltip("关闭最近日志面板并返回当前功能页；不会清空日志环形缓冲区。");
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    const bool filter_changed = render_log_filter(log_filter);
    render_log_entries(lines, rgba(kFaintInk),
        log_scroll_to_latest || filter_changed, log_filter.data());
    log_scroll_to_latest = false;
    end_surface();
}

void Overlay::Impl::render_algorithm_telemetry_panel(
        const RuntimeSnapshot& snapshot,
        const SessionArchiveStatus* archive_status) {
    begin_surface("algorithm_telemetry_sync_panel", ImVec2(0.0f, 134.0f));
    ImGui::PushFont(medium_font);
    ImGui::TextUnformatted("实时算法遥测与录像同步");
    ImGui::PopFont();
    show_help_tooltip("只读展示当前帧 Aim 追踪/预测/背景光流状态与主辅机录像同步归档进度，不修改任何控制参数。");
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    if (ImGui::BeginTable("algo_sync_grid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const auto& target = snapshot.last_aim.target;
        const auto& ctrl = snapshot.last_aim.control;
        if (snapshot.last_aim.has_target) {
            ImGui::Text("轨迹 #%llu (%s)  速度: (%.1f, %.1f) px/s",
                static_cast<unsigned long long>(target.track_id),
                track_state_label(target.state),
                target.velocity_x, target.velocity_y);
            show_help_tooltip("当前锁定目标的跟踪 ID、确认状态与检测 ROI 像素速度。");
            ImGui::Text("提前量: (%.2f, %.2f) px  %s  残差角色: %s",
                target.lead_x, target.lead_y,
                target.lead_active ? "[预测激活]" : "[基础追踪]",
                ctrl.residual_role_x ? "开启" : "关闭");
            show_help_tooltip("预测层当前 X/Y 提前偏移与控制残差角色状态；死区静默时不发鼠标命令。");
        } else {
            ImGui::TextColored(rgba(kMutedInk), "轨迹: 无活动目标  背景光流: %s",
                AimBackgroundMotionUseName(ctrl.background_motion_use_x));
            show_help_tooltip("当前未选中有效目标；背景光流使用状态仅在目标追踪时更新。");
            ImGui::TextColored(rgba(kMutedInk), "控制状态: %s  幻影头过滤: %llu",
                ctrl.deadzone_quiet ? "死区静默" : "待命",
                static_cast<unsigned long long>(snapshot.filtered_phantom_head_count));
            show_help_tooltip("显示控制器是否处于死区静默以及累计过滤的巨型幻影框数量。");
        }

        ImGui::TableSetColumnIndex(1);
        if (archive_status && archive_status->active) {
            ImGui::TextColored(rgba(kSuccess), "会话归档: 录制中  样本: %llu / 段: %llu",
                static_cast<unsigned long long>(archive_status->written_samples),
                static_cast<unsigned long long>(archive_status->written_segments));
            show_help_tooltip("当前会话已落盘的帧样本数与分段文件数，用于与主机录像联合对时分析。");
            ImGui::Text("同步打点: %llu  丢弃样本: %llu",
                static_cast<unsigned long long>(archive_status->marker_count),
                static_cast<unsigned long long>(archive_status->dropped_samples));
            show_help_tooltip("已成功发布的视频同步/异常标记数量与队列丢弃样本计数。");
        } else {
            ImGui::TextColored(rgba(kMutedInk), "会话归档: 未启用或空闲");
            show_help_tooltip("开启「详细记录」并运行后，将自动记录可与录像联合分析的会话日志。");
            if (archive_status && !archive_status->last_error.empty()) {
                ImGui::TextColored(rgba(kWarning), "归档提示: %s", archive_status->last_error.c_str());
                show_help_tooltip("最近一次会话归档或视频同步的告警信息。");
            } else {
                ImGui::TextColored(rgba(kMutedInk), "录像同步: 等待主机 Ctrl+F7 打点");
                show_help_tooltip("主机录制器开启后通过 5015 /sync-marker.json 提交双向对时锚点。");
            }
        }
        ImGui::EndTable();
    }
    end_surface();
}

void Overlay::Impl::render_overview(const RuntimeSnapshot& snapshot,
                                    const SessionArchiveStatus* archive_status) {
    char fps[32]{};
    char p95[32]{};
    std::snprintf(fps, std::size(fps), "%.1f FPS", snapshot.capture_fps);
    std::snprintf(
        p95, std::size(p95), "%.2f ms", snapshot.pipeline_p95_ms);
    const char* output = snapshot.emergency_stopped
        ? "急停锁定"
        : snapshot.visual_output_blocked ? "视觉输出阻断"
        : snapshot.output_armed
            ? "已武装"
            : snapshot.output_allowed_by_config
                ? "等待武装"
                : "配置禁用";
    const ImVec4 output_color = snapshot.emergency_stopped
        ? rgba(kDanger)
        : snapshot.visual_output_blocked ? rgba(kWarning)
        : snapshot.output_armed
            ? rgba(kSuccess)
            : snapshot.output_allowed_by_config
                ? rgba(kWarning)
                : rgba(kMutedInk);

    const int columns =
        ImGui::GetContentRegionAvail().x >= 610.0f ? 4 : 2;
    if (ImGui::BeginTable(
            "metric_grid", columns,
            ImGuiTableFlags_SizingStretchSame)) {
        const std::array<const char*, 4> ids{{
            "metric_runtime", "metric_fps",
            "metric_latency", "metric_output"}};
        const std::array<const char*, 4> labels{{
            "运行状态", "采集速率", "P95 端到端", "物理输出"}};
        const std::array<const char*, 4> values{{
            runtime_label(snapshot.state), fps, p95, output}};
        const std::array<ImVec4, 4> colors{{
            runtime_color(snapshot.state),
            snapshot.capture_fps > 0.0 ? rgba(kSuccess) : rgba(kMutedInk),
            snapshot.pipeline_p95_ms > 0.0
                ? rgba(kAccentStrong) : rgba(kMutedInk),
            output_color}};
        for (std::size_t index = 0; index < ids.size(); ++index) {
            if (index % static_cast<std::size_t>(columns) == 0) {
                ImGui::TableNextRow();
            }
            ImGui::TableSetColumnIndex(
                static_cast<int>(index %
                                 static_cast<std::size_t>(columns)));
            metric_tile(
                ids[index], labels[index], values[index], colors[index]);
        }
        ImGui::EndTable();
    }
    ImGui::Dummy(ImVec2(0.0f, 6.0f));

    const bool two_columns =
        ImGui::GetContentRegionAvail().x >= 650.0f;
    if (two_columns && ImGui::BeginTable(
            "overview_body", 2,
            ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "延迟", ImGuiTableColumnFlags_WidthStretch, 1.65f);
        ImGui::TableSetupColumn(
            "状态", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        render_latency_panel(snapshot);
        ImGui::TableSetColumnIndex(1);
        render_module_panel(snapshot);
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        render_activity_panel(snapshot);
        ImGui::EndTable();
    } else {
        render_latency_panel(snapshot);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_module_panel(snapshot);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_activity_panel(snapshot);
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_algorithm_telemetry_panel(snapshot, archive_status);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_history_panel();
}
