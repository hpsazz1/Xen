#ifndef OVERLAY_IMPL_INTERNAL_H
#define OVERLAY_IMPL_INTERNAL_H

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "overlay/overlay.h"
#include "config/hotkey_config_internal.h"
#include "config/ui_palette.h"
#include "overlay/overlay_internal.h"
#include "overlay/log_panel_internal.h"
#include "overlay/recoil_panel.h"
#include "overlay/input_training_panel.h"
#include "overlay/debug_panel.h"
#include "overlay/movement_panel.h"
#include "overlay/movement_hud.h"
#include "overlay/movement_hud_model.h"

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#ifdef ERROR
#undef ERROR
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

namespace overlay::detail {

using namespace xen_ui;

inline constexpr float kTopBarHeight = 56.0f;
inline constexpr float kSidebarWidth = 152.0f;
inline constexpr float kPanelRounding = 8.0f;
inline constexpr float kWindowTitleBarHeight = 36.0f;
inline constexpr float kTitleButtonWidth = 44.0f;
inline constexpr int kResizeBorder = 6;
inline constexpr std::size_t kMetricHistoryCapacity = 256;
// 与 Xen/app/xen.rc 保持一致，用于标题栏和任务栏图标。
inline constexpr int kAppIconResourceId = 101;
inline constexpr wchar_t kMainWindowClass[] = L"XenCodexOverlay";
inline constexpr wchar_t kDetachedPreviewWindowClass[] =
    L"XenDetachedDetectionPreview";
inline constexpr int kDetachedPreviewMinimumWidth = 320;
inline constexpr int kDetachedPreviewMinimumHeight = 280;

using OverlayMetricHistory =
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

extern UiTheme g_active_theme;

std::array<bool, 256> current_virtual_key_state() noexcept;
std::string virtual_key_name(int virtual_key);
std::string format_hotkey_binding(const std::vector<int>& virtual_keys);

unsigned int themed_rgb(unsigned int rgb) noexcept;
ImVec4 rgba(unsigned int rgb, float alpha = 1.0f) noexcept;
ImVec4 raw_rgba(unsigned int rgb, float alpha = 1.0f) noexcept;

void apply_codex_theme(UiTheme theme);
void apply_window_theme(HWND window, UiTheme theme) noexcept;

const char* page_title(WorkspacePage page) noexcept;
const char* page_context(WorkspacePage page) noexcept;
const char* runtime_label(RuntimeState state) noexcept;
ImVec4 runtime_color(RuntimeState state) noexcept;
ImVec4 capture_color(CaptureStatus status) noexcept;
ImVec4 detector_color(DetectionStatus status) noexcept;
const char* detector_reload_label(DetectorReloadState state) noexcept;
ImVec4 detector_reload_color(DetectorReloadState state) noexcept;
ImVec4 aim_color(AimStatus status) noexcept;
const char* track_state_label(TrackState state) noexcept;
ImVec4 mouse_color(MouseStatus status) noexcept;

void status_dot_label(const char* text, const ImVec4& color);
void draw_badge(const char* text,
                unsigned int foreground,
                unsigned int background);
void push_primary_button();
void push_danger_button();
void pop_colored_button();
void begin_surface(const char* id, const ImVec2& size,
                   ImGuiChildFlags flags = ImGuiChildFlags_None);
void end_surface();
bool begin_form(const char* id, float label_width = 148.0f);
void show_help_tooltip(const char* help);
void help_marker(const char* help);
void form_row(const char* label, const char* help);
bool toggle_switch(const char* id, bool* value);
bool theme_selector(const char* id, UiTheme* value);
bool slider_float_control(const char* id,
                          float* value,
                          float minimum,
                          float maximum,
                          const char* format);
bool slider_int_control(const char* id,
                        int* value,
                        int minimum,
                        int maximum);
void draw_timing_bar(double value,
                     double maximum,
                     const ImVec4& color);

} // namespace overlay::detail

