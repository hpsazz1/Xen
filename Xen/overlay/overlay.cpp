#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "overlay/overlay.h"
#include "config/hotkey_config_internal.h"
#include "config/ui_palette.h"
#include "model_workspace/loaded_model_schema.h"
#include "overlay/overlay_internal.h"
#include "overlay/imgui_lifecycle_internal.h"
#include "overlay/log_panel_internal.h"
#include "overlay/model_selector_internal.h"
#include "overlay/recoil_panel.h"
#include "overlay/input_training_panel.h"
#include "overlay/debug_panel.h"
#include "overlay/movement_panel.h"
#include "overlay/movement_hud.h"
#include "overlay/movement_hud_model.h"
#include "debug/session_archive.h"
#include "weapon/weapon_catalog.h"

#include "log/log.h"

#include <Windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <wrl/client.h>

#ifdef ERROR
#undef ERROR
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <misc/cpp/imgui_stdlib.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

namespace {

using Microsoft::WRL::ComPtr;

// 主窗口和原生HUD共享唯一调色板，具体RGB映射只维护一处。
using namespace xen_ui;

constexpr float kTopBarHeight = 56.0f;
constexpr float kSidebarWidth = 152.0f;
constexpr float kPanelRounding = 8.0f;
constexpr float kWindowTitleBarHeight = 36.0f;
constexpr float kTitleButtonWidth = 44.0f;
constexpr int kResizeBorder = 6;
constexpr std::size_t kMetricHistoryCapacity = 256;
// 与 Xen/app/xen.rc 保持一致，用于标题栏和任务栏图标。
constexpr int kAppIconResourceId = 101;
constexpr wchar_t kMainWindowClass[] = L"XenCodexOverlay";
constexpr wchar_t kDetachedPreviewWindowClass[] =
    L"XenDetachedDetectionPreview";
constexpr int kDetachedPreviewMinimumWidth = 320;
constexpr int kDetachedPreviewMinimumHeight = 280;

using MetricHistory =
    overlay::detail::MetricHistory<kMetricHistoryCapacity>;

enum class WorkspacePage {
    OVERVIEW,
    DETECTION,
    COLLECTION,
    TRAINING,
    AIM,
    AUXILIARY,
    DEBUG,
    SETTINGS,
};

using HotkeyBindingTarget = config::detail::HotkeyTarget;

std::array<bool, 256> current_virtual_key_state() noexcept {
    std::array<bool, 256> result{};
    for (int virtual_key = 1; virtual_key <= 0xFF; ++virtual_key) {
        result[static_cast<std::size_t>(virtual_key)] =
            (GetAsyncKeyState(virtual_key) & 0x8000) != 0;
    }
    return result;
}

std::string virtual_key_name(int virtual_key) {
    if (virtual_key >= VK_NUMPAD0 && virtual_key <= VK_NUMPAD9)
        return "数字区 " + std::to_string(virtual_key - VK_NUMPAD0);
    switch (virtual_key) {
        case VK_LBUTTON: return "鼠标左键";
        case VK_RBUTTON: return "鼠标右键";
        case VK_MBUTTON: return "鼠标中键";
        case VK_XBUTTON1: return "鼠标侧键 1";
        case VK_XBUTTON2: return "鼠标侧键 2";
        case VK_MENU: return "Alt";
        case VK_LMENU: return "左 Alt";
        case VK_RMENU: return "右 Alt";
        case VK_ESCAPE: return "Esc";
        case VK_RIGHT: return "方向区 右";
        case VK_UP: return "方向区 上";
        case VK_DOWN: return "方向区 下";
        case VK_LEFT: return "方向区 左";
        default: break;
    }
    UINT scan_code = MapVirtualKeyW(
        static_cast<UINT>(virtual_key), MAPVK_VK_TO_VSC);
    const bool extended =
        virtual_key == VK_LEFT || virtual_key == VK_UP ||
        virtual_key == VK_RIGHT || virtual_key == VK_DOWN ||
        virtual_key == VK_PRIOR || virtual_key == VK_NEXT ||
        virtual_key == VK_END || virtual_key == VK_HOME ||
        virtual_key == VK_INSERT || virtual_key == VK_DELETE ||
        virtual_key == VK_DIVIDE || virtual_key == VK_NUMLOCK;
    wchar_t name[64]{};
    const LONG key_data = static_cast<LONG>(
        overlay::detail::make_key_name_lparam(scan_code, extended));
    if (GetKeyNameTextW(
            key_data, name, static_cast<int>(std::size(name))) > 0) {
        const int utf8_size = WideCharToMultiByte(
            CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr);
        if (utf8_size > 1) {
            std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
            WideCharToMultiByte(
                CP_UTF8, 0, name, -1, utf8.data(), utf8_size,
                nullptr, nullptr);
            utf8.pop_back();
            return utf8;
        }
    }
    return "VK " + std::to_string(virtual_key);
}

std::string format_hotkey_binding(const std::vector<int>& virtual_keys) {
    if (virtual_keys.empty()) return "未绑定";
    std::ostringstream stream;
    for (std::size_t index = 0; index < virtual_keys.size(); ++index) {
        if (index > 0) stream << " | ";
        stream << virtual_key_name(virtual_keys[index]);
    }
    return stream.str();
}

struct StageTiming {
    const char* label = "";
    double milliseconds = 0.0;
};

UiTheme g_active_theme = UiTheme::LIGHT;

unsigned int themed_rgb(unsigned int rgb) noexcept { return xen_ui::themed_rgb(g_active_theme,rgb); }

ImVec4 rgba(unsigned int rgb, float alpha = 1.0f) noexcept {
    rgb = themed_rgb(rgb);
    return ImVec4(
        static_cast<float>((rgb >> 16) & 0xff) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xff) / 255.0f,
        static_cast<float>(rgb & 0xff) / 255.0f,
        alpha);
}

ImVec4 raw_rgba(unsigned int rgb, float alpha = 1.0f) noexcept {
    return ImVec4(
        static_cast<float>((rgb >> 16) & 0xff) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xff) / 255.0f,
        static_cast<float>(rgb & 0xff) / 255.0f,
        alpha);
}

void apply_codex_theme(UiTheme theme) {
    g_active_theme = theme;
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = kPanelRounding;
    style.FrameRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 5.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 5.0f;
    style.WindowPadding = ImVec2(0.0f, 0.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.CellPadding = ImVec2(4.0f, 3.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(7.0f, 5.0f);
    style.IndentSpacing = 18.0f;
    style.ScrollbarSize = 11.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.FrameBorderSize = 1.0f;
    style.TabBorderSize = 0.0f;

    auto& colors = style.Colors;
    colors[ImGuiCol_Text] = rgba(kInk);
    colors[ImGuiCol_TextDisabled] = rgba(kMutedInk);
    colors[ImGuiCol_WindowBg] = rgba(kCanvas);
    colors[ImGuiCol_ChildBg] = rgba(kSurface);
    colors[ImGuiCol_PopupBg] = rgba(kSurface);
    colors[ImGuiCol_Border] = rgba(kBorder);
    colors[ImGuiCol_BorderShadow] = rgba(0x000000, 0.0f);
    colors[ImGuiCol_FrameBg] = rgba(kFieldSurface);
    colors[ImGuiCol_FrameBgHovered] = rgba(0xd9eaff);
    colors[ImGuiCol_FrameBgActive] = rgba(0xd8ebff);
    colors[ImGuiCol_TitleBg] = rgba(kSurface);
    colors[ImGuiCol_TitleBgActive] = rgba(kSurface);
    colors[ImGuiCol_MenuBarBg] = rgba(kSurface);
    colors[ImGuiCol_ScrollbarBg] = rgba(kCanvas);
    colors[ImGuiCol_ScrollbarGrab] = rgba(0xcbd1d8);
    colors[ImGuiCol_ScrollbarGrabHovered] = rgba(0xaeb7c3);
    colors[ImGuiCol_CheckMark] = rgba(kAccentStrong);
    colors[ImGuiCol_SliderGrab] = rgba(kAccent);
    colors[ImGuiCol_SliderGrabActive] = rgba(kAccentStrong);
    colors[ImGuiCol_Button] = rgba(0xe3e6e9);
    colors[ImGuiCol_ButtonHovered] = rgba(kAccentSoft);
    colors[ImGuiCol_ButtonActive] = rgba(0xd8ebff);
    colors[ImGuiCol_Header] = rgba(0xd9dde1);
    colors[ImGuiCol_HeaderHovered] = rgba(0xdde9f6);
    colors[ImGuiCol_HeaderActive] = rgba(0xcfe2f5);
    colors[ImGuiCol_Separator] = rgba(kBorder);
    colors[ImGuiCol_SeparatorHovered] = rgba(kAccent);
    colors[ImGuiCol_SeparatorActive] = rgba(kAccentStrong);
    colors[ImGuiCol_ResizeGrip] = rgba(kAccent, 0.20f);
    colors[ImGuiCol_ResizeGripHovered] = rgba(kAccent, 0.50f);
    colors[ImGuiCol_ResizeGripActive] = rgba(kAccent, 0.80f);
    colors[ImGuiCol_Tab] = rgba(0xf4f6f8);
    colors[ImGuiCol_TabHovered] = rgba(kAccentSoft);
    colors[ImGuiCol_TabSelected] = rgba(0xd8ebff);
    colors[ImGuiCol_PlotLines] = rgba(kAccent);
    colors[ImGuiCol_PlotHistogram] = rgba(kSkill);
    colors[ImGuiCol_TableHeaderBg] = rgba(0xf5f6f8);
    colors[ImGuiCol_TableBorderStrong] = rgba(kBorderStrong);
    colors[ImGuiCol_TableBorderLight] = rgba(kBorder);
    colors[ImGuiCol_TableRowBg] = rgba(kSurface);
    colors[ImGuiCol_TableRowBgAlt] = rgba(0xf8f9fa);
    colors[ImGuiCol_NavHighlight] = rgba(kAccent);
}

void apply_window_theme(HWND window, UiTheme theme) noexcept {
    if (!window) return;
    // 自绘标题栏负责双色分区；DWM 仅同步系统阴影和窗口边框语义。
    constexpr DWORD kUseImmersiveDarkMode = 20;
    constexpr DWORD kBorderColor = 34;
    const BOOL enabled = theme == UiTheme::DARK ? TRUE : FALSE;
    DwmSetWindowAttribute(
        window, kUseImmersiveDarkMode, &enabled, sizeof(enabled));

    const auto color_ref = [](unsigned int rgb) noexcept {
        return RGB(
            static_cast<BYTE>((rgb >> 16) & 0xff),
            static_cast<BYTE>((rgb >> 8) & 0xff),
            static_cast<BYTE>(rgb & 0xff));
    };
    const COLORREF border = color_ref(
        theme == UiTheme::DARK ? 0x2d2d2d : kBorder);
    DwmSetWindowAttribute(window, kBorderColor, &border, sizeof(border));
}

const char* page_title(WorkspacePage page) noexcept {
    switch (page) {
        case WorkspacePage::OVERVIEW: return "概览";
        case WorkspacePage::DETECTION: return "检测与画面来源";
        case WorkspacePage::COLLECTION: return "采集";
        case WorkspacePage::TRAINING: return "训练";
        case WorkspacePage::AIM: return "瞄准控制";
        case WorkspacePage::AUXILIARY: return "辅助";
        case WorkspacePage::DEBUG: return "调试";
        case WorkspacePage::SETTINGS: return "设置";
    }
    return "概览";
}

const char* page_context(WorkspacePage page) noexcept {
    switch (page) {
        case WorkspacePage::OVERVIEW: return "运行状态";
        case WorkspacePage::DETECTION: return "模型与画面";
        case WorkspacePage::COLLECTION: return "按需保存训练素材";
        case WorkspacePage::TRAINING: return "审核、训练与候选模型";
        case WorkspacePage::AIM: return "追踪与控制";
        case WorkspacePage::AUXILIARY: return "移动与辅助";
        case WorkspacePage::DEBUG: return "测试、回看与运行诊断";
        case WorkspacePage::SETTINGS: return "输入安全、运行与窗口";
    }
    return "运行状态";
}

const char* runtime_label(RuntimeState state) noexcept {
    switch (state) {
        case RuntimeState::STOPPED: return "已停止";
        case RuntimeState::STARTING: return "启动中";
        case RuntimeState::RUNNING: return "运行中";
        case RuntimeState::STOPPING: return "停止中";
        case RuntimeState::FAILED: return "运行故障";
    }
    return "未知";
}

ImVec4 runtime_color(RuntimeState state) noexcept {
    switch (state) {
        case RuntimeState::RUNNING: return rgba(kSuccess);
        case RuntimeState::STARTING:
        case RuntimeState::STOPPING: return rgba(kWarning);
        case RuntimeState::FAILED: return rgba(kDanger);
        case RuntimeState::STOPPED: return rgba(kMutedInk);
    }
    return rgba(kMutedInk);
}

ImVec4 capture_color(CaptureStatus status) noexcept {
    switch (status) {
        case CaptureStatus::READY:
        case CaptureStatus::FRAME:
        case CaptureStatus::NO_FRAME: return rgba(kSuccess);
        case CaptureStatus::CLOSED: return rgba(kMutedInk);
        default: return rgba(kDanger);
    }
}

ImVec4 detector_color(DetectionStatus status) noexcept {
    if (status == DetectionStatus::SUCCESS) return rgba(kSuccess);
    if (status == DetectionStatus::NOT_RUN) return rgba(kMutedInk);
    return rgba(kDanger);
}

const char* detector_reload_label(DetectorReloadState state) noexcept {
    switch (state) {
        case DetectorReloadState::IDLE: return "待命";
        case DetectorReloadState::LOADING: return "加载中";
        case DetectorReloadState::SUCCEEDED: return "已切换";
        case DetectorReloadState::FAILED: return "加载失败";
    }
    return "未知";
}

ImVec4 detector_reload_color(DetectorReloadState state) noexcept {
    switch (state) {
        case DetectorReloadState::SUCCEEDED: return rgba(kSuccess);
        case DetectorReloadState::LOADING: return rgba(kWarning);
        case DetectorReloadState::FAILED: return rgba(kDanger);
        case DetectorReloadState::IDLE: return rgba(kMutedInk);
    }
    return rgba(kMutedInk);
}

ImVec4 aim_color(AimStatus status) noexcept {
    if (status == AimStatus::SUCCESS) return rgba(kSuccess);
    if (status == AimStatus::NOT_RUN) return rgba(kMutedInk);
    return rgba(kDanger);
}

const char* track_state_label(TrackState state) noexcept {
    switch (state) {
        case TrackState::TENTATIVE: return "待确认";
        case TrackState::CONFIRMED: return "已确认";
        case TrackState::LOST: return "短时丢失";
    }
    return "未知";
}

ImVec4 mouse_color(MouseStatus status) noexcept {
    switch (status) {
        case MouseStatus::READY: return rgba(kSuccess);
        case MouseStatus::DISABLED: return rgba(kWarning);
        case MouseStatus::CLOSED: return rgba(kMutedInk);
        default: return rgba(kDanger);
    }
}

void status_dot_label(const char* text, const ImVec4& color) {
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const float line_height = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(cursor.x + 4.0f, cursor.y + line_height * 0.5f),
        3.5f, ImGui::GetColorU32(color));
    ImGui::Dummy(ImVec2(11.0f, line_height));
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::TextColored(color, "%s", text);
}

void draw_badge(const char* text,
                unsigned int foreground,
                unsigned int background) {
    const ImVec2 text_size = ImGui::CalcTextSize(text);
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const ImVec2 size(text_size.x + 18.0f, 24.0f);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(
        cursor, ImVec2(cursor.x + size.x, cursor.y + size.y),
        ImGui::GetColorU32(rgba(background)), 12.0f);
    draw_list->AddText(
        ImVec2(cursor.x + 9.0f,
               cursor.y + (size.y - text_size.y) * 0.5f),
        ImGui::GetColorU32(rgba(foreground)), text);
    ImGui::Dummy(size);
}

void push_primary_button() {
    ImGui::PushStyleColor(ImGuiCol_Button, rgba(kAccentStrong));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgba(0x0b64af));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgba(0x095897));
    ImGui::PushStyleColor(ImGuiCol_Text, raw_rgba(kOnAccent));
}

void push_danger_button() {
    ImGui::PushStyleColor(ImGuiCol_Button, rgba(kDanger));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgba(0xa6201e));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgba(0x8f1b19));
    ImGui::PushStyleColor(ImGuiCol_Text, raw_rgba(kOnAccent));
}

