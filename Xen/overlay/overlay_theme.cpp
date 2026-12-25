#include "overlay/overlay_impl_internal.h"

#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <sstream>

namespace overlay::detail {

UiTheme g_active_theme = UiTheme::LIGHT;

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
        make_key_name_lparam(scan_code, extended));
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

unsigned int themed_rgb(unsigned int rgb) noexcept {
    return xen_ui::themed_rgb(g_active_theme, rgb);
}

ImVec4 rgba(unsigned int rgb, float alpha) noexcept {
    rgb = themed_rgb(rgb);
    return ImVec4(
        static_cast<float>((rgb >> 16) & 0xff) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xff) / 255.0f,
        static_cast<float>(rgb & 0xff) / 255.0f,
        alpha);
}

ImVec4 raw_rgba(unsigned int rgb, float alpha) noexcept {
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
                   ImGuiChildFlags flags) {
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

bool begin_form(const char* id, float label_width) {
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

} // namespace overlay::detail