struct Overlay::Impl {
    static HRESULT present_swap_chain(
            void* context,
            unsigned int sync_interval,
            unsigned int flags) noexcept;
    static void destroy_target(void* context) noexcept;
    static HRESULT resize_target(void* context, unsigned int width,
                                 unsigned int height) noexcept;
    static bool create_target(void* context) noexcept;
    static void draw_target(void* context) noexcept;
    overlay::detail::RenderTargetAdapter render_target_adapter() noexcept;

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
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swap_chain;
    overlay::detail::PresentBoundary present_boundary;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> render_target;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> preview_texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> preview_srv;
    HICON large_icon = nullptr;
    HICON small_icon = nullptr;
    ImFont* small_font = nullptr;
    ImFont* body_font = nullptr;
    ImFont* medium_font = nullptr;
    ImFont* title_font = nullptr;
    UiTheme applied_theme = UiTheme::LIGHT;
    overlay::detail::WorkspacePage active_page =
        overlay::detail::WorkspacePage::OVERVIEW;
    bool initialized = false;
    ImGuiContext* imgui_context = nullptr;
    bool close_requested = false;
    bool programmatic_shutdown = false;
    bool show_log_panel = false;
    bool show_dev_pages = false;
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
    overlay::detail::OverlayMetricHistory capture_fps_history;
    overlay::detail::OverlayMetricHistory total_latency_history;
    overlay::detail::OverlayMetricHistory target_confidence_history;
    std::uint64_t history_sequence = 0;
    bool history_runtime_active = false;
    overlay::detail::HotkeyBindingTarget hotkey_binding_target =
        overlay::detail::HotkeyBindingTarget::NONE;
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