void pop_colored_button() {
    ImGui::PopStyleColor(4);
}

void begin_surface(const char* id, const ImVec2& size,
                   ImGuiChildFlags flags = ImGuiChildFlags_None) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kGroupSurface));
    ImGui::PushStyleColor(ImGuiCol_Border, rgba(kBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, kPanelRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
    ImGui::BeginChild(id, size, ImGuiChildFlags_Borders | flags);
}

void end_surface() {
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

bool begin_form(const char* id, float label_width = 148.0f) {
    if (!ImGui::BeginTable(
            id, 2,
            ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_BordersInnerH)) {
        return false;
    }
    ImGui::TableSetupColumn(
        "配置项", ImGuiTableColumnFlags_WidthFixed, label_width);
    ImGui::TableSetupColumn(
        "值", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

void show_help_tooltip(const char* help) {
    if (!help || *help == '\0' ||
        !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        return;
    }
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(help);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void help_marker(const char* help) {
    ImGui::SameLine(0.0f, 5.0f);
    ImGui::TextColored(rgba(kFaintInk), "?");
    show_help_tooltip(help);
}

void form_row(const char* label, const char* help) {
    ImGui::TableNextRow(ImGuiTableRowFlags_None, 36.0f);
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
        std::max(1.0f, ImGui::GetContentRegionAvail().x - ImGui::GetFontSize() - 5.0f));
    ImGui::TextColored(rgba(kMutedInk), "%s", label);
    ImGui::PopTextWrapPos();
    help_marker(help);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-1.0f);
}

bool toggle_switch(const char* id, bool* value) {
    constexpr ImVec2 kSize(38.0f, 22.0f);
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, kSize, ImGuiButtonFlags_EnableNav);
    const bool focused = ImGui::IsItemFocused() && ImGui::GetIO().NavVisible &&
        !(ImGui::GetItemFlags() & ImGuiItemFlags_Disabled);
    if (pressed) *value = !*value;

    const bool hovered = ImGui::IsItemHovered();
    const unsigned int track = *value
        ? (hovered ? 0x258ce8 : kAccent)
        : (hovered ? 0xc2c7cc : 0xcbd0d5);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(
        position, ImVec2(position.x + kSize.x, position.y + kSize.y),
        ImGui::GetColorU32(rgba(track)), kSize.y * 0.5f);
    const float knob_x = *value
        ? position.x + kSize.x - 11.0f
        : position.x + 11.0f;
    draw_list->AddCircleFilled(
        ImVec2(knob_x, position.y + 11.0f), 8.0f,
        ImGui::GetColorU32(raw_rgba(kOnAccent)));
    // 自绘背景之后再画焦点，避免键盘导航轮廓被轨道覆盖。
    if (focused) draw_list->AddRect(
        ImVec2(position.x - 2.0f, position.y - 2.0f),
        ImVec2(position.x + kSize.x + 2.0f, position.y + kSize.y + 2.0f),
        ImGui::GetColorU32(ImGuiCol_NavCursor), kSize.y * 0.5f, 2.0f);
    return pressed;
}

bool theme_selector(const char* id, UiTheme* value) {
    const float gap = 4.0f;
    const float width = std::max(
        72.0f, (ImGui::GetContentRegionAvail().x - gap) * 0.5f);
    bool changed = false;
    ImGui::PushID(id);
    const auto option = [&](const char* label, UiTheme option_value) {
        const bool selected = *value == option_value;
        ImGui::PushStyleColor(
            ImGuiCol_Button,
            selected ? rgba(kAccentStrong) : rgba(kFieldSurface));
        ImGui::PushStyleColor(
            ImGuiCol_ButtonHovered,
            selected ? rgba(kAccent) : rgba(kAccentSoft));
        ImGui::PushStyleColor(
            ImGuiCol_ButtonActive, rgba(kAccentStrong));
        ImGui::PushStyleColor(
            ImGuiCol_Text,
            selected ? raw_rgba(kOnAccent) : rgba(kInk));
        if (ImGui::Button(label, ImVec2(width, 30.0f)) && !selected) {
            *value = option_value;
            changed = true;
        }
        ImGui::PopStyleColor(4);
    };
    option("浅色", UiTheme::LIGHT);
    ImGui::SameLine(0.0f, gap);
    option("深色", UiTheme::DARK);
    ImGui::PopID();
    return changed;
}

bool slider_float_control(const char* id,
                          float* value,
                          float minimum,
                          float maximum,
                          const char* format) {
    const float slider_width = std::max(
        72.0f, ImGui::GetContentRegionAvail().x - 72.0f);
    ImGui::PushID(id);
    ImGui::SetNextItemWidth(slider_width);
    const bool slider_changed = ImGui::SliderFloat(
        "##slider", value, minimum, maximum, "",
        ImGuiSliderFlags_NoInput);
    ImGui::SameLine(0.0f, 8.0f);
    ImGui::SetNextItemWidth(64.0f);
    const bool input_submitted = ImGui::InputFloat(
        "##value", value, 0.0f, 0.0f, format,
        ImGuiInputTextFlags_EnterReturnsTrue);
    const bool input_deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (input_submitted || input_deactivated) {
        *value = std::clamp(*value, minimum, maximum);
    }
    ImGui::PopID();
    return slider_changed || input_submitted || input_deactivated;
}

bool slider_int_control(const char* id,
                        int* value,
                        int minimum,
                        int maximum) {
    const float slider_width = std::max(
        72.0f, ImGui::GetContentRegionAvail().x - 72.0f);
    ImGui::PushID(id);
    ImGui::SetNextItemWidth(slider_width);
    const bool slider_changed = ImGui::SliderInt(
        "##slider", value, minimum, maximum, "",
        ImGuiSliderFlags_NoInput);
    ImGui::SameLine(0.0f, 8.0f);
    ImGui::SetNextItemWidth(64.0f);
    const bool input_submitted = ImGui::InputInt(
        "##value", value, 0, 0,
        ImGuiInputTextFlags_EnterReturnsTrue);
    const bool input_deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (input_submitted || input_deactivated) {
        *value = std::clamp(*value, minimum, maximum);
    }
    ImGui::PopID();
    return slider_changed || input_submitted || input_deactivated;
}

void draw_timing_bar(double value,
                     double maximum,
                     const ImVec4& color) {
    const float fraction = maximum > 0.0
        ? static_cast<float>(std::clamp(value / maximum, 0.0, 1.0))
        : 0.0f;
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    constexpr float kHeight = 5.0f;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(
        position, ImVec2(position.x + width, position.y + kHeight),
        ImGui::GetColorU32(rgba(0xe7eaee)), 3.0f);
    if (fraction > 0.0f) {
        draw_list->AddRectFilled(
            position,
            ImVec2(position.x + width * fraction, position.y + kHeight),
            ImGui::GetColorU32(color), 3.0f);
    }
    ImGui::Dummy(ImVec2(width, kHeight));
}

} // namespace

struct Overlay::Impl {
    static HRESULT present_swap_chain(
            void* context,
            unsigned int sync_interval,
            unsigned int flags) noexcept {
        auto* self = static_cast<Impl*>(context);
        return self && self->swap_chain
            ? self->swap_chain->Present(sync_interval, flags)
            : E_POINTER;
    }

    static void destroy_target(void* context) noexcept {
        static_cast<Impl*>(context)->destroy_render_target();
    }
    static HRESULT resize_target(void* context, unsigned int width,
                                 unsigned int height) noexcept {
        auto* self = static_cast<Impl*>(context);
        return self->swap_chain->ResizeBuffers(
            0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    }
    static bool create_target(void* context) noexcept {
        return static_cast<Impl*>(context)->create_render_target();
    }
    static void draw_target(void* context) noexcept {
        auto* self = static_cast<Impl*>(context);
        const ImVec4 clear_color = rgba(kCanvas);
        const float colors[4] = {clear_color.x, clear_color.y,
                                clear_color.z, clear_color.w};
        self->context->OMSetRenderTargets(
            1, self->render_target.GetAddressOf(), nullptr);
        self->context->ClearRenderTargetView(self->render_target.Get(), colors);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    overlay::detail::RenderTargetAdapter render_target_adapter() noexcept {
        return {this, destroy_target, resize_target, create_target, draw_target};
    }
    Impl() noexcept
        : present_boundary({this, present_swap_chain}) {}

    UiConfig config;
    HWND window = nullptr;
    HWND detached_preview_window = nullptr;
    HDC detached_memory_dc = nullptr;
    HBITMAP detached_memory_bitmap = nullptr;
    HGDIOBJ detached_memory_previous_bitmap = nullptr;
    int detached_memory_width = 0;
    int detached_memory_height = 0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swap_chain;
    overlay::detail::PresentBoundary present_boundary;
    ComPtr<ID3D11RenderTargetView> render_target;
    ComPtr<ID3D11Texture2D> preview_texture;
    ComPtr<ID3D11ShaderResourceView> preview_srv;
    HICON large_icon = nullptr;
    HICON small_icon = nullptr;
    ImFont* small_font = nullptr;
    ImFont* body_font = nullptr;
    ImFont* medium_font = nullptr;
    ImFont* title_font = nullptr;
    UiTheme applied_theme = UiTheme::LIGHT;
    WorkspacePage active_page = WorkspacePage::OVERVIEW;
    bool initialized = false;
    ImGuiContext* imgui_context = nullptr;
    bool close_requested = false;
    bool programmatic_shutdown = false;
    bool show_log_panel = false;
    bool preview_requested = false;
    bool detached_preview_requested = false;
    std::shared_ptr<const RuntimePreviewFrame> detached_preview_frame;
    // 独立窗口的 WM_PAINT 不接收 AppConfig，因此缓存每帧 UI 已确认的类别映射。
    // 仅在配置变化时更新，避免预览热路径反复复制动态数组。
    std::vector<int> person_class_ids{0};
    std::vector<int> head_class_ids{1};
    int preview_texture_width = 0;
    int preview_texture_height = 0;
    std::uint64_t preview_uploaded_sequence = 0;
    bool log_scroll_to_latest = false;
    overlay::detail::LogFilter log_filter{};
    MetricHistory capture_fps_history;
    MetricHistory total_latency_history;
    MetricHistory target_confidence_history;
    std::uint64_t history_sequence = 0;
    bool history_runtime_active = false;
    HotkeyBindingTarget hotkey_binding_target = HotkeyBindingTarget::NONE;
    RecoilPanel recoil_panel;
    InputTrainingPanel input_training_panel;
    DebugPanel debug_panel;
    MovementPanel movement_panel;
    MovementPanel grenade_panel{debug_session::Mode::GRENADE_TEST};
    MovementHud movement_hud;
    MovementHudModel movement_hud_model;
    bool movement_hud_visible = false;
    bool movement_hud_failure_logged = false;
    int movement_hud_x = 24;
    int movement_hud_y = 520;
    std::string previous_weapon_raw_name;
    int previous_ammo_clip = 0;
    bool previous_ammo_valid = false;
    int trigger_general_class = 0;
    overlay::detail::HotkeyCaptureState hotkey_capture_state;
    std::array<bool, 256> capture_device_keys{};
    bool capture_device_valid = false;
    std::string hotkey_capture_message;

    void update_movement_hud(
            const RuntimeSnapshot& snapshot,
            const KeyboardPollResult* keyboard_poll,
            const AppConfig& config) noexcept {
        const bool enabled = config.ui.movement_hud_enabled;
        if (!enabled) {
            if (movement_hud_visible) {
                movement_hud.set_visible(false);
                movement_hud_visible = false;
            }
            movement_hud_model.reset();
            previous_weapon_raw_name.clear();
            previous_ammo_valid = false;
            previous_ammo_clip = 0;
            return;
        }

        MovementHudInput input;
        std::array<bool, 256> os_keys{};
        const std::array<bool, 256>* selected_keys = nullptr;
        if (keyboard_poll && keyboard_poll->capture_state_valid) {
            input.source = MovementHudInputSource::MONITOR;
            selected_keys = &keyboard_poll->capture_virtual_keys;
        } else if (config.mouse.backend == MouseBackend::WIN32_SEND_INPUT) {
            input.source = MovementHudInputSource::OS_FALLBACK;
            os_keys = current_virtual_key_state();
            selected_keys = &os_keys;
        }
        if (selected_keys) {
            const auto pressed = [&](int virtual_key) {
                return (*selected_keys)[static_cast<std::size_t>(virtual_key)];
            };
            input.keys = {
                pressed('W'), pressed('A'), pressed('S'), pressed('D'),
                pressed(VK_LBUTTON), pressed(VK_RBUTTON),
                pressed(VK_SHIFT), pressed(VK_CONTROL), pressed(VK_SPACE),
            };
            input.fire_down = pressed(VK_LBUTTON) ||
                snapshot.trigger.button_may_be_down;
        }

        const auto& current_weapon = snapshot.weapon_snapshot;
        const std::string_view weapon_id = !current_weapon.raw_name.empty()
            ? std::string_view(current_weapon.raw_name)
            : std::string_view(current_weapon.canonical_id);
        std::string weapon_label;
        if (!current_weapon.canonical_id.empty()) {
            weapon_label = std::string(
                weapon::display_name(current_weapon.canonical_id));
        } else if (!current_weapon.raw_name.empty()) {
            weapon_label = "非枪械";
        }
        input.weapon_id = weapon_id;
        input.weapon_label = weapon_label;

        // GSI is only a shot confirmation fallback. It must observe an actual
        // same-weapon clip decrease while the weapon is active; reloads,
        // identity changes and malformed snapshots never create a shot.
        const bool current_ammo_valid =
            !current_weapon.raw_name.empty() &&
            current_weapon.ammo_clip.has_value();
        if (current_ammo_valid && previous_ammo_valid &&
            previous_weapon_raw_name == current_weapon.raw_name &&
            current_weapon.state == weapon::WeaponState::ACTIVE &&
            *current_weapon.ammo_clip < previous_ammo_clip) {
            input.shot_confirmed = true;
        }
        previous_weapon_raw_name = current_weapon.raw_name;
        previous_ammo_valid = current_ammo_valid;
        previous_ammo_clip = current_ammo_valid ? *current_weapon.ammo_clip : 0;

        const auto frame = movement_hud_model.update(
            input, std::chrono::steady_clock::now());
        if (movement_hud_x != config.ui.movement_hud_x ||
            movement_hud_y != config.ui.movement_hud_y) {
            movement_hud_x = config.ui.movement_hud_x;
            movement_hud_y = config.ui.movement_hud_y;
            movement_hud.set_position(movement_hud_x, movement_hud_y);
        }
        if (!movement_hud_visible) {
            movement_hud_visible = true;
            if (!movement_hud.set_visible(true) &&
                !movement_hud_failure_logged) {
                movement_hud_failure_logged = true;
                LOG_WARN("overlay", "移动 HUD 创建或显示失败: {}", movement_hud.last_error());
            }
        }
        movement_hud.update(frame);
    }

    static LRESULT CALLBACK window_proc(
            HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(self));
        }
        if (message == WM_KEYDOWN && wparam == VK_F9 &&
            (lparam & (1LL << 30)) == 0 && self) {
            self->show_log_panel = !self->show_log_panel;
            if (self->show_log_panel) self->log_scroll_to_latest = true;
            return 0;
        }
        if (ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam)) {
            return TRUE;
        }
        switch (message) {
            case WM_NCCALCSIZE:
                // 保留可缩放窗口样式，但由客户区完整绘制标题栏与边框内表面。
                if (wparam == TRUE) return 0;
                break;
            case WM_NCHITTEST: {
                POINT point{
                    static_cast<short>(LOWORD(lparam)),
                    static_cast<short>(HIWORD(lparam))};
                ScreenToClient(hwnd, &point);
                RECT client{};
                GetClientRect(hwnd, &client);
                const int width = client.right - client.left;
                const int height = client.bottom - client.top;
                if (!IsZoomed(hwnd)) {
                    const bool left = point.x < kResizeBorder;
                    const bool right = point.x >= width - kResizeBorder;
                    const bool top = point.y < kResizeBorder;
                    const bool bottom = point.y >= height - kResizeBorder;
                    if (top && left) return HTTOPLEFT;
                    if (top && right) return HTTOPRIGHT;
                    if (bottom && left) return HTBOTTOMLEFT;
                    if (bottom && right) return HTBOTTOMRIGHT;
                    if (left) return HTLEFT;
                    if (right) return HTRIGHT;
                    if (top) return HTTOP;
                    if (bottom) return HTBOTTOM;
                }
                const int button_region =
                    static_cast<int>(kTitleButtonWidth * 3.0f);
                if (point.y >= 0 &&
                    point.y < static_cast<int>(kWindowTitleBarHeight) &&
                    point.x < width - button_region) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }
            case WM_SIZE:
                if (self && self->device && wparam != SIZE_MINIMIZED) {
                    self->present_boundary.resize_render_target(
                        self->render_target_adapter(),
                        static_cast<UINT>(LOWORD(lparam)),
                        static_cast<UINT>(HIWORD(lparam)));
                }
                return 0;
            case WM_GETMINMAXINFO: {
                // 紧凑布局的最小尺寸，防止关键安全按钮与内容区互相遮挡。
                auto* minmax = reinterpret_cast<MINMAXINFO*>(lparam);
                minmax->ptMinTrackSize.x = kMinimumUiWidth;
                minmax->ptMinTrackSize.y = kMinimumUiHeight;
                MONITORINFO monitor_info{sizeof(MONITORINFO)};
                if (GetMonitorInfoW(
                        MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                        &monitor_info)) {
                    const RECT& work = monitor_info.rcWork;
                    const RECT& monitor = monitor_info.rcMonitor;
                    minmax->ptMaxPosition.x = work.left - monitor.left;
                    minmax->ptMaxPosition.y = work.top - monitor.top;
                    minmax->ptMaxSize.x = work.right - work.left;
                    minmax->ptMaxSize.y = work.bottom - work.top;
                }
                return 0;
            }
            case WM_SYSCOMMAND:
                if ((wparam & 0xfff0) == SC_KEYMENU) return 0;
                break;
            case WM_CLOSE:
                if (self) self->close_requested = true;
                return 0;
            case WM_DESTROY:
                if (overlay::detail::should_post_quit_on_main_window_destroy(
                        self && self->programmatic_shutdown)) {
                    PostQuitMessage(0);
                }
                return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    static LRESULT CALLBACK detached_preview_window_proc(
            HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(
                hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        switch (message) {
            case WM_PAINT:
                if (self) {
                    self->paint_detached_preview(hwnd);
                    return 0;
                }
                break;
            case WM_ERASEBKGND:
                // WM_PAINT 会覆盖完整客户区，避免 10 FPS 更新时背景闪烁。
                return 1;
            case WM_GETMINMAXINFO: {
                auto* minmax = reinterpret_cast<MINMAXINFO*>(lparam);
                minmax->ptMinTrackSize.x = kDetachedPreviewMinimumWidth;
                minmax->ptMinTrackSize.y = kDetachedPreviewMinimumHeight;
                return 0;
            }
            case WM_CLOSE:
                if (self) {
                    self->detached_preview_requested = false;
                    self->detached_preview_frame.reset();
                    self->release_detached_paint_buffer();
                }
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            case WM_DESTROY:
                if (self && self->detached_preview_window == hwnd) {
                    self->detached_preview_window = nullptr;
                }
                return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    bool create_device() noexcept {
        DXGI_SWAP_CHAIN_DESC swap_desc{};
        swap_desc.BufferCount = 2;
        swap_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swap_desc.OutputWindow = window;
        swap_desc.SampleDesc.Count = 1;
        swap_desc.Windowed = TRUE;
        swap_desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        swap_desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

        constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL selected{};
        const HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            kLevels, static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION, &swap_desc, &swap_chain,
            &device, &selected, &context);
        return SUCCEEDED(hr) && create_render_target();
    }

    bool create_render_target() noexcept {
        ComPtr<ID3D11Texture2D> back_buffer;
        if (!swap_chain || FAILED(swap_chain->GetBuffer(
                0, IID_PPV_ARGS(&back_buffer)))) {
            return false;
        }
        return SUCCEEDED(device->CreateRenderTargetView(
            back_buffer.Get(), nullptr, &render_target));
    }

    void destroy_render_target() noexcept {
        // ResizeBuffers 要求同时释放 context 持有的 backbuffer view 引用。
        if (context) context->OMSetRenderTargets(0, nullptr, nullptr);
        render_target.Reset();
    }

    void release_preview_texture() noexcept {
        preview_srv.Reset();
        preview_texture.Reset();
        preview_texture_width = 0;
        preview_texture_height = 0;
        preview_uploaded_sequence = 0;
    }

    bool ensure_preview_texture(int width, int height) noexcept {
        if (width <= 0 || height <= 0 || !device || !context) return false;
        if (preview_texture && preview_srv &&
            preview_texture_width == width &&
            preview_texture_height == height) {
            return true;
        }

        release_preview_texture();
        D3D11_TEXTURE2D_DESC texture_desc{};
        texture_desc.Width = static_cast<UINT>(width);
        texture_desc.Height = static_cast<UINT>(height);
        texture_desc.MipLevels = 1;
        texture_desc.ArraySize = 1;
        texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texture_desc.SampleDesc.Count = 1;
        texture_desc.Usage = D3D11_USAGE_DYNAMIC;
        texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateTexture2D(
                &texture_desc, nullptr, &preview_texture)) ||
            FAILED(device->CreateShaderResourceView(
                preview_texture.Get(), nullptr, &preview_srv))) {
            release_preview_texture();
            return false;
        }
        preview_texture_width = width;
        preview_texture_height = height;
        return true;
    }

    bool upload_preview(
            const std::shared_ptr<const RuntimePreviewFrame>& preview) noexcept {
        if (!preview || preview->sequence == 0 || preview->width <= 0 ||
            preview->height <= 0 ||
            preview->width > kRuntimePreviewMaxDimension ||
            preview->height > kRuntimePreviewMaxDimension) {
            return false;
        }
        const std::size_t row_bytes =
            static_cast<std::size_t>(preview->width) * 4;
        const std::size_t required_bytes =
            row_bytes * static_cast<std::size_t>(preview->height);
        if (preview->bgra.size() < required_bytes ||
            !ensure_preview_texture(preview->width, preview->height)) {
            return false;
        }
        if (preview_uploaded_sequence == preview->sequence) return true;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(
                preview_texture.Get(), 0, D3D11_MAP_WRITE_DISCARD,
                0, &mapped))) {
            return false;
        }
        if (!mapped.pData || mapped.RowPitch < row_bytes) {
            context->Unmap(preview_texture.Get(), 0);
            return false;
        }
        const auto* source = preview->bgra.data();
        auto* destination = static_cast<std::uint8_t*>(mapped.pData);
        for (int row = 0; row < preview->height; ++row) {
            std::memcpy(
                destination + static_cast<std::size_t>(row) * mapped.RowPitch,
                source + static_cast<std::size_t>(row) * row_bytes,
                row_bytes);
        }
        context->Unmap(preview_texture.Get(), 0);
        preview_uploaded_sequence = preview->sequence;
        return true;
    }

    bool ensure_detached_preview_window() noexcept {
        if (detached_preview_window) return true;
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        detached_preview_window = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kDetachedPreviewWindowClass, L"Xen 实时检测",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
            CW_USEDEFAULT, CW_USEDEFAULT, 560, 620,
            nullptr, nullptr, instance, this);
        if (!detached_preview_window) return false;
        if (large_icon) {
            SendMessageW(
                detached_preview_window, WM_SETICON, ICON_BIG,
                reinterpret_cast<LPARAM>(large_icon));
        }
        if (small_icon) {
            SendMessageW(
                detached_preview_window, WM_SETICON, ICON_SMALL,
                reinterpret_cast<LPARAM>(small_icon));
        }
        apply_window_theme(detached_preview_window, applied_theme);
        return true;
    }

    void sync_detached_preview(
            const std::shared_ptr<const RuntimePreviewFrame>& preview) noexcept {
        if (!detached_preview_requested) {
            detached_preview_frame.reset();
            if (detached_preview_window) {
                ShowWindow(detached_preview_window, SW_HIDE);
            }
            return;
        }
        if (!ensure_detached_preview_window()) {
            detached_preview_requested = false;
            detached_preview_frame.reset();
            LOG_ERROR("overlay", "独立置顶检测窗口创建失败");
            return;
        }

        const bool preview_changed =
            overlay::detail::detached_preview_content_changed(
                static_cast<bool>(detached_preview_frame),
                detached_preview_frame
                    ? detached_preview_frame->sequence
                    : 0,
                static_cast<bool>(preview),
                preview ? preview->sequence : 0);
        detached_preview_frame = preview;
        const bool was_visible = IsWindowVisible(detached_preview_window) != FALSE;
        if (!was_visible) {
            // WS_EX_TOPMOST 提供持续置顶语义；只在首次显示时调用 SetWindowPos，
            // 避免主 UI 高频循环反复改变 Z 序和触发非必要窗口工作。
            SetWindowPos(
                detached_preview_window, HWND_TOPMOST,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                    SWP_SHOWWINDOW);
        }
        if (!was_visible || preview_changed) {
            InvalidateRect(detached_preview_window, nullptr, FALSE);
        }
    }

    void release_detached_paint_buffer() noexcept {
        if (detached_memory_dc && detached_memory_previous_bitmap) {
            SelectObject(
                detached_memory_dc, detached_memory_previous_bitmap);
        }
        if (detached_memory_bitmap) {
            DeleteObject(detached_memory_bitmap);
        }
        if (detached_memory_dc) DeleteDC(detached_memory_dc);
        detached_memory_dc = nullptr;
        detached_memory_bitmap = nullptr;
        detached_memory_previous_bitmap = nullptr;
        detached_memory_width = 0;
        detached_memory_height = 0;
    }

    bool ensure_detached_paint_buffer(
            HDC window_dc, int width, int height) noexcept {
        if (!window_dc || width <= 0 || height <= 0) return false;
        if (detached_memory_dc && detached_memory_bitmap &&
            detached_memory_width == width &&
            detached_memory_height == height) {
            return true;
        }
        release_detached_paint_buffer();
        detached_memory_dc = CreateCompatibleDC(window_dc);
        detached_memory_bitmap = detached_memory_dc
            ? CreateCompatibleBitmap(window_dc, width, height)
            : nullptr;
        if (!detached_memory_dc || !detached_memory_bitmap) {
            release_detached_paint_buffer();
            return false;
        }
        detached_memory_previous_bitmap = SelectObject(
            detached_memory_dc, detached_memory_bitmap);
        if (!detached_memory_previous_bitmap) {
            release_detached_paint_buffer();
            return false;
        }
        detached_memory_width = width;
        detached_memory_height = height;
        return true;
    }

    void paint_detached_preview(HWND hwnd) noexcept {
        PAINTSTRUCT paint{};
        HDC window_dc = BeginPaint(hwnd, &paint);
        if (!window_dc) return;

        RECT client{};
        GetClientRect(hwnd, &client);
        const int client_width = std::max(0L, client.right - client.left);
        const int client_height = std::max(0L, client.bottom - client.top);
        const bool double_buffered = ensure_detached_paint_buffer(
            window_dc, client_width, client_height);
        HDC dc = double_buffered ? detached_memory_dc : window_dc;
        const auto finish_paint = [&]() noexcept {
            if (double_buffered) {
                BitBlt(
                    window_dc, 0, 0,
                    client_width, client_height,
                    detached_memory_dc, 0, 0, SRCCOPY);
            }
            EndPaint(hwnd, &paint);
        };
        HBRUSH background = CreateSolidBrush(RGB(16, 16, 16));
        FillRect(dc, &client, background);
        DeleteObject(background);

        const auto& preview = detached_preview_frame;
        const std::size_t required_bytes = preview
            ? static_cast<std::size_t>(std::max(0, preview->width)) *
                  static_cast<std::size_t>(std::max(0, preview->height)) * 4
            : 0;
        const bool has_image = preview && preview->sequence != 0 &&
            preview->width > 0 && preview->height > 0 &&
            preview->bgra.size() >= required_bytes;
        constexpr int kPadding = 10;
        constexpr int kStatusHeight = 30;
        if (!has_image) {
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(180, 184, 190));
            RECT message_rect{
                kPadding, kPadding,
                std::max(kPadding, client_width - kPadding),
                std::max(kPadding, client_height - kPadding)};
            DrawTextW(
                dc, L"等待实时检测画面",
                -1, &message_rect,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            finish_paint();
            return;
        }

        const float maximum_width = static_cast<float>(
            std::max(1, client_width - kPadding * 2));
        const float maximum_height = static_cast<float>(
            std::max(1, client_height - kPadding * 2 - kStatusHeight));
        const auto display = overlay::detail::fit_detached_preview_size(
            preview->width, preview->height,
            maximum_width, maximum_height);
        const int display_width = std::max(
            1, static_cast<int>(std::lround(display.width)));
        const int display_height = std::max(
            1, static_cast<int>(std::lround(display.height)));
        const int image_x = (client_width - display_width) / 2;
        const int image_y = kPadding +
            (static_cast<int>(maximum_height) - display_height) / 2;

        BITMAPINFO preview_bitmap{};
        preview_bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        preview_bitmap.bmiHeader.biWidth = preview->width;
        preview_bitmap.bmiHeader.biHeight = -preview->height;
        preview_bitmap.bmiHeader.biPlanes = 1;
        preview_bitmap.bmiHeader.biBitCount = 32;
        preview_bitmap.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(
            dc, image_x, image_y, display_width, display_height,
            0, 0, preview->width, preview->height,
            preview->bgra.data(), &preview_bitmap,
            DIB_RGB_COLORS, SRCCOPY);

        const float coordinate_scale_x = preview->scale_x *
            display.width / static_cast<float>(preview->width);
        const float coordinate_scale_y = preview->scale_y *
            display.height / static_cast<float>(preview->height);
        HPEN person_pen = CreatePen(PS_SOLID, 2, RGB(66, 190, 195));
        HPEN head_pen = CreatePen(PS_SOLID, 2, RGB(245, 185, 66));
        HPEN other_pen = CreatePen(PS_SOLID, 2, RGB(51, 156, 255));
        HGDIOBJ old_pen = SelectObject(dc, other_pen);
        HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        const auto range_center = overlay::detail::map_preview_point(
            preview->control_center_x, preview->control_center_y,
            coordinate_scale_x, coordinate_scale_y);
        const float range_radius_x = preview->aim_active_range_radius *
            coordinate_scale_x;
        const float range_radius_y = preview->aim_active_range_radius *
            coordinate_scale_y;
        HPEN range_pen = CreatePen(
            PS_DASH, 1,
            preview->aim_range_locked
                ? (preview->aim_range_allows_control
                    ? RGB(64, 201, 119) : RGB(240, 173, 78))
                : RGB(51, 156, 255));
        SelectObject(dc, range_pen);
        Ellipse(
            dc,
            image_x + static_cast<int>(std::lround(
                range_center.x - range_radius_x)),
            image_y + static_cast<int>(std::lround(
                range_center.y - range_radius_y)),
            image_x + static_cast<int>(std::lround(
                range_center.x + range_radius_x)),
            image_y + static_cast<int>(std::lround(
                range_center.y + range_radius_y)));
        const int center_x = image_x +
            static_cast<int>(std::lround(range_center.x));
        const int center_y = image_y +
            static_cast<int>(std::lround(range_center.y));
        MoveToEx(dc, center_x - 8, center_y, nullptr);
        LineTo(dc, center_x + 9, center_y);
        MoveToEx(dc, center_x, center_y - 8, nullptr);
        LineTo(dc, center_x, center_y + 9);
        SelectObject(dc, other_pen);
        const std::size_t detection_count = std::min(
            preview->detection_count, preview->detections.size());
        for (std::size_t index = 0; index < detection_count; ++index) {
            const Detection& detection = preview->detections[index];
            const auto role = overlay::detail::classify_detection_role(
                detection.class_id, person_class_ids, head_class_ids);
            SelectObject(
                dc, role == overlay::detail::DetectionRole::HEAD
                        ? head_pen
                        : role == overlay::detail::DetectionRole::PERSON
                            ? person_pen
                            : other_pen);
            const auto rectangle = overlay::detail::map_preview_rect(
                detection.x1, detection.y1, detection.x2, detection.y2,
                coordinate_scale_x, coordinate_scale_y,
                display.width, display.height);
            if (rectangle.x2 - rectangle.x1 < 1.0f ||
                rectangle.y2 - rectangle.y1 < 1.0f) {
                continue;
            }
            const int left = image_x +
                static_cast<int>(std::lround(rectangle.x1));
            const int top = image_y +
                static_cast<int>(std::lround(rectangle.y1));
            const int right = image_x +
                static_cast<int>(std::lround(rectangle.x2));
            const int bottom = image_y +
                static_cast<int>(std::lround(rectangle.y2));
            Rectangle(dc, left, top, right, bottom);
        }

        // 重叠框的顶部标签会相互覆盖。固定信息区最多列出 8 项，保留一位小数，
        // 让人工验收能够同时读取身体和头部置信度而不改变框的几何位置。
        constexpr std::size_t kMaximumLabelRows = 8;
        const std::size_t label_count = std::min(
            detection_count, kMaximumLabelRows);
        if (label_count > 0) {
            constexpr int kLabelRowHeight = 20;
            constexpr int kLabelWidth = 152;
            RECT panel{
                image_x + 6, image_y + 6,
                std::min(image_x + display_width - 6,
                         image_x + 6 + kLabelWidth),
                std::min(image_y + display_height - 6,
                         image_y + 10 +
                             static_cast<int>(label_count) * kLabelRowHeight)};
            HBRUSH panel_brush = CreateSolidBrush(RGB(16, 16, 16));
            FillRect(dc, &panel, panel_brush);
            DeleteObject(panel_brush);
            for (std::size_t index = 0; index < label_count; ++index) {
                const Detection& detection = preview->detections[index];
                const auto role = overlay::detail::classify_detection_role(
                    detection.class_id, person_class_ids, head_class_ids);
                const wchar_t* role_name =
                    role == overlay::detail::DetectionRole::HEAD
                        ? L"头部"
                        : role == overlay::detail::DetectionRole::PERSON
                            ? L"身体"
                            : L"类别";
                SetTextColor(
                    dc, role == overlay::detail::DetectionRole::HEAD
                            ? RGB(245, 185, 66)
                            : role == overlay::detail::DetectionRole::PERSON
                                ? RGB(66, 190, 195)
                                : RGB(51, 156, 255));
                wchar_t label[48]{};
                swprintf_s(
                    label, L"%s C%d  %.1f%%", role_name,
                    detection.class_id,
                    std::clamp(detection.confidence, 0.0f, 1.0f) * 100.0f);
                TextOutW(
                    dc, panel.left + 6,
                    panel.top + 2 + static_cast<int>(index) * kLabelRowHeight,
                    label, static_cast<int>(wcslen(label)));
            }
        }

        if (preview->has_target) {
            const AimTargetSnapshot& target = preview->target;
            const auto target_rect = overlay::detail::map_preview_rect(
                target.x1, target.y1, target.x2, target.y2,
                coordinate_scale_x, coordinate_scale_y,
                display.width, display.height);
            HPEN target_pen = CreatePen(
                PS_SOLID, 3,
                target.predicted ? RGB(240, 173, 78) : RGB(64, 201, 119));
            SelectObject(dc, target_pen);
            Rectangle(
                dc,
                image_x + static_cast<int>(std::lround(target_rect.x1)),
                image_y + static_cast<int>(std::lround(target_rect.y1)),
                image_x + static_cast<int>(std::lround(target_rect.x2)),
                image_y + static_cast<int>(std::lround(target_rect.y2)));
            const auto aim_point = overlay::detail::map_preview_point(
                target.base_aim_x, target.base_aim_y,
                coordinate_scale_x, coordinate_scale_y);
            const int aim_x = image_x +
                static_cast<int>(std::lround(aim_point.x));
            const int aim_y = image_y +
                static_cast<int>(std::lround(aim_point.y));
            HPEN base_pen = CreatePen(PS_SOLID, 2, RGB(80, 210, 130));
            SelectObject(dc, base_pen);
            MoveToEx(dc, aim_x - 7, aim_y, nullptr);
            LineTo(dc, aim_x + 8, aim_y);
            MoveToEx(dc, aim_x, aim_y - 7, nullptr);
            LineTo(dc, aim_x, aim_y + 8);
            SelectObject(dc, other_pen);
            DeleteObject(base_pen);
            if (target.lead_active) {
                const auto prediction_point = overlay::detail::map_preview_point(
                    target.prediction_aim_x, target.prediction_aim_y,
                    coordinate_scale_x, coordinate_scale_y);
                const int prediction_x = image_x +
                    static_cast<int>(std::lround(prediction_point.x));
                const int prediction_y = image_y +
                    static_cast<int>(std::lround(prediction_point.y));
                HPEN prediction_pen = CreatePen(PS_SOLID, 2, RGB(245, 185, 66));
                SelectObject(dc, prediction_pen);
                MoveToEx(dc, prediction_x - 8, prediction_y, nullptr);
                LineTo(dc, prediction_x + 9, prediction_y);
                MoveToEx(dc, prediction_x, prediction_y - 8, nullptr);
                LineTo(dc, prediction_x, prediction_y + 9);
                SelectObject(dc, other_pen);
                DeleteObject(prediction_pen);
            }
            SelectObject(dc, other_pen);
            DeleteObject(target_pen);
        }

        SelectObject(dc, old_brush);
        SelectObject(dc, old_pen);
        DeleteObject(person_pen);
        DeleteObject(head_pen);
        DeleteObject(other_pen);
        DeleteObject(range_pen);
        wchar_t status[128]{};
        swprintf_s(
            status, L"帧 %llu    检测 %zu    Detector %S",
            static_cast<unsigned long long>(preview->sequence),
            detection_count, DetectionStatusName(preview->detection_status));
        SetTextColor(dc, RGB(190, 194, 200));
        TextOutW(
            dc, kPadding, client_height - kStatusHeight + 7,
            status, static_cast<int>(wcslen(status)));
        finish_paint();
    }

    bool editable(const RuntimeSnapshot& snapshot) const noexcept {
        return snapshot.state != RuntimeState::RUNNING &&
               snapshot.state != RuntimeState::STARTING &&
               snapshot.state != RuntimeState::STOPPING;
    }

    void clear_metric_history() noexcept {
        capture_fps_history.clear();
        total_latency_history.clear();
        target_confidence_history.clear();
        history_sequence = 0;
    }

    void update_metric_history(const RuntimeSnapshot& snapshot) noexcept {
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

    void render_title_bar() {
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

    bool nav_item(const char* label,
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

    void render_sidebar(const RuntimeSnapshot& snapshot) {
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
            "查看 Runtime 状态、分段延迟、模块健康、帧统计和最近成功样本历史。");
        nav_item(
            "检测", WorkspacePage::DETECTION,
            "配置模型、推理后端、采集来源与检测阈值，并查看同帧 ROI 检测预览。");
        nav_item(
            "瞄准", WorkspacePage::AIM,
            "配置轨迹确认、目标切换、瞄点位置和相对鼠标移动控制参数。");
        nav_item(
            "辅助", WorkspacePage::AUXILIARY,
            "配置自动急停与本次会话暂停状态。");
        nav_item(
            "采集", WorkspacePage::COLLECTION,
            "按需保存原图与预标注素材；需要先启动 CPU 画面 Runtime，不会自动启动检测或物理输出。");
        nav_item(
            "训练", WorkspacePage::TRAINING,
            "检查素材、生成预标注、外部审核、导出数据集、离线训练和评估候选模型。");
        nav_item(
            "调试", WorkspacePage::DEBUG,
            "固定时长急停实验、输入回看、射击节奏、扳机调试、弹道工具及运行诊断；生产辅助功能在辅助页配置。");
        nav_item(
            "设置", WorkspacePage::SETTINGS,
            "配置键鼠后端、按键绑定、物理输出安全门、日志、统计和窗口偏好。");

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

    void render_global_bar(const RuntimeSnapshot& snapshot,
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

    void render_page_heading(bool can_save, OverlayActions& actions) {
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

    void render_notice(const char* id,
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

    void metric_tile(const char* id,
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

    void render_latency_panel(const RuntimeSnapshot& snapshot) {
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

    void render_module_panel(const RuntimeSnapshot& snapshot) {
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

    void render_activity_panel(const RuntimeSnapshot& snapshot) {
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

    static float metric_history_value(void* data, int index) noexcept {
        const auto* history = static_cast<const MetricHistory*>(data);
        return history->at(static_cast<std::size_t>(index));
    }

    void render_metric_plot(const char* id,
                            const char* label,
                            const char* value_format,
                            MetricHistory& history,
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

    void render_history_panel() {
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

    void render_log_panel() {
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

        const bool filter_changed = overlay::detail::render_log_filter(log_filter);
        overlay::detail::render_log_entries(lines, rgba(kFaintInk),
            log_scroll_to_latest || filter_changed, log_filter.data());
        log_scroll_to_latest = false;
        end_surface();
    }

    void render_overview(const RuntimeSnapshot& snapshot) {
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
        render_history_panel();
    }

    void begin_config_panel(const char* id, const char* title) {
        ImGui::PushFont(small_font);
        ImGui::TextColored(rgba(kFaintInk), "%s", title);
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 3.0f));
        // 参数卡片随内容增长，滚轮只需操作外层页面；列表/历史图仍保留独立视口。
        begin_surface(id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
    }

    void end_config_panel() {
        end_surface();
    }

    void render_capture_geometry_panel(const RuntimeSnapshot& snapshot) {
        begin_config_panel("capture_geometry_panel", "坐标契约");
        if (ImGui::BeginTable(
                "capture_geometry", 2,
                ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(
                "项目", ImGuiTableColumnFlags_WidthStretch, 0.8f);
            ImGui::TableSetupColumn(
                "数值", ImGuiTableColumnFlags_WidthStretch, 1.2f);
#define XEN_GEOMETRY_ROW(label, format, ...) \
            ImGui::TableNextRow(ImGuiTableRowFlags_None, 24.0f); \
            ImGui::TableSetColumnIndex(0); \
            ImGui::TextColored(rgba(kMutedInk), "%s", label); \
            ImGui::TableSetColumnIndex(1); \
            ImGui::Text(format, __VA_ARGS__)
            XEN_GEOMETRY_ROW(
                "编码画面", "%d x %d",
                snapshot.encoded_width, snapshot.encoded_height);
            XEN_GEOMETRY_ROW(
                "主机 FOV", "%d x %d",
                snapshot.source_width, snapshot.source_height);
            XEN_GEOMETRY_ROW(
                "主机 ROI", "%.1f, %.1f / %d x %d",
                snapshot.capture_roi_x, snapshot.capture_roi_y,
                snapshot.capture_roi_width, snapshot.capture_roi_height);
            XEN_GEOMETRY_ROW(
                "主机像素比例", "%.3f x %.3f",
                snapshot.source_pixels_per_pixel_x,
                snapshot.source_pixels_per_pixel_y);
#undef XEN_GEOMETRY_ROW
            ImGui::EndTable();
        }
        end_config_panel();
    }

    void render_roi_preview(
            const RuntimeSnapshot& snapshot,
            const std::shared_ptr<const RuntimePreviewFrame>& preview) {
        const float maximum_width =
            std::max(1.0f, ImGui::GetContentRegionAvail().x - 26.0f);
        const auto display = preview
            ? overlay::detail::fit_preview_size(
                preview->width, preview->height, maximum_width, 320.0f)
            : overlay::detail::PreviewSize{};
        const bool has_image = preview_requested && preview &&
                               display.width > 0.0f &&
                               display.height > 0.0f;
        begin_config_panel(
            "roi_preview_panel", "实时 ROI 诊断");

        const bool preview_supported =
            !snapshot.d3d11_cuda_interop &&
            !snapshot.d3d11_directml_interop;
        if (!preview_supported) {
            preview_requested = false;
            detached_preview_requested = false;
        }
        if (ImGui::BeginTable(
                "roi_preview_header", 3,
                ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(
                "状态", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(
                "页面", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn(
                "置顶", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted("同帧图像、检测框与 Aim 目标");
            ImGui::TextColored(
                rgba(kFaintInk), "最长边 512 / 最高 10 FPS / 三槽最新帧");
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(rgba(kFaintInk), "页面");
            ImGui::BeginDisabled(!preview_supported);
            toggle_switch("##roi_preview_enabled", &preview_requested);
            show_help_tooltip(
                "在检测页显示同帧 ROI 图像、检测框和 Aim 目标；关闭后若无独立窗口，Runtime 停止预览颜色转换与复制。");
            ImGui::EndDisabled();
            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(rgba(kFaintInk), "置顶");
            ImGui::BeginDisabled(!preview_supported);
            toggle_switch(
                "##detached_preview_enabled",
                &detached_preview_requested);
            show_help_tooltip(
                "打开独立置顶检测预览窗口；切换主控制台页面后仍保持订阅，关闭独立窗口不会退出 Xen。");
            ImGui::EndDisabled();
            ImGui::EndTable();
        }

        if (!preview_supported) {
            ImGui::TextColored(
                rgba(kWarning),
                "GPU 互操作会话不执行 CPU 预览回读，实时画面不可用。");
            end_config_panel();
            return;
        }

        if (!preview_requested) {
            ImGui::TextColored(
                rgba(kMutedInk),
                detached_preview_requested
                    ? "页面预览已关闭，独立置顶窗口继续显示。"
                    : "预览已关闭，Runtime 不执行颜色转换或图像复制。");
            end_config_panel();
            return;
        }
        if (!snapshot.preview_enabled) {
            ImGui::TextColored(rgba(kWarning), "预览通道切换中。");
            end_config_panel();
            return;
        }
        if (!has_image) {
            // Runtime 会话可能从序号 1 重新开始；无图像阶段清除上传序号，
            // 防止新会话首帧与旧序号相同时跳过纹理更新。
            preview_uploaded_sequence = 0;
            ImGui::TextColored(
                rgba(kMutedInk),
                snapshot.state == RuntimeState::RUNNING
                    ? "等待下一帧 ROI 预览。"
                    : "Runtime 未运行，启动后将发布新会话首帧。");
            end_config_panel();
            return;
        }
        if (!upload_preview(preview)) {
            ImGui::TextColored(rgba(kDanger), "D3D11 预览纹理上传失败。");
            end_config_panel();
            return;
        }

        const ImTextureID texture_id = static_cast<ImTextureID>(
            reinterpret_cast<std::uintptr_t>(preview_srv.Get()));
        ImGui::Image(
            ImTextureRef(texture_id), ImVec2(display.width, display.height));
        const ImVec2 image_min = ImGui::GetItemRectMin();
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        const float display_scale_x =
            display.width / static_cast<float>(preview->width);
        const float display_scale_y =
            display.height / static_cast<float>(preview->height);
        const float coordinate_scale_x =
            preview->scale_x * display_scale_x;
        const float coordinate_scale_y =
            preview->scale_y * display_scale_y;

        const std::size_t detection_count = std::min(
            preview->detection_count, preview->detections.size());
        for (std::size_t index = 0; index < detection_count; ++index) {
            const Detection& detection = preview->detections[index];
            const auto role = overlay::detail::classify_detection_role(
                detection.class_id, person_class_ids, head_class_ids);
            const auto rectangle = overlay::detail::map_preview_rect(
                detection.x1, detection.y1, detection.x2, detection.y2,
                coordinate_scale_x, coordinate_scale_y,
                display.width, display.height);
            if (rectangle.x2 - rectangle.x1 < 1.0f ||
                rectangle.y2 - rectangle.y1 < 1.0f) {
                continue;
            }
            const ImVec2 minimum(
                image_min.x + rectangle.x1, image_min.y + rectangle.y1);
            const ImVec2 maximum(
                image_min.x + rectangle.x2, image_min.y + rectangle.y2);
            const ImU32 color = ImGui::GetColorU32(
                role == overlay::detail::DetectionRole::HEAD
                    ? raw_rgba(0xf5b942)
                    : role == overlay::detail::DetectionRole::PERSON
                        ? raw_rgba(0x42bebf)
                        : rgba(kAccent));
            draw_list->AddRect(minimum, maximum, color, 0.0f, 0, 1.5f);
        }

        constexpr std::size_t kMaximumLabelRows = 8;
        const std::size_t label_count = std::min(
            detection_count, kMaximumLabelRows);
        if (label_count > 0) {
            float panel_width = 0.0f;
            std::array<std::array<char, 48>, kMaximumLabelRows> labels{};
            for (std::size_t index = 0; index < label_count; ++index) {
                const Detection& detection = preview->detections[index];
                const auto role = overlay::detail::classify_detection_role(
                    detection.class_id, person_class_ids, head_class_ids);
                const char* role_name =
                    role == overlay::detail::DetectionRole::HEAD
                        ? "头部"
                        : role == overlay::detail::DetectionRole::PERSON
                            ? "身体"
                            : "类别";
                std::snprintf(
                    labels[index].data(), labels[index].size(),
                    "%s C%d  %.1f%%", role_name, detection.class_id,
                    std::clamp(detection.confidence, 0.0f, 1.0f) * 100.0f);
                panel_width = std::max(
                    panel_width,
                    ImGui::CalcTextSize(labels[index].data()).x);
            }
            const float row_height = ImGui::GetTextLineHeight() + 4.0f;
            const ImVec2 panel_min(image_min.x + 6.0f, image_min.y + 6.0f);
            const ImVec2 panel_max(
                std::min(
                    image_min.x + display.width - 6.0f,
                    panel_min.x + panel_width + 12.0f),
                std::min(
                    image_min.y + display.height - 6.0f,
                    panel_min.y + row_height * static_cast<float>(label_count) +
                        4.0f));
            draw_list->AddRectFilled(
                panel_min, panel_max,
                ImGui::GetColorU32(raw_rgba(0x101010, 0.82f)), 2.0f);
            for (std::size_t index = 0; index < label_count; ++index) {
                const Detection& detection = preview->detections[index];
                const auto role = overlay::detail::classify_detection_role(
                    detection.class_id, person_class_ids, head_class_ids);
                const ImU32 color = ImGui::GetColorU32(
                    role == overlay::detail::DetectionRole::HEAD
                        ? raw_rgba(0xf5b942)
                        : role == overlay::detail::DetectionRole::PERSON
                            ? raw_rgba(0x42bebf)
                            : rgba(kAccent));
                draw_list->AddText(
                    ImVec2(
                        panel_min.x + 6.0f,
                        panel_min.y + 2.0f +
                            static_cast<float>(index) * row_height),
                    color, labels[index].data());
            }
        }

        const auto crosshair = overlay::detail::map_preview_point(
            preview->control_center_x, preview->control_center_y,
            coordinate_scale_x, coordinate_scale_y);
        if (crosshair.x >= 0.0f && crosshair.x <= display.width &&
            crosshair.y >= 0.0f && crosshair.y <= display.height) {
            const ImVec2 center(
                image_min.x + crosshair.x, image_min.y + crosshair.y);
            const ImU32 color = ImGui::GetColorU32(
                preview->aim_range_locked
                    ? (preview->aim_range_allows_control
                        ? rgba(kSuccess) : rgba(kWarning))
                    : rgba(kAccent));
            const float range_radius = preview->aim_active_range_radius *
                std::min(coordinate_scale_x, coordinate_scale_y);
            if (range_radius > 0.0f) {
                draw_list->AddCircle(
                    center, range_radius, color, 64, 1.5f);
            }
            draw_list->AddLine(
                ImVec2(center.x - 8.0f, center.y),
                ImVec2(center.x + 8.0f, center.y), color, 1.5f);
            draw_list->AddLine(
                ImVec2(center.x, center.y - 8.0f),
                ImVec2(center.x, center.y + 8.0f), color, 1.5f);
        }

        if (preview->has_target) {
            const AimTargetSnapshot& target = preview->target;
            const auto rectangle = overlay::detail::map_preview_rect(
                target.x1, target.y1, target.x2, target.y2,
                coordinate_scale_x, coordinate_scale_y,
                display.width, display.height);
            const ImU32 target_color = ImGui::GetColorU32(
                target.predicted ? rgba(kWarning) : rgba(kSuccess));
            draw_list->AddRect(
                ImVec2(image_min.x + rectangle.x1,
                       image_min.y + rectangle.y1),
                ImVec2(image_min.x + rectangle.x2,
                       image_min.y + rectangle.y2),
                target_color, 0.0f, 0, 3.0f);
            const auto aim_point = overlay::detail::map_preview_point(
                target.base_aim_x, target.base_aim_y,
                coordinate_scale_x, coordinate_scale_y);
            if (aim_point.x >= 0.0f && aim_point.x <= display.width &&
                aim_point.y >= 0.0f && aim_point.y <= display.height) {
                const ImVec2 point(
                    image_min.x + aim_point.x, image_min.y + aim_point.y);
                const ImU32 base_color = ImGui::GetColorU32(rgba(kSuccess));
                draw_list->AddCircleFilled(point, 3.5f, base_color);
                draw_list->AddCircle(point, 7.0f, base_color, 16, 1.5f);
            }
            if (target.lead_active) {
                const auto prediction_point = overlay::detail::map_preview_point(
                    target.prediction_aim_x, target.prediction_aim_y,
                    coordinate_scale_x, coordinate_scale_y);
                if (prediction_point.x >= 0.0f && prediction_point.x <= display.width &&
                    prediction_point.y >= 0.0f && prediction_point.y <= display.height) {
                    const ImVec2 point(
                        image_min.x + prediction_point.x,
                        image_min.y + prediction_point.y);
                    draw_list->AddCircleFilled(point, 4.5f, target_color);
                    draw_list->AddCircle(point, 8.0f, target_color, 16, 1.5f);
                }
            }
        }

        ImGui::PushFont(small_font);
        ImGui::TextColored(
            rgba(kFaintInk),
            "帧 %llu  /  ROI %d x %d -> %d x %d  /  样本 %llu  丢弃 %llu",
            static_cast<unsigned long long>(preview->sequence),
            preview->roi_width, preview->roi_height,
            preview->width, preview->height,
            static_cast<unsigned long long>(snapshot.preview_sampled_frames),
            static_cast<unsigned long long>(snapshot.preview_dropped_frames));
        ImGui::TextColored(
            rgba(kFaintInk), "Detector %s  /  Aim %s  /  目标 %s",
            DetectionStatusName(preview->detection_status),
            AimStatusName(preview->aim_status),
            preview->has_target
                ? (preview->target.predicted
                    ? "预测"
                    : track_state_label(preview->target.state))
                : "无");
        ImGui::TextColored(
            rgba(kFaintInk), "范围 %.1f px  /  %s  /  控制 %s",
            preview->aim_active_range_radius,
            preview->aim_range_locked ? "动态锁定" : "搜索",
            preview->aim_range_allows_control ? "范围内" : "范围外");
        if (preview->has_target) {
            ImGui::TextColored(
                rgba(kFaintInk), "轨迹 %llu  /  置信度 %.1f%%  /  基础 %.1f, %.1f  /  预测 %.1f, %.1f",
                static_cast<unsigned long long>(preview->target.track_id),
                std::clamp(preview->target.confidence, 0.0f, 1.0f) *
                    100.0f,
                preview->target.base_aim_x, preview->target.base_aim_y,
                preview->target.prediction_aim_x, preview->target.prediction_aim_y);
        }
        ImGui::PopFont();
        end_config_panel();
    }

    void render_detection_config(
            const RuntimeSnapshot& snapshot,
            const std::shared_ptr<const RuntimePreviewFrame>& preview,
            const OverlayModelCatalog& model_catalog,
            const OverlayBackendCatalog& backend_catalog,
            AppConfig& app_config,
            bool can_edit,
            OverlayActions& actions) {
        render_roi_preview(snapshot, preview);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_detector_reload_panel(snapshot, actions);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        const bool detector_editable =
            (can_edit || snapshot.state == RuntimeState::RUNNING) &&
            snapshot.detector_reload_state != DetectorReloadState::LOADING;
        const bool two_columns =
            ImGui::GetContentRegionAvail().x >= 650.0f;
        if (two_columns && ImGui::BeginTable(
                "detector_columns", 2,
                ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::BeginDisabled(!detector_editable);
            render_detector_form(
                app_config, model_catalog, backend_catalog, actions);
            ImGui::EndDisabled();
            ImGui::TableSetColumnIndex(1);
            ImGui::BeginDisabled(!can_edit);
            render_capture_form(app_config);
            ImGui::EndDisabled();
            ImGui::EndTable();
        } else {
            ImGui::BeginDisabled(!detector_editable);
            render_detector_form(
                app_config, model_catalog, backend_catalog, actions);
            ImGui::EndDisabled();
            ImGui::Dummy(ImVec2(0.0f, 8.0f));
            ImGui::BeginDisabled(!can_edit);
            render_capture_form(app_config);
            ImGui::EndDisabled();
        }
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        ImGui::BeginDisabled(!detector_editable);
        render_detector_tuning(app_config);
        ImGui::EndDisabled();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_capture_geometry_panel(snapshot);
    }

    void render_detector_reload_panel(const RuntimeSnapshot& snapshot,
                                      OverlayActions& actions) {
        begin_config_panel("detector_reload_panel", "运行模型");
        if (ImGui::BeginTable(
                "detector_reload", 2,
                ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(
                "状态", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(
                "操作", ImGuiTableColumnFlags_WidthFixed, 112.0f);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            status_dot_label(
                detector_reload_label(snapshot.detector_reload_state),
                detector_reload_color(snapshot.detector_reload_state));
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::TextColored(
                rgba(kFaintInk), "第 %llu 代",
                static_cast<unsigned long long>(
                    snapshot.detector_generation));
            const char* active_model = snapshot.active_model_path.empty()
                ? "未加载"
                : snapshot.active_model_path.c_str();
            ImGui::TextWrapped("%s", active_model);
            if (ImGui::IsItemHovered() &&
                !snapshot.active_model_path.empty()) {
                ImGui::SetTooltip("%s", snapshot.active_model_path.c_str());
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 8.0f);
            ImGui::BeginDisabled(
                snapshot.state != RuntimeState::RUNNING ||
                snapshot.detector_reload_state ==
                    DetectorReloadState::LOADING);
            push_primary_button();
            if (ImGui::Button("重载模型", ImVec2(104.0f, 34.0f))) {
                actions.reload_detector_requested = true;
            }
            show_help_tooltip(
                "Runtime 运行时在后台加载当前所选模型；成功后原子切换 Session，失败时旧模型继续服务。");
            pop_colored_button();
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        end_config_panel();
    }

    void render_detector_form(AppConfig& app_config,
                              const OverlayModelCatalog& model_catalog,
                              const OverlayBackendCatalog& backend_catalog,
                              OverlayActions& actions) {
        const bool openvino =
            app_config.detector.backend == BackendType::OPENVINO;
        begin_config_panel(
            "detector_panel", "推理");
        if (begin_form("detector_form", 126.0f)) {
            form_row(
                "模型",
                "从发布根 models 目录选择 ONNX 模型；保存配置或运行时重载前会再次校验规范路径和文件存在性。");
            constexpr float kRefreshWidth = 56.0f;
            const float model_combo_width = std::max(
                96.0f,
                ImGui::GetContentRegionAvail().x - kRefreshWidth - 8.0f);
            ImGui::SetNextItemWidth(model_combo_width);
            overlay::detail::render_model_combo(model_catalog.model_names,
                model_catalog.directory, app_config.detector.model_path);
            if (ImGui::IsItemHovered() &&
                !model_catalog.directory.empty()) {
                ImGui::SetTooltip("%s", model_catalog.directory.c_str());
            }
            ImGui::SameLine(0.0f, 8.0f);
            if (ImGui::Button(
                    "刷新", ImVec2(kRefreshWidth, 0.0f))) {
                actions.refresh_models_requested = true;
            }
            show_help_tooltip(
                "重新扫描发布根 models 目录中的常规 ONNX 文件；链接、目录穿越和目录外模型不会进入清单。");

            std::vector<const char*> backend_names;
            backend_names.reserve(backend_catalog.backends.size());
            int backend_index = -1;
            for (std::size_t index = 0;
                 index < backend_catalog.backends.size(); ++index) {
                const BackendType candidate = backend_catalog.backends[index];
                switch (candidate) {
                    case BackendType::CUDA: backend_names.push_back("CUDA"); break;
                    case BackendType::TENSORRT:
                        backend_names.push_back("TensorRT"); break;
                    case BackendType::DIRECTML:
                        backend_names.push_back("DirectML"); break;
                    case BackendType::OPENVINO:
                        backend_names.push_back("OpenVINO"); break;
                    case BackendType::CPU: backend_names.push_back("CPU"); break;
                }
                if (candidate == app_config.detector.backend) {
                    backend_index = static_cast<int>(index);
                }
            }
            form_row(
                "推理后端",
                "选择发布清单授权的执行后端；跨 NVIDIA、DirectML 或 OpenVINO 运行时保存配置时会安全停止并重启 Worker。");
            ImGui::BeginDisabled(backend_index < 0 || backend_names.empty());
            if (ImGui::Combo(
                    "##backend", &backend_index, backend_names.data(),
                    static_cast<int>(backend_names.size()))) {
                app_config.detector.backend =
                    backend_catalog.backends[
                        static_cast<std::size_t>(backend_index)];
            }
            ImGui::EndDisabled();

            if (openvino) {
                const char* devices[] = {"GPU", "CPU", "NPU"};
                int device = static_cast<int>(
                    app_config.detector.openvino_device);
                form_row(
                    "OpenVINO 设备",
                    "选择 OpenVINO Execution Provider 使用的 GPU、CPU 或 NPU 设备类型；严格后端失败时不会静默回退 CPU。");
                if (ImGui::Combo(
                        "##openvino_device", &device, devices,
                        static_cast<int>(std::size(devices)))) {
                    app_config.detector.openvino_device =
                        static_cast<OpenVinoDevice>(device);
                    if (app_config.detector.openvino_device !=
                        OpenVinoDevice::GPU) {
                        app_config.detector.device_id = 0;
                    }
                }
            }

            form_row(
                "设备索引",
                "选择 CUDA、TensorRT、DirectML 或 OpenVINO GPU 使用的设备编号；OpenVINO CPU/NPU 固定使用 0。");
            ImGui::BeginDisabled(
                openvino && app_config.detector.openvino_device !=
                    OpenVinoDevice::GPU);
            ImGui::InputInt(
                "##device_id", &app_config.detector.device_id);
            ImGui::EndDisabled();
            const char* formats[] = {
                "Auto", "Channel first",
                "Anchor + objectness", "End to end"};
            int format =
                static_cast<int>(app_config.detector.output_format);
            form_row(
                "输出契约",
                "指定模型输出张量的解析方式；Auto 会按张量形状识别，明确选择可在歧义模型上固定契约。");
            if (ImGui::Combo(
                    "##output_format", &format, formats,
                    static_cast<int>(std::size(formats)))) {
                app_config.detector.output_format =
                    static_cast<OutputFormat>(format);
            }
            form_row(
                "FP16",
                "请求后端以半精度执行可支持的算子；实际执行能力仍由所选 Provider、模型和设备决定。");
            toggle_switch(
                "##enable_fp16", &app_config.detector.enable_fp16);
            form_row(
                "CUDA Graph",
                "TensorRT 固定 shape 会话复用稳定设备地址并重放 CUDA Graph；变化输入正确性仍由正式回归门禁保证。");
            toggle_switch(
                "##enable_trt_cuda_graph",
                &app_config.detector.enable_trt_cuda_graph);
            form_row(
                "GPU 前处理",
                "在支持的 CUDA/TensorRT 路径把颜色转换、缩放和归一化放到 GPU；不支持时按显式契约失败或使用既定 CPU 路径。");
            toggle_switch(
                "##enable_gpu_preprocess",
                &app_config.detector.enable_gpu_preprocess);
            ImGui::EndTable();
        }
        end_config_panel();
    }

    void render_detector_tuning(AppConfig& app_config) {
        begin_config_panel("tuning_panel", "检测参数");
        if (begin_form("tuning_form", 144.0f)) {
            form_row(
                "检测阈值",
                "过滤低于该置信度的候选框；提高可减少弱检测，降低会增加候选数量和误检风险。");
            slider_float_control(
                "conf_threshold",
                &app_config.detector.conf_threshold,
                0.01f, 1.0f, "%.2f");
            form_row(
                "NMS 阈值",
                "控制同类候选框非极大值抑制的 IoU 阈值；越低越容易合并重叠框。");
            slider_float_control(
                "nms_threshold",
                &app_config.detector.nms_threshold,
                0.01f, 1.0f, "%.2f");
            form_row(
                "最大候选数",
                "限制进入 NMS 和后处理的最高置信候选数量，避免异常输出放大延迟和内存占用。");
            ImGui::InputInt("##top_k", &app_config.detector.top_k);
            ImGui::EndTable();
        }
        end_config_panel();
    }

    void render_capture_form(AppConfig& app_config) {
        const bool udp =
            app_config.capture.backend == CaptureBackend::UDP_MJPEG;
        const bool xudp =
            app_config.capture.backend == CaptureBackend::XUDP_JPEG;
        const bool ndi = app_config.capture.backend == CaptureBackend::NDI;
        const bool network = udp || xudp || ndi;
        const bool network_source_required =
            (ndi && app_config.capture.ndi_frame_layout !=
                        NetworkFrameLayout::FULL_FRAME_1_TO_1) ||
            (udp && app_config.capture.udp_frame_layout !=
                        NetworkFrameLayout::FULL_FRAME_1_TO_1);
        const bool ndi_metadata_optional_source = ndi &&
            app_config.capture.ndi_require_frame_metadata;
        const bool source_fields_visible =
            network_source_required && !ndi_metadata_optional_source;
        const bool udp_source_required = udp &&
            app_config.capture.udp_frame_layout !=
                UdpFrameLayout::FULL_FRAME_1_TO_1;
        begin_config_panel("capture_panel", "画面");
        if (begin_form("capture_form", 126.0f)) {
            const char* backends[] = {
                "本机 DXGI", "UDP MJPEG", "XUDP JPEG", "NDI"};
            int backend = static_cast<int>(app_config.capture.backend);
            form_row(
                "采集后端",
                "选择本机 DXGI 或网络 UDP、XUDP、NDI 画面来源；不同后端使用各自的连接和几何契约。");
            if (ImGui::Combo(
                    "##capture_backend", &backend, backends,
                    static_cast<int>(std::size(backends)))) {
                app_config.capture.backend =
                    static_cast<CaptureBackend>(backend);
            }
            if (udp || xudp) {
                form_row(
                    "UDP 地址",
                    "填写 UDP/XUDP 监听地址，例如 udp://0.0.0.0:5000；启动时会严格解析并绑定端口。");
                ImGui::InputText(
                    "##udp_url", &app_config.capture.udp_url);
                form_row(
                    "读取超时 / ms",
                    "单次等待网络数据的最长时间；超时用于让采集线程及时检查停止和连接状态。");
                ImGui::InputInt(
                    "##udp_read_timeout_ms",
                    &app_config.capture.udp_read_timeout_ms);
                form_row(
                    "断流判定 / ms",
                    "连续未收到完整有效帧达到该时长后判定网络源断开，并向 Runtime 报告明确失败状态。");
                ImGui::InputInt(
                    "##udp_disconnect_timeout_ms",
                    &app_config.capture.udp_disconnect_timeout_ms);
                if (udp) {
                    const char* layouts[] = {
                        "完整画面 1:1",
                        "完整画面已缩放",
                        "主机中心 1:1 裁剪"};
                    int layout = static_cast<int>(
                        app_config.capture.udp_frame_layout);
                    form_row(
                        "网络画面语义",
                        "声明接收图像与主机 FOV/中心 ROI 的坐标关系；错误选择会导致检测框到主机坐标映射错误。");
                    if (ImGui::Combo(
                            "##udp_frame_layout", &layout, layouts,
                            static_cast<int>(std::size(layouts)))) {
                        app_config.capture.udp_frame_layout =
                            static_cast<UdpFrameLayout>(layout);
                        if (app_config.capture.udp_frame_layout ==
                            UdpFrameLayout::FULL_FRAME_1_TO_1) {
                            app_config.capture.udp_source_width = 0;
                            app_config.capture.udp_source_height = 0;
                        }
                    }
                    if (udp_source_required) {
                        form_row(
                            "主机 FOV 宽度",
                            "发送端主机完整画面的像素宽度，用于把已缩放或中心裁剪网络帧映射回主机坐标。");
                        ImGui::InputInt(
                            "##udp_source_width",
                            &app_config.capture.udp_source_width);
                        form_row(
                            "主机 FOV 高度",
                            "发送端主机完整画面的像素高度，用于把已缩放或中心裁剪网络帧映射回主机坐标。");
                        ImGui::InputInt(
                            "##udp_source_height",
                            &app_config.capture.udp_source_height);
                    }
                }
            } else if (ndi) {
                form_row(
                    "NDI 源名称",
                    "指定唯一 NDI 发送源；留空或匹配不唯一时不会猜测连接目标。");
                ImGui::InputText(
                    "##ndi_source_name", &app_config.capture.ndi_source_name);
                form_row(
                    "发现超时 / ms",
                    "等待目标 NDI 源出现在发现列表中的最长时间，超时后启动失败并报告原因。");
                ImGui::InputInt(
                    "##ndi_discovery_timeout_ms",
                    &app_config.capture.ndi_discovery_timeout_ms);
                form_row(
                    "接收超时 / ms",
                    "单次等待 NDI 视频帧的最长时间；用于保持停止请求和断流检测有界。");
                ImGui::InputInt(
                    "##ndi_receive_timeout_ms",
                    &app_config.capture.ndi_receive_timeout_ms);
                form_row(
                    "断流判定 / ms",
                    "连续未收到有效 NDI 视频帧达到该时长后判定断流，并向 Runtime 报告明确失败。");
                ImGui::InputInt(
                    "##ndi_disconnect_timeout_ms",
                    &app_config.capture.ndi_disconnect_timeout_ms);
                const char* layouts[] = {
                    "完整画面 1:1",
                    "完整画面已缩放",
                    "主机中心 1:1 裁剪"};
                int layout = static_cast<int>(
                    app_config.capture.ndi_frame_layout);
                form_row(
                    "网络画面语义",
                    "声明 NDI 图像与主机 FOV/中心 ROI 的坐标关系；可由 Xen metadata 提供或使用下方显式尺寸。");
                if (ImGui::Combo(
                        "##ndi_frame_layout", &layout, layouts,
                        static_cast<int>(std::size(layouts)))) {
                    app_config.capture.ndi_frame_layout =
                        static_cast<NetworkFrameLayout>(layout);
                    if (app_config.capture.ndi_frame_layout ==
                        NetworkFrameLayout::FULL_FRAME_1_TO_1) {
                        app_config.capture.ndi_source_width = 0;
                        app_config.capture.ndi_source_height = 0;
                    }
                }
                form_row(
                    "要求 Xen metadata",
                    "开启后每帧必须携带 Xen 几何 metadata，并以其作为主机 FOV 与 ROI 的事实源；缺失或非法时拒绝该帧。");
                toggle_switch(
                    "##ndi_require_frame_metadata",
                    &app_config.capture.ndi_require_frame_metadata);
                if (source_fields_visible) {
                    form_row(
                        "主机 FOV 宽度",
                        "未要求 Xen metadata 时，显式填写发送端主机完整画面的像素宽度以完成坐标映射。");
                    ImGui::InputInt(
                        "##ndi_source_width",
                        &app_config.capture.ndi_source_width);
                    form_row(
                        "主机 FOV 高度",
                        "未要求 Xen metadata 时，显式填写发送端主机完整画面的像素高度以完成坐标映射。");
                    ImGui::InputInt(
                        "##ndi_source_height",
                        &app_config.capture.ndi_source_height);
                }
            } else {
                form_row(
                    "适配器",
                    "选择 DXGI 显卡适配器索引；多 GPU 环境应与目标显示输出所属适配器一致。");
                ImGui::InputInt(
                    "##adapter_index", &app_config.capture.adapter_index);
                form_row(
                    "显示输出",
                    "选择所用适配器下的 DXGI 显示输出索引，即实际需要截取的桌面显示器。");
                ImGui::InputInt(
                    "##output_index", &app_config.capture.output_index);
            }
            form_row(
                "中心 ROI",
                "开启后按主机 FOV 中心自动计算 ROI 起点；关闭后使用下方 ROI X/Y 显式定位。");
            toggle_switch(
                "##center_roi", &app_config.capture.center_roi);
            form_row(
                "ROI 宽度",
                "检测输入区域的主机像素宽度；必须与模型和所选 Provider 的 shape 约束兼容。");
            ImGui::InputInt(
                "##roi_width", &app_config.capture.roi_width);
            form_row(
                "ROI 高度",
                "检测输入区域的主机像素高度；必须与模型和所选 Provider 的 shape 约束兼容。");
            ImGui::InputInt(
                "##roi_height", &app_config.capture.roi_height);
            if (!app_config.capture.center_roi) {
                form_row(
                    "ROI X",
                    "关闭中心 ROI 时，检测区域左上角相对主机 FOV 的水平像素坐标。");
                ImGui::InputInt("##roi_x", &app_config.capture.roi_x);
                form_row(
                    "ROI Y",
                    "关闭中心 ROI 时，检测区域左上角相对主机 FOV 的垂直像素坐标。");
                ImGui::InputInt("##roi_y", &app_config.capture.roi_y);
            }
            form_row(
                "超时 / ms",
                "DXGI 获取下一帧的最长等待时间；网络后端也用它约束通用采集轮询等待。");
            ImGui::InputInt(
                "##acquire_timeout_ms",
                &app_config.capture.acquire_timeout_ms);
            ImGui::EndTable();
        }
        end_config_panel();
    }

    void render_auxiliary_config(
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

    void render_trigger_config(const RuntimeSnapshot& snapshot, AppConfig& app_config,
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
                    reason = !snapshot.source_context.available ? "源端焦点桥接不可用，请启动源机焦点服务并检查连接" :
                        !snapshot.source_context.focused ? "源端游戏不在前台，请切回游戏" : "源端焦点会话变化，请松开许可键再按下";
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
            overlay::detail::trigger_session_status(snapshot.trigger, reason));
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

    void render_trigger_debug(AppConfig& app_config, bool can_edit) {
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

    void render_debug(const RuntimeSnapshot& snapshot, AppConfig& app_config,
                      bool can_edit, OverlayActions& actions,
                      const debug_session::Snapshot* debug_snapshot) {
        debug_panel.render_status(debug_snapshot, actions);
        ImGui::BeginDisabled(!can_edit || (debug_snapshot && debug_snapshot->busy));
        const auto key_active = current_virtual_key_state();
        if (can_edit) process_hotkey_capture(app_config,actions,key_active);
        if (begin_form("debug_hotkey_form",150.0f)) {
            form_row("启用测试快捷键", "这是快捷键路径的物理输出许可；保存配置后生效。仍需先准备测试模板，忙碌时不排队，按住不循环，释放后才能再次按下。");
            toggle_switch("##debug_test_enabled",&app_config.keyboard.debug_test_enabled);
            render_hotkey_row("测试键（按下）", "##debug_test_keys",
                "沿用现有按键绑定：按下追加、Esc清空。本机或已连接后端键均可捕获；拒绝左键、WASD及其他功能冲突。保存配置后生效。",
                HotkeyBindingTarget::DEBUG_TEST,app_config.keyboard.debug_test_virtual_keys,key_active);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        ImGui::TextWrapped("停止运行后测试，每次执行一组；身法编排与道具测试各自启用，F11只执行最后明确启用的页面。");
        ImGui::TextDisabled("准备与重复测试说明");
        show_help_tooltip("身法编排或道具测试明确启用后，F11使用该页最新有效草稿；浏览另一页不会接管，启用另一页才切换。标定与采集新弹道每组都需重新准备；已有弹道验证、急停和射击节奏可按模板重复，编辑后需重新准备。切换设备、启动 Runtime 或急停会撤销测试许可，无自动循环。生产组合效果在辅助页配置后单独验收。");
        if (!hotkey_capture_message.empty()) ImGui::TextWrapped("%s",hotkey_capture_message.c_str());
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

    void render_source_context_config(const RuntimeSnapshot& snapshot, AppConfig& app_config, bool can_edit) {
        begin_config_panel("source_context_panel", "源端焦点");
        ImGui::TextWrapped("源端失焦会撤销接管；恢复后松开快捷键再按。");
        show_help_tooltip("源状态桥接把游戏主机的前台状态传给辅机；切到其他程序时撤销急停接管，恢复后先松开快捷键再按下。");
        ImGui::BeginDisabled(!can_edit);
        auto& context = app_config.source_context;
        if (begin_form("source_context_form", 150.0f)) {
            form_row("启用源端状态", "可选的源机焦点桥接，默认关闭。仅在显式开启后强制检查配置的游戏进程是否在前台；关闭时各控制模块视为已聚焦，可用 F8/End 兜底。");
            toggle_switch("##source_context_enabled", &context.enabled);
            form_row("源端 IPv4", "游戏源端状态服务的 IPv4 地址；应与实际服务绑定地址及网络可达性一致。");
            ImGui::InputText("##source_context_host", &context.host);
            form_row("源端端口", "状态服务端口，范围 1～65535；0 表示尚未配置，启用前必须设置。");
            int port = context.port;
            if (ImGui::InputInt("##source_context_port", &port)) context.port = static_cast<std::uint16_t>(std::clamp(port, 0, 65535));
            form_row("目标进程名", "填写游戏源端实际进程名；只匹配该进程的前台状态，不用接收端 Xen 窗口代替。");
            ImGui::InputText("##source_context_process", &context.process_name);
            form_row("状态有效期 / ms", "源端状态超过有效期立即失去许可；范围 20～2000 ms，恢复后仍需新的许可键按下边沿。");
            slider_int_control("source_context_ttl", &context.ttl_ms, 20, 2000);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        ImGui::TextWrapped("认证：环境变量 XEN_SOURCE_CONTEXT_TOKEN。");
        show_help_tooltip("认证由环境变量 XEN_SOURCE_CONTEXT_TOKEN 提供；界面和配置文件不显示认证值。");
        ImGui::TextWrapped("源端状态：%s", !app_config.source_context.enabled ? "未启用（控制模块默认视为已聚焦）" :
            !snapshot.source_context.available ? "未就绪或已过期" :
            snapshot.source_context.focused ? "目标进程在前台" : "目标进程不在前台");
        if (snapshot.source_context.age_ms >= 0) ImGui::Text("状态年龄：%d ms", snapshot.source_context.age_ms);
        end_config_panel();
    }

    void render_aim_config(const RuntimeSnapshot& snapshot, AppConfig& app_config, bool can_edit) {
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

    void render_basic_aim_form(AppConfig& app_config) {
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

    void render_prediction_form(AppConfig& app_config) {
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

    void safety_gate_column(const char* label,
                            const char* value,
                            const ImVec4& color) {
        ImGui::TextColored(rgba(kMutedInk), "%s", label);
        status_dot_label(value, color);
    }

    void render_input_config(const RuntimeSnapshot& snapshot,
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
            ImGui::BeginDisabled(snapshot.aim_hold_active || !overlay::detail::output_arm_available(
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

    void render_mouse_form(AppConfig& app_config) {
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

    std::vector<int>* hotkey_binding(AppConfig& app_config) noexcept {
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

    void begin_hotkey_binding(
            HotkeyBindingTarget target,
            const std::array<bool, 256>& key_active) noexcept {
        hotkey_binding_target = target;
        hotkey_capture_message.clear();
        overlay::detail::begin_hotkey_capture(
            hotkey_capture_state, key_active,
            capture_device_valid ? &capture_device_keys : nullptr);
    }

    void render_hotkey_row(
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

    void process_hotkey_capture(
            AppConfig& app_config, OverlayActions& actions,
            const std::array<bool, 256>& key_active) {
        const bool capture_was_active = hotkey_capture_state.active;
        const auto capture_result = overlay::detail::update_hotkey_capture(
            hotkey_capture_state, key_active,
            capture_device_valid ? &capture_device_keys : nullptr);
        if (capture_was_active) actions.hotkey_capture_consumed = true;
        if (capture_result.type !=
                overlay::detail::HotkeyCaptureResultType::NONE) {
            std::vector<int>* binding = hotkey_binding(app_config);
            if (hotkey_binding_target == HotkeyBindingTarget::DEBUG_TEST && binding) {
                if (capture_result.type == overlay::detail::HotkeyCaptureResultType::CLEARED) {
                    binding->clear(); hotkey_capture_message = "调试测试快捷键已清空";
                } else if (capture_result.type == overlay::detail::HotkeyCaptureResultType::ASSIGNED) {
                    const int key = capture_result.virtual_key;
                    if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key))
                        hotkey_capture_message = "调试测试键不能使用左键、WASD或其他已绑定功能键";
                    else if (std::find(binding->begin(),binding->end(),key) == binding->end()) {
                        binding->push_back(key); hotkey_capture_message = "调试测试键已追加；保存配置后生效，每次按下只执行一组";
                    } else hotkey_capture_message = "该按键已在调试测试绑定中";
                }
            } else if (hotkey_binding_target == HotkeyBindingTarget::TRIGGER) {
                if (capture_result.type == overlay::detail::HotkeyCaptureResultType::CLEARED) {
                    app_config.trigger.hold_virtual_key = 0;
                    hotkey_capture_message = "扳机许可键已清空";
                } else if (capture_result.type == overlay::detail::HotkeyCaptureResultType::ASSIGNED) {
                    const int key = capture_result.virtual_key;
                    if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key)) {
                        hotkey_capture_message = "扳机许可键非法或与其他已启用功能冲突";
                    } else {
                        app_config.trigger.hold_virtual_key = key;
                        hotkey_capture_message = "扳机许可键已设置，可与瞄准共用";
                    }
                }
            } else if (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP) {
                if (capture_result.type ==
                        overlay::detail::HotkeyCaptureResultType::CLEARED) {
                    app_config.auto_stop.activation_virtual_key = 0;
                    hotkey_capture_message = "允许键已清空";
                } else if (capture_result.type ==
                        overlay::detail::HotkeyCaptureResultType::ASSIGNED) {
                    const int key = capture_result.virtual_key;
                    if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key)) {
                        hotkey_capture_message = "允许键非法或与其他已启用功能冲突";
                    } else {
                        app_config.auto_stop.activation_virtual_key = key;
                        hotkey_capture_message = "允许键已设置，可与瞄准输出或自动扳机共用";
                    }
                }
            } else if (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP_RELEASE && binding) {
                if (capture_result.type == overlay::detail::HotkeyCaptureResultType::CLEARED) {
                    binding->clear();
                    hotkey_capture_message = "急停释放键已清空";
                } else if (capture_result.type == overlay::detail::HotkeyCaptureResultType::ASSIGNED) {
                    const int key = capture_result.virtual_key;
                    if (config::detail::hotkey_binding_conflicts(app_config, hotkey_binding_target, key))
                        hotkey_capture_message = "释放键非法或与其他已启用功能冲突";
                    else if (std::find(binding->begin(), binding->end(), key) == binding->end()) {
                        binding->push_back(key);
                        hotkey_capture_message = "释放键已追加，任意一个键即可释放急停";
                    } else hotkey_capture_message = "该按键已在释放键列表中";
                }
            } else if (binding && capture_result.type ==
                    overlay::detail::HotkeyCaptureResultType::CLEARED) {
                binding->clear();
                hotkey_capture_message = "绑定已清空，该功能已禁用";
            } else if (binding && capture_result.type ==
                    overlay::detail::HotkeyCaptureResultType::ASSIGNED) {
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

    void render_keyboard_form(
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

    void render_settings(AppConfig& app_config, bool can_edit) {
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

    void render_log_settings(AppConfig& app_config, OverlayActions& actions) {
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

    void render_runtime_settings(AppConfig& app_config) {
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

    void render_ui_settings(AppConfig& app_config) {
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

    void workspace_button(const char* label, const char* help,
                          model_workspace::Action action, bool enabled,
                          OverlayActions& actions) {
        ImGui::BeginDisabled(!enabled);
        if (ImGui::Button(label)) actions.workspace_action = action;
        show_help_tooltip(help);
        ImGui::EndDisabled();
    }

    void workspace_status(const model_workspace::Snapshot& workspace,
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

    void render_collection(const RuntimeSnapshot& runtime,
                           model_workspace::Settings& settings,
                           const model_workspace::Snapshot& workspace,
                           OverlayActions& actions) {
        using Action = model_workspace::Action;
        const auto& collection = workspace.collection;
        const bool cpu_running = runtime.state == RuntimeState::RUNNING &&
            runtime.detector_reload_state != DetectorReloadState::LOADING &&
            !runtime.d3d11_cuda_interop && !runtime.d3d11_directml_interop;
        const bool idle = !collection.active && !collection.draining && !workspace.job_running;
        workspace_status(workspace, actions);
        ImGui::BeginDisabled(!idle);
        if (begin_form("collection_settings", 160.0f)) {
            form_row("数据根目录", "本地素材和作业目录；结束采集及后台作业后可修改。路径可含中文和空格。");
            ImGui::InputText("##collection_root", &settings.root_directory);
            form_row("类别名称 / ID 顺序", "按原模型 class_id 从 0 开始填写，用英文逗号分隔。必须保留全部类别语义与顺序；不要将现有多类模型改成单类。");
            if (ImGui::InputText("##collection_classes", &settings.class_names)) settings.class_schema_confirmed = false;
            form_row("类别语义已核对", "对照原训练配置或模型说明确认每个 ID 的名称后勾选。只知道 person/head 的分组不足以确认全部类别语义。");
            ImGui::BeginDisabled(settings.schema_model_sha256.empty());
            ImGui::Checkbox("##collection_schema_confirmed", &settings.class_schema_confirmed);
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        const auto schema_state = model_workspace::loaded_schema_state(
            settings.schema_model_path, settings.schema_model_sha256, settings.class_names,
            settings.class_schema_confirmed, runtime.active_model_path,
            runtime.active_model_sha256, runtime.active_model_class_names);
        {
            const bool schema_ok = schema_state == model_workspace::LoadedSchemaState::MATCHED;
            ImGui::TextColored(rgba(schema_ok ? kAccentStrong : kDanger), "模型身份：%s",
                model_workspace::loaded_schema_state_text(schema_state));
            show_help_tooltip("比较采集类别确认的模型路径、SHA-256 与类别顺序是否和 Runtime 当前已加载模型一致；仅读取内存快照，不读盘。");
            if (!runtime.active_model_sha256.empty())
                ImGui::TextDisabled("已加载 SHA-256 前缀：%s", runtime.active_model_sha256.substr(0, 16).c_str());
            const bool can_sync = idle && runtime.state == RuntimeState::RUNNING &&
                runtime.detector_reload_state != DetectorReloadState::LOADING &&
                schema_state != model_workspace::LoadedSchemaState::UNAVAILABLE &&
                schema_state != model_workspace::LoadedSchemaState::NAMES_INVALID &&
                schema_state != model_workspace::LoadedSchemaState::MATCHED;
            workspace_button("同步已加载模型类别",
                "用 Runtime 当前已加载 ONNX 的路径、SHA-256 与 names 元数据一次更新类别确认并保存设置；无需停止 Runtime 或安装 Python。names 缺失或无法安全解析时不可用，需对照原训练 data.yaml 手工核对。",
                Action::SYNC_LOADED_MODEL_SCHEMA, can_sync, actions);
        }
        ImGui::TextWrapped("先启动 CPU 画面 Runtime 并核对类别。空检测不等于负样本。");
        show_help_tooltip("只在需要时保存原图。先在检测页配置 CPU 画面来源并启动 Runtime，再核对类别语义。未检测到人物的图片仍需审核，不能直接作为负样本。");
        ImGui::Spacing();
        workspace_button("开始采集", "开始新的素材会话。必须已运行 CPU 画面 Runtime、模型未在重载、类别已确认且与可读取的模型类别顺序一致，后台作业已结束。若顺序冲突，请先同步已加载模型类别。", Action::START_COLLECTION,
            idle && cpu_running && settings.class_schema_confirmed &&
                schema_state != model_workspace::LoadedSchemaState::NAMES_MISMATCH, actions);
        ImGui::SameLine();
        workspace_button(collection.paused ? "继续采集" : "暂停采集", "暂停时不接收新素材；继续使用当前会话。", collection.paused ? Action::RESUME_COLLECTION : Action::PAUSE_COLLECTION,
            collection.active && !workspace.job_running && (collection.paused ? cpu_running : true), actions);
        ImGui::SameLine();
        workspace_button("结束采集", "立即停止接收新素材，后台完成已排队写入；收尾期间仍可操作界面，不停止 Runtime。", Action::STOP_COLLECTION, collection.active, actions);
        workspace_button("标记下一帧", "请求保存下一张有效 CPU 帧，可绕过自动质量与生存状态筛选以诊断；仍须通过已启用的来源焦点检查，不发送键鼠输入，仍受有界缓存和队列约束。", Action::MARK_SAMPLE,
            collection.active && !collection.paused && cpu_running, actions);
        ImGui::SameLine();
        workspace_button("打开数据目录", "打开配置的原始素材根目录，查看采集会话与图片。后台作业和导出结果请使用本页顶部的打开当前作业。", Action::OPEN_DATA_DIRECTORY, !settings.root_directory.empty(), actions);
        ImGui::TextWrapped("持续采集无总量上限；写盘失败会暂停并报错。");
        show_help_tooltip("持续采集不设数量或累计磁盘配额；结束采集前持续保存候选，实际写盘失败会暂停并显示错误。");
        ImGui::TextWrapped("状态：%s%s", collection.draining ? "正在完成写入" : collection.active ? "采集中" : "未采集",
            collection.active && collection.paused ? "（已暂停）" : "");
        ImGui::Text("保存 %llu   排队 %llu   丢弃 %llu   去重 %llu",
            static_cast<unsigned long long>(collection.saved), static_cast<unsigned long long>(collection.queued),
            static_cast<unsigned long long>(collection.dropped), static_cast<unsigned long long>(collection.duplicates));
        ImGui::Text("自动筛除 %llu", static_cast<unsigned long long>(collection.filtered));
        show_help_tooltip("自动策略跳过的候选，包括非探索时的空检测、无效生存上下文及严格近黑/近白画面；与队列丢弃、去重分别计数。不能保证排除所有菜单或评分板。");
        ImGui::Text("已写入 %.2f MiB", static_cast<double>(collection.bytes) / (1024.0 * 1024.0));
        const auto session_utf8 = collection.session_directory.u8string();
        ImGui::TextWrapped("当前会话：%s", reinterpret_cast<const char*>(session_utf8.c_str()));
        ImGui::Separator();
        if (ImGui::CollapsingHeader("采集策略")) {
            ImGui::BeginDisabled(!idle);
            if (begin_form("collection_strategy", 160.0f)) {
                form_row("候选间隔 / ms", "按需检查候选画面的最小时间间隔；近重复画面仍会被过滤，不代表定时必存。");
                ImGui::InputInt("##collection_interval", &settings.interval_ms);
                form_row("探索间隔 / ms", "为模型完全漏检的画面保留有限探索机会；无框图片仍是待审核样本，不能自动确认负样本。");
                ImGui::InputInt("##collection_exploration", &settings.exploration_interval_ms);
                ImGui::EndTable();
            }
            ImGui::EndDisabled();
        }
        if (ImGui::CollapsingHeader("自动整理与批量审核", ImGuiTreeNodeFlags_DefaultOpen)) {
            const bool review_idle = idle && runtime.state == RuntimeState::STOPPED;
            ImGui::TextWrapped("已有预览可随时打开；停止 Runtime 后整理、选择文件和导入。");
            show_help_tooltip("先自动整理重复图与疑难图，再批量看图确认。打开已生成预览无需停止 Runtime、采集或后台作业，不影响原始图片和自动标注。");
            workspace_button("自动整理并生成预览", "离线检查完整性、归组重复图并排列疑难样本，生成本地带框预览；不自动判定负样本、不启动训练。可使用训练页指定的离线预标注作对比。", Action::CURATE_REVIEW,
                review_idle && settings.class_schema_confirmed, actions);
            ImGui::SameLine();
            workspace_button("打开批量预览", "在浏览器打开本地审核页，支持筛选、多选、批量确认与少量改框。完成后导出审核结果JSON；关闭前先导出草稿。", Action::OPEN_REVIEW,
                !settings.review_preview_path.empty(), actions);
            workspace_button("选择审核结果文件", "选择浏览器下载的review-decisions.json，或已有外部审核review.json；选择本身不会导入。", Action::PICK_REVIEW_MANIFEST,
                review_idle, actions);
            ImGui::SameLine();
            workspace_button("导入审核结果", "校验图片身份、类别、正负状态和审核版本后追加审核记录；旧图原始标注不覆盖，只有已明确审核的结果进入训练导出。", Action::IMPORT_LABELS,
                review_idle && settings.class_schema_confirmed && !settings.review_manifest.empty(), actions);
            ImGui::TextWrapped("已选审核文件：%s", settings.review_manifest.c_str());
            workspace_button("取消整理作业", "请求当前后台作业取消，原始图片和已有审核结果保持；不停止或启动Runtime。", Action::CANCEL_JOB,
                workspace.job_running, actions);
        }
        ImGui::Separator();
    }

    void render_training(const RuntimeSnapshot& runtime,
                         model_workspace::Settings& settings,
                         const model_workspace::Snapshot& workspace,
                         OverlayActions& actions) {
        using Action = model_workspace::Action;
        const bool idle = !workspace.job_running && !workspace.collection.active && !workspace.collection.draining;
        const bool stopped = runtime.state == RuntimeState::STOPPED;
        workspace_status(workspace, actions);
        if (workspace.collection.draining)
            ImGui::TextWrapped("素材正在完成写入，请等待采集收尾后再运行数据或训练作业。");
        ImGui::TextWrapped("审核 → 导出数据集 → 训练 → 评估。未审核、失败、未知样本不能当负样本。");
        show_help_tooltip("流程：检查素材 → 自动预标注 → 采集页批量审核 / CVAT → 导入标签 → 导出数据集 → 训练 → 评估候选。未审核、失败、未知样本不能作为空标签训练。");
        ImGui::TextWrapped("环境检查：%s", workspace.environment_ready ? "已通过检查" : "未就绪 / 待检查");
        ImGui::TextWrapped("%s", workspace.environment_message.c_str());
        ImGui::TextWrapped("PT 检查：%s", workspace.weights_ready ? "已通过检查" : "未就绪 / 待检查");
        ImGui::TextWrapped("%s", workspace.weights_message.c_str());
        if (ImGui::CollapsingHeader("训练环境", workspace.environment_ready && workspace.weights_ready
                ? ImGuiTreeNodeFlags_None : ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::BeginDisabled(!idle);
            if (begin_form("training_environment", 156.0f)) {
                form_row("基础 Python", "填写用于创建独立训练环境的 Python 可执行文件完整路径；安装流程不会修改该基础环境。");
                ImGui::InputText("##training_base_python", &settings.base_python_executable);
                form_row("专用环境根目录", "安装或修复时在此目录内创建新的独立环境，保留旧环境；需要可写磁盘空间和联网下载依赖。");
                ImGui::InputText("##training_environment_root", &settings.environment_root);
                form_row("训练 Python", "当前执行训练作业的解释器。安装成功后切换为专用环境中的 Python；也可填写已有环境后点击检查环境验证依赖。");
                ImGui::InputText("##training_python", &settings.python_executable);
                form_row("可训练权重 / .pt", "填写来源明确的 PyTorch .pt 权重。用于训练初始化与 PT 检查；现有 ONNX 不能当作 .pt 恢复训练。修改路径后需重新确认来源。");
                if (ImGui::InputText("##training_weights", &settings.weights_path)) settings.trusted_weights = false;
                form_row("确认 PT 来源可信", "仅对你信任的权重勾选；PT 加载可能执行序列化内容。此确认不代表类别兼容或训练通过，检查 PT 无需先确认采集类别。");
                ImGui::Checkbox("##training_trusted_weights", &settings.trusted_weights);
                ImGui::EndTable();
            }
            ImGui::EndDisabled();
            workspace_button("检查环境", "停止 Runtime 后检查当前训练 Python 与依赖，结果显示在下方；检查或合成验证成功不代表真实数据训练成功。", Action::ENV_CHECK,
                idle && stopped, actions);
            ImGui::SameLine();
            workspace_button("安装 / 修复环境", "将联网下载训练依赖，在专用环境根目录创建新的独立环境并保留旧环境；需要 Runtime 停止且没有采集或后台作业。", Action::ENV_INSTALL,
                idle && stopped, actions);
            ImGui::SameLine();
            const auto& weights = settings.weights_path;
            const bool pt_selected = weights.size() >= 3 && weights[weights.size() - 3] == '.' &&
                (weights[weights.size() - 2] == 'p' || weights[weights.size() - 2] == 'P') &&
                (weights.back() == 't' || weights.back() == 'T');
            workspace_button("检查 PT", "加载可训练权重字段中已确认来源的 .pt，检查可加载性与模型信息；不要求采集类别已确认，不启动真实训练或设备。", Action::PT_CHECK,
                idle && stopped && settings.trusted_weights && pt_selected, actions);
        }
        ImGui::BeginDisabled(!idle);
        if (begin_form("training_tools", 156.0f)) {
            form_row("工具脚本", "填写仓库提供的模型数据流程 Python 脚本完整路径；后台作业通过该脚本执行，并在作业目录记录状态。");
            ImGui::InputText("##training_script", &settings.script_path);
            form_row("数据根目录", "与采集页共享的素材根目录；检查与预标注从这里读取素材。");
            ImGui::InputText("##training_root", &settings.root_directory);
            form_row("数据集目录", "填写导出的版本目录，目录内必须包含 data.yaml、dataset.json 和 dataset_identity.json；不要填写 YAML 文件本身。训练和评估校验已冻结的分组划分。");
            ImGui::InputText("##training_dataset", &settings.dataset_path);
            form_row("评估 / 预标注模型", "填写用于预标注或评估的 .onnx / .pt 完整路径；类别顺序必须兼容。检查素材可读取 ONNX metadata；只有评估通过兼容检查的 ONNX 可导入候选。");
            ImGui::InputText("##training_model", &settings.model_path);
            form_row("预标注结果 / JSON", "自动预标注成功后回填 prelabels.json；导出审核包使用该文件。可清空以采用采集时的原始预测框，已有人工审核标签优先。");
            ImGui::InputText("##training_prelabels", &settings.prelabels_path);
            form_row("审核清单 / JSON", "填写外部审核完成的 review.json 路径。顶层填写 reviewer；逐图 state 设为 VERIFIED_POSITIVE、VERIFIED_NEGATIVE 或 EXCLUDED。补全所有框；缺失标签不能当作负样本。");
            ImGui::InputText("##training_review", &settings.review_manifest);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        if (ImGui::CollapsingHeader("1. 数据准备与审核", ImGuiTreeNodeFlags_DefaultOpen)) {
            workspace_button("检查素材", "停止 Runtime 后检查素材并读取待评估模型的 ONNX metadata，帮助核对原始类别语义；无需先勾选类别确认。结果见作业目录的检查报告。", Action::INSPECT_DATA, idle && stopped, actions);
            ImGui::SameLine();
            workspace_button("自动预标注", "用评估 / 预标注模型字段中的 ONNX 或 .pt 生成待审核框；结果回填预标注结果路径，导出审核包继续使用。模型结果不直接成为已确认训练标签。", Action::PRELABEL, idle && stopped, actions);
            workspace_button("导出审核包", "导出图片与预标注，在 CVAT / 外部编辑器审核整张图的所有目标，将 YOLO 标签放回对应路径。review.json 顶层填写 reviewer，逐图 state 设 VERIFIED_POSITIVE / VERIFIED_NEGATIVE / EXCLUDED；缺失标签不能确认为负样本。", Action::EXPORT_REVIEW, idle && stopped, actions);
            ImGui::SameLine();
            workspace_button("导入审核标签", "读取审核清单路径中的 review.json 和对应标签；必须填写 reviewer 与逐图明确状态。未知、失败、缺失标签不视为空标注。", Action::IMPORT_LABELS, idle && stopped && !settings.review_manifest.empty(), actions);
            workspace_button("导出训练数据集", "只导出已审核正样本和显式确认的负样本，按会话分组留出验证数据；采集期间禁止导出。完成后把生成的版本目录填入数据集目录。", Action::EXPORT_DATASET, idle && stopped, actions);
        }
        if (ImGui::CollapsingHeader("2. 离线训练", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::BeginDisabled(!idle);
            if (begin_form("training_parameters", 156.0f)) {
                form_row("恢复未完成训练", "勾选后权重须为本工具未完成作业的 last.pt，数据版本、总轮数和输入尺寸保持原值；恢复优化器及epoch到新目录，保留原作业。更换数据请取消勾选，作为新的微调实验。");
                ImGui::Checkbox("##training_resume", &settings.resume_training);
                form_row("训练轮数", "完整遍历训练集的最大轮数；建议先用小规模已审核数据验证流程，再比较固定评估集。");
                ImGui::InputInt("##training_epochs", &settings.epochs);
                form_row("输入尺寸 / px", "训练输入边长，须与候选模型导出和 Runtime 输入契约相容；修改后需重新评估延迟与准确率。");
                ImGui::InputInt("##training_imgsz", &settings.image_size);
                form_row("批量大小 / 张", "一次训练迭代的图像数量；更大批量会减少每轮更新次数，需重新评估训练轮数。显存不足时减小并重新开始，不会自动修改正在执行的作业。");
                ImGui::InputInt("##training_batch", &settings.batch_size);
                form_row("数据加载进程", "0–8；0为主进程同步加载，增加可提前解码与增强图片，但会占用更多内存。按实测耗时选择，恢复训练须保持原值；仅在新作业生效。");
                ImGui::InputInt("##training_workers", &settings.loader_workers);
                form_row("训练设备", "填写 GPU 编号（例如 0）或 cpu。训练需先停止 Runtime，避免占用检测资源。");
                ImGui::InputText("##training_device", &settings.device);
                ImGui::EndTable();
            }
            ImGui::EndDisabled();
            workspace_button("开始训练", "使用已填写的 .pt 和数据集版本目录启动离线训练；必须停止 Runtime、结束采集且没有其他作业。不会自动替换生产模型。", Action::TRAIN,
                idle && stopped && settings.trusted_weights && !settings.weights_path.empty() && !settings.dataset_path.empty(), actions);
        }
        if (ImGui::CollapsingHeader("3. 评估与候选模型", ImGuiTreeNodeFlags_DefaultOpen)) {
            workspace_button("评估模型", "在固定验证数据上评估待评估模型；读取精确率、召回及误报报告，不能仅凭训练损失认定提升。", Action::EVALUATE,
                idle && stopped && !settings.model_path.empty() && !settings.dataset_path.empty(), actions);
            ImGui::SameLine();
            workspace_button("导入候选模型", "校验并登记评估后的候选模型；不自动重载 Runtime，不表示真实闭环验收通过。", Action::IMPORT_CANDIDATE,
                idle && stopped && workspace.job_operation == "evaluate" && workspace.job_state == "SUCCEEDED", actions);
            workspace_button("打开数据目录", "打开原始素材根目录查看采集会话和图片；此目录与后台作业目录不同。", Action::OPEN_DATA_DIRECTORY, !settings.root_directory.empty(), actions);
        }
    }

    void render_workspace(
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
        const WorkspacePage capture_page = hotkey_binding_target == HotkeyBindingTarget::DEBUG_TEST
            ? WorkspacePage::DEBUG :
            (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP || hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP_RELEASE || hotkey_binding_target == HotkeyBindingTarget::TRIGGER)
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
            "source_context_error", snapshot.source_context_error, kWarning, kWarningSoft);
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
                    render_overview(snapshot);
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
                case WorkspacePage::TRAINING:
                    render_training(snapshot, workspace_settings, workspace_snapshot, actions);
                    break;
                case WorkspacePage::DEBUG:
                    render_debug(snapshot, app_config, can_edit, actions, debug_snapshot);
                    break;
                case WorkspacePage::SETTINGS:
                    // 记录与日志可实时切换，放在设置首屏，不进入设备参数编辑锁。
                    render_log_settings(app_config, actions);
                    ImGui::Dummy(ImVec2(0.0f, 8.0f));
                    render_source_context_config(snapshot, app_config, can_edit);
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
};

Overlay::Overlay() : impl_(std::make_unique<Impl>()) {}
Overlay::~Overlay() { shutdown(); }

bool Overlay::init(const UiConfig& config) noexcept {
    if (!impl_) return false;
    try {
        impl_->programmatic_shutdown = false;
        Log::register_module("overlay", LogLevel::INFO);
        impl_->config = config;
        impl_->detached_preview_requested =
            config.open_detached_preview_on_start;
        ImGui_ImplWin32_EnableDpiAwareness();
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW window_class{
            sizeof(WNDCLASSEXW), CS_CLASSDC, Impl::window_proc, 0L, 0L,
            instance, nullptr, nullptr, nullptr, nullptr,
            kMainWindowClass, nullptr};
        if (!RegisterClassExW(&window_class) &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        WNDCLASSEXW detached_window_class = window_class;
        detached_window_class.style = CS_HREDRAW | CS_VREDRAW;
        detached_window_class.lpfnWndProc =
            Impl::detached_preview_window_proc;
        detached_window_class.lpszClassName =
            kDetachedPreviewWindowClass;
        if (!RegisterClassExW(&detached_window_class) &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            UnregisterClassW(kMainWindowClass, instance);
            return false;
        }
        impl_->window = CreateWindowExW(
            WS_EX_APPWINDOW,
            window_class.lpszClassName, L"Xen Precision Runtime",
            WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX |
                WS_MAXIMIZEBOX | WS_SYSMENU,
            CW_USEDEFAULT, CW_USEDEFAULT, config.width, config.height,
            nullptr, nullptr, instance, impl_.get());
        if (!impl_->window) return false;
        impl_->large_icon = static_cast<HICON>(LoadImageW(
            instance, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
            32, 32, LR_DEFAULTCOLOR));
        impl_->small_icon = static_cast<HICON>(LoadImageW(
            instance, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
            16, 16, LR_DEFAULTCOLOR));
        if (impl_->large_icon) {
            SendMessageW(
                impl_->window, WM_SETICON, ICON_BIG,
                reinterpret_cast<LPARAM>(impl_->large_icon));
        }
        if (impl_->small_icon) {
            SendMessageW(
                impl_->window, WM_SETICON, ICON_SMALL,
                reinterpret_cast<LPARAM>(impl_->small_icon));
        }
        apply_window_theme(impl_->window, config.theme);
        if (!impl_->create_device()) return false;

        IMGUI_CHECKVERSION();
        impl_->imgui_context = ImGui::CreateContext();
        ImGui::SetCurrentContext(impl_->imgui_context);
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.IniFilename = nullptr;
        impl_->body_font = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\msyh.ttc", 15.0f, nullptr,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        if (!impl_->body_font) {
            impl_->body_font = io.Fonts->AddFontDefault();
        }
        impl_->small_font = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\msyh.ttc", 12.0f, nullptr,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        if (!impl_->small_font) {
            impl_->small_font = impl_->body_font;
        }
        impl_->medium_font = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\msyhbd.ttc", 15.0f, nullptr,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        if (!impl_->medium_font) {
            impl_->medium_font = impl_->body_font;
        }
        impl_->title_font = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\msyhbd.ttc", 20.0f, nullptr,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        if (!impl_->title_font) {
            impl_->title_font = impl_->medium_font;
        }
        io.FontDefault = impl_->body_font;
        apply_codex_theme(config.theme);
        impl_->applied_theme = config.theme;
        if (!ImGui_ImplWin32_Init(impl_->window) ||
            !ImGui_ImplDX11_Init(
                impl_->device.Get(), impl_->context.Get())) {
            return false;
        }
        ShowWindow(impl_->window, SW_SHOWNORMAL);
        UpdateWindow(impl_->window);
        impl_->initialized = true;
        LOG_INFO("overlay", "Codex 双主题控制台 Overlay 已初始化");
        return true;
    } catch (...) {
        return false;
    }
}

bool Overlay::pump_messages(bool defer_close) noexcept {
    if (!impl_ || !impl_->initialized) return false;
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0U, 0U, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
        if (message.message == WM_QUIT) {
            impl_->close_requested = true;
        }
    }
    return defer_close || !impl_->close_requested;
}

bool Overlay::close_requested() const noexcept { return impl_ && impl_->close_requested; }
bool Overlay::background_busy() const noexcept { return impl_ && impl_->recoil_panel.busy(); }
void Overlay::poll_background() noexcept { if (impl_) impl_->recoil_panel.poll(); }
void Overlay::cancel_background() noexcept { if (impl_) impl_->recoil_panel.request_cancel(); }

bool Overlay::render(
        const RuntimeSnapshot& snapshot,
        const std::shared_ptr<const RuntimePreviewFrame>& preview,
        const OverlayModelCatalog& model_catalog,
        const OverlayBackendCatalog& backend_catalog,
        AppConfig& config,
        model_workspace::Settings& workspace_settings,
        const model_workspace::Snapshot& workspace_snapshot,
        const std::string& app_message,
        OverlayActions& actions,
        const KeyboardPollResult* keyboard_poll,
        const debug_session::Snapshot* debug_snapshot,
        const SessionArchiveStatus* archive_status) noexcept {
    if (!impl_ || !impl_->initialized || impl_->present_boundary.failed()) {
        return false;
    }
    try {
        actions = {};
        impl_->recoil_panel.poll();
        impl_->capture_device_valid = keyboard_poll && keyboard_poll->capture_state_valid;
        if (impl_->capture_device_valid) impl_->capture_device_keys = keyboard_poll->capture_virtual_keys;
        impl_->update_movement_hud(snapshot, keyboard_poll, config);
        impl_->update_metric_history(snapshot);
        if (impl_->person_class_ids != config.aim.person_class_ids ||
            impl_->head_class_ids != config.aim.head_class_ids) {
            impl_->person_class_ids = config.aim.person_class_ids;
            impl_->head_class_ids = config.aim.head_class_ids;
            if (impl_->detached_preview_window) {
                InvalidateRect(impl_->detached_preview_window, nullptr, FALSE);
            }
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (impl_->applied_theme != config.ui.theme) {
            apply_codex_theme(config.ui.theme);
            apply_window_theme(impl_->window, config.ui.theme);
            apply_window_theme(
                impl_->detached_preview_window, config.ui.theme);
            impl_->applied_theme = config.ui.theme;
        }
        ImGui::NewFrame();

        const ImGuiIO& io = ImGui::GetIO();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        constexpr ImGuiWindowFlags kWindowFlags =
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse;
        ImGui::Begin("XenRoot", nullptr, kWindowFlags);

        impl_->render_title_bar();
        ImGui::SetCursorPos(ImVec2(0.0f, kWindowTitleBarHeight));
        impl_->render_sidebar(snapshot);
        ImGui::SetCursorPos(ImVec2(
            kSidebarWidth, kWindowTitleBarHeight));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kSurface));
        ImGui::PushStyleVar(
            ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild(
            "workspace",
            ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
        if (impl_->close_requested) ImGui::TextWrapped("正在停止后台任务并确认设备清理，请稍候。窗口保持响应。");
        ImGui::BeginDisabled(impl_->close_requested);
        impl_->render_global_bar(snapshot, actions);
        impl_->render_workspace(
            snapshot, preview, model_catalog, backend_catalog,
            config, workspace_settings, workspace_snapshot, app_message, actions, debug_snapshot, archive_status);
        ImGui::EndDisabled();
        const bool detection_page_active =
            impl_->active_page == WorkspacePage::DETECTION;
        const bool preview_enabled =
            overlay::detail::preview_subscription_required(
                detection_page_active,
                impl_->preview_requested,
                impl_->detached_preview_requested);
        actions.preview_enabled_changed =
            preview_enabled != snapshot.preview_enabled;
        actions.preview_enabled = preview_enabled;
        if (!detection_page_active || !impl_->preview_requested) {
            impl_->release_preview_texture();
        }
        impl_->sync_detached_preview(preview);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::End();

        ImGui::Render();
        return impl_->present_boundary.render(
            impl_->render_target_adapter(), impl_->render_target.Get() != nullptr,
            config.ui.enable_vsync ? 1U : 0U, 0U);
    } catch (...) {
        return false;
    }
}

const std::string& Overlay::last_error() const noexcept {
    static const std::string kEmptyError;
    return impl_ ? impl_->present_boundary.last_error() : kEmptyError;
}

void Overlay::shutdown() noexcept {
    if (!impl_) return;
    // App 可能在完整资源清理后展示终局错误；整个程序化销毁阶段都不得
    // 用 WM_QUIT 抢先终止 MessageBox 的模态循环。
    impl_->programmatic_shutdown = true;
    impl_->movement_hud.shutdown();
    impl_->release_preview_texture();
    impl_->detached_preview_frame.reset();
    if (impl_->detached_preview_window) {
        DestroyWindow(impl_->detached_preview_window);
        impl_->detached_preview_window = nullptr;
    }
    impl_->release_detached_paint_buffer();
    overlay::detail::shutdown_imgui_context(impl_->imgui_context);
    impl_->initialized = false;
    impl_->destroy_render_target();
    impl_->swap_chain.Reset();
    impl_->context.Reset();
    impl_->device.Reset();
    if (impl_->window) {
        DestroyWindow(impl_->window);
        impl_->window = nullptr;
    }
    if (impl_->large_icon) {
        DestroyIcon(impl_->large_icon);
        impl_->large_icon = nullptr;
    }
    if (impl_->small_icon) {
        DestroyIcon(impl_->small_icon);
        impl_->small_icon = nullptr;
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    UnregisterClassW(kDetachedPreviewWindowClass, instance);
    UnregisterClassW(kMainWindowClass, instance);
}