    // Win32 / D3D11 / HUD / 独立预览 (overlay.cpp)
    void update_movement_hud(
            const RuntimeSnapshot& snapshot,
            const KeyboardPollResult* keyboard_poll,
            const AppConfig& config) noexcept;
    static LRESULT CALLBACK window_proc(
            HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK detached_preview_window_proc(
            HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    bool create_device() noexcept;
    bool create_render_target() noexcept;
    void destroy_render_target() noexcept;
    void release_preview_texture() noexcept;
    bool ensure_preview_texture(int width, int height) noexcept;
    bool upload_preview(
            const std::shared_ptr<const RuntimePreviewFrame>& preview) noexcept;
    bool ensure_detached_preview_window() noexcept;
    void sync_detached_preview(
            const std::shared_ptr<const RuntimePreviewFrame>& preview) noexcept;
    void release_detached_paint_buffer() noexcept;
    bool ensure_detached_paint_buffer(
            HDC window_dc, int width, int height) noexcept;
    void paint_detached_preview(HWND hwnd) noexcept;
    bool editable(const RuntimeSnapshot& snapshot) const noexcept;

    // 壳层、全局栏与概览页 (overlay_overview.cpp)
    void clear_metric_history() noexcept;
    void update_metric_history(const RuntimeSnapshot& snapshot) noexcept;
    void render_title_bar();
    bool nav_item(const char* label,
                  overlay::detail::WorkspacePage page,
                  const char* help);
    void render_sidebar(const RuntimeSnapshot& snapshot);
    void render_global_bar(const RuntimeSnapshot& snapshot,
                           OverlayActions& actions);
    void render_page_heading(bool can_save, OverlayActions& actions);
    void render_notice(const char* id,
                       const std::string& message,
                       unsigned int foreground,
                       unsigned int background);
    void metric_tile(const char* id,
                     const char* label,
                     const char* value,
                     const ImVec4& value_color);
    void render_latency_panel(const RuntimeSnapshot& snapshot);
    void render_module_panel(const RuntimeSnapshot& snapshot);
    void render_activity_panel(const RuntimeSnapshot& snapshot);
    static float metric_history_value(void* data, int index) noexcept;
    void render_metric_plot(const char* id,
                            const char* label,
                            const char* value_format,
                            overlay::detail::OverlayMetricHistory& history,
                            float scale_floor,
                            float fixed_scale_max,
                            unsigned int color);
    void render_history_panel();
    void render_log_panel();
    void render_algorithm_telemetry_panel(
        const RuntimeSnapshot& snapshot,
        const SessionArchiveStatus* archive_status);
    void render_overview(const RuntimeSnapshot& snapshot,
                         const SessionArchiveStatus* archive_status);

    // 检测与采集来源页 (overlay_detection_page.cpp)
    void begin_config_panel(const char* id, const char* title);
    void end_config_panel();
    void render_capture_geometry_panel(const RuntimeSnapshot& snapshot);
    void render_roi_preview(
            const RuntimeSnapshot& snapshot,
            const std::shared_ptr<const RuntimePreviewFrame>& preview);
    void render_detection_config(
            const RuntimeSnapshot& snapshot,
            const std::shared_ptr<const RuntimePreviewFrame>& preview,
            const OverlayModelCatalog& model_catalog,
            const OverlayBackendCatalog& backend_catalog,
            AppConfig& app_config,
            bool can_edit,
            OverlayActions& actions);
    void render_detector_reload_panel(const RuntimeSnapshot& snapshot,
                                      OverlayActions& actions);
    void render_detector_form(AppConfig& app_config,
                              const OverlayModelCatalog& model_catalog,
                              const OverlayBackendCatalog& backend_catalog,
                              OverlayActions& actions);
    void render_detector_tuning(AppConfig& app_config);
    void render_capture_form(AppConfig& app_config);

    // 辅助与调试页 (overlay_auxiliary_page.cpp)
    void render_auxiliary_config(
            const RuntimeSnapshot& snapshot, AppConfig& app_config,
            bool can_edit, OverlayActions& actions);
    void render_trigger_config(const RuntimeSnapshot& snapshot,
                               AppConfig& app_config,
                               bool can_edit,
                               const std::array<bool, 256>& key_active);
    void render_trigger_debug(AppConfig& app_config, bool can_edit);
    void render_debug(const RuntimeSnapshot& snapshot, AppConfig& app_config,
                      bool can_edit, OverlayActions& actions,
                      const debug_session::Snapshot* debug_snapshot);

    // 瞄准与键鼠安全输入页 (overlay_aim_input_page.cpp)
    void render_aim_config(const RuntimeSnapshot& snapshot,
                           AppConfig& app_config, bool can_edit);
    void render_basic_aim_form(AppConfig& app_config);
    void render_prediction_form(AppConfig& app_config);
    void safety_gate_column(const char* label,
                            const char* value,
                            const ImVec4& color);
    void render_input_config(const RuntimeSnapshot& snapshot,
                             AppConfig& app_config,
                             bool can_edit,
                             OverlayActions& actions);
    void render_mouse_form(AppConfig& app_config);
    std::vector<int>* hotkey_binding(AppConfig& app_config) noexcept;
    void begin_hotkey_binding(
            overlay::detail::HotkeyBindingTarget target,
            const std::array<bool, 256>& key_active) noexcept;
    void render_hotkey_row(
            const char* label,
            const char* id,
            const char* help,
            overlay::detail::HotkeyBindingTarget target,
            const std::vector<int>& binding,
            const std::array<bool, 256>& key_active);
    void process_hotkey_capture(
            AppConfig& app_config, OverlayActions& actions,
            const std::array<bool, 256>& key_active);
    void render_keyboard_form(
            AppConfig& app_config,
            OverlayActions& actions);

    // 设置、模型工作区与页面调度 (overlay_workspace_page.cpp)
    void render_settings(AppConfig& app_config, bool can_edit);
    void render_log_settings(AppConfig& app_config, OverlayActions& actions);
    void render_runtime_settings(AppConfig& app_config);
    void render_ui_settings(AppConfig& app_config);
    void workspace_button(const char* label, const char* help,
                          model_workspace::Action action, bool enabled,
                          OverlayActions& actions);
    void workspace_status(const model_workspace::Snapshot& workspace,
                          OverlayActions& actions);
    void render_collection(const RuntimeSnapshot& runtime,
                           model_workspace::Settings& settings,
                           const model_workspace::Snapshot& workspace,
                           OverlayActions& actions);
    void render_training(const RuntimeSnapshot& runtime,
                         model_workspace::Settings& settings,
                         const model_workspace::Snapshot& workspace,
                         OverlayActions& actions);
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
            const SessionArchiveStatus* archive_status);
};

#endif // OVERLAY_IMPL_INTERNAL_H
