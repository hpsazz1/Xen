// SPDX-License-Identifier: GPL-2.0-or-later
// OBS负责道具图片与菜单；独立录像同步小窗由Win32绘制，不进入中央NDI场景。
#include <windows.h>
#include <windowsx.h>
#include <winhttp.h>
#ifdef ERROR
#undef ERROR
#endif
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>
#include "model.h"
#include "radar_capture.h"
#include "window_surface.h"
#include "hotkeys.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

OBS_DECLARE_MODULE()
MODULE_EXPORT const char* obs_module_description(void) { return "Xen 道具参考图：OBS渲染、游戏右上角显示"; }
MODULE_EXPORT const char* obs_module_name(void) { return "Xen 道具提示"; }
MODULE_EXPORT const char* obs_module_author(void) { return "Xen"; }

namespace {
using Clock = std::chrono::steady_clock;
using Json = xen_obs::Json;
// 瞄点参考卡只保留“看得清瞄点”的尺寸；过大会遮挡右侧画面。
constexpr uint32_t kDefaultCardWidth = 760, kDefaultCardHeight = 566;
constexpr uint32_t kNoticeWidth = 360, kNoticeHeight = 112;
// 主菜单不再铺满屏幕：默认 1280×800，并在雷达开启时优先放到雷达右侧。
constexpr uint32_t kMenuWidth = 1280, kMenuHeight = 800;
constexpr long kCenterRoiSide = 320;
constexpr UINT kApplySettings = WM_APP + 21;
constexpr UINT kShowSyncMarker = WM_APP + 22, kSyncFailure = WM_APP + 23;
constexpr wchar_t kWindowClass[] = L"XenObsGrenadeReference";
constexpr char kSettingsSource[] = "xen_grenade_overlay_settings";

std::int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
std::int64_t system_ns() {
    FILETIME value{}; GetSystemTimePreciseAsFileTime(&value);
    ULARGE_INTEGER combined{}; combined.LowPart=value.dwLowDateTime; combined.HighPart=value.dwHighDateTime;
    return static_cast<std::int64_t>((combined.QuadPart-116444736000000000ULL)*100);
}

std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                        static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) throw std::runtime_error("UTF-8文本无效");
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                        result.data(), count);
    return result;
}

std::string string_field(const Json& value, const char* key) {
    const auto it = value.find(key);
    return it != value.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

uint32_t keyboard_modifiers() noexcept {
    uint32_t modifiers = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) modifiers |= INTERACT_SHIFT_KEY;
    if (GetKeyState(VK_CONTROL) & 0x8000) modifiers |= INTERACT_CONTROL_KEY;
    if (GetKeyState(VK_MENU) & 0x8000) modifiers |= INTERACT_ALT_KEY;
    if (GetKeyState(VK_CAPITAL) & 0x0001) modifiers |= INTERACT_CAPS_KEY;
    if (GetKeyState(VK_NUMLOCK) & 0x0001) modifiers |= INTERACT_NUMLOCK_KEY;
    return modifiers;
}

std::string utf16_to_utf8(wchar_t value) {
    char text[8]{};
    const int count = WideCharToMultiByte(CP_UTF8, 0, &value, 1, text,
        static_cast<int>(sizeof(text) - 1), nullptr, nullptr);
    return count > 0 ? std::string(text, static_cast<size_t>(count)) : std::string{};
}

struct InternetHandle {
    HINTERNET value = nullptr;
    explicit InternetHandle(HINTERNET input = nullptr) : value(input) {}
    ~InternetHandle() { if (value) WinHttpCloseHandle(value); }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
};

struct Endpoint {
    std::string base;
    std::wstring host;
    INTERNET_PORT port = 0;
};

Endpoint endpoint(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.size() > 512) throw std::runtime_error("辅机地址过长");
    const auto input = wide(url);
    URL_COMPONENTS parts{}; parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(input.c_str(), static_cast<DWORD>(input.size()), 0, &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTP || !parts.dwHostNameLength ||
        parts.dwUserNameLength || parts.dwPasswordLength || parts.dwExtraInfoLength ||
        (parts.dwUrlPathLength && std::wstring_view(parts.lpszUrlPath, parts.dwUrlPathLength) != L"/"))
        throw std::runtime_error("辅机地址应为http://地址:5015，不带路径或账号");
    return {std::move(url), std::wstring(parts.lpszHostName, parts.dwHostNameLength), parts.nPort};
}

struct HttpReply { DWORD status = 0; Json document = Json::object(); };

HttpReply request_json(HINTERNET session, HINTERNET connection, const std::string& path,
                      const Json* body = nullptr, std::int64_t* received_ns = nullptr) {
    const auto request_path = wide(path);
    InternetHandle request(WinHttpOpenRequest(connection, body ? L"POST" : L"GET", request_path.c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
    if (!request.value) throw std::runtime_error("建立HTTP请求失败");
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));
    auto content = body ? body->dump() : std::string{};
    const auto headers = body ? L"Content-Type: application/json\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
    if (!WinHttpSendRequest(request.value, headers, body ? DWORD(-1) : 0,
                            body ? content.data() : WINHTTP_NO_REQUEST_DATA,
                            static_cast<DWORD>(content.size()),static_cast<DWORD>(content.size()),0) ||
        !WinHttpReceiveResponse(request.value, nullptr))
        throw std::runtime_error("辅机HTTP连接不可用");
    DWORD status = 0, length = sizeof(status);
    if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX))
        throw std::runtime_error("辅机HTTP状态不可用");
    std::string bytes;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.value, &available)) throw std::runtime_error("读取HTTP内容失败");
        if (!available) break;
        if (Clock::now() >= deadline || bytes.size() + available > 8 * 1024 * 1024)
            throw std::runtime_error("辅机响应超过读取预算");
        const auto offset = bytes.size(); bytes.resize(offset + available);
        DWORD received = 0;
        if (!WinHttpReadData(request.value, bytes.data() + offset, available, &received))
            throw std::runtime_error("读取HTTP内容失败");
        bytes.resize(offset + received);
        if (!received) break;
    }
    if (received_ns) *received_ns=steady_ns();
    auto document = Json::parse(bytes, nullptr, false);
    if (document.is_discarded()) document = Json::object();
    (void)session;
    return {status, std::move(document)};
}
HttpReply get_json(HINTERNET session, HINTERNET connection, const std::string& path) {
    return request_json(session,connection,path);
}

struct Configuration {
    bool enabled = true;
    std::string url = "http://127.0.0.1:5015";
    std::string capture_python, capture_root, capture_destination;
    bool radar_enabled = false;
    int radar_roi_x = 10, radar_roi_y = 10, radar_roi_width = 479, radar_roi_height = 479;
    int radar_menu_interval_ms = 300;
    int radar_jpeg_quality = 85;
    // 训练模式一键传送：默认关闭，开启后只用合成键盘操作控制台，不产生鼠标输出。
    bool teleport_enabled = false;
    // 仅调试时允许外部截图捕获 OBS 菜单；默认仍从截图/录屏中排除。
    bool menu_capture_visible = false;
    int console_virtual_key = 0xC0; // VK_OEM_3，默认 ~
    int console_delay_ms = 180;
    int type_delay_ms = 8;
    uint64_t revision = 0;
};

struct Publication {
    xen_obs::View view;
    Json selection;
    Json hud_card_payload;
    Clock::time_point received{};
    uint64_t configuration = 0;
};
struct SyncJob {
    std::string marker_id;
    uint64_t configuration = 0;
    std::int64_t issued_at_ns = 0;
    bool painted = false;
    Json packet;
};
struct AlignJob {
    std::string plan_id;
    bool has_angles = false;
    double target_yaw = 0.0;
    double target_pitch = 0.0;
};

class Manager;
std::unique_ptr<Manager> manager;

class Manager {
public:
    ~Manager() { stop(); }

    void configure(obs_data_t* settings) noexcept {
        try {
            Configuration next;
            next.enabled = obs_data_get_bool(settings, "enabled");
            next.url = obs_data_get_string(settings, "auxiliary_url");
            next.capture_python = obs_data_get_string(settings, "capture_python");
            next.capture_root = obs_data_get_string(settings, "capture_root");
            next.capture_destination = obs_data_get_string(settings, "capture_destination");
            next.radar_enabled = obs_data_get_bool(settings, "radar_enabled");
            next.radar_roi_x = static_cast<int>(obs_data_get_int(settings, "radar_roi_x"));
            next.radar_roi_y = static_cast<int>(obs_data_get_int(settings, "radar_roi_y"));
            next.radar_roi_width = static_cast<int>(obs_data_get_int(settings, "radar_roi_width"));
            next.radar_roi_height = static_cast<int>(obs_data_get_int(settings, "radar_roi_height"));
            next.radar_menu_interval_ms = static_cast<int>(obs_data_get_int(settings, "radar_menu_interval_ms"));
            next.radar_jpeg_quality = static_cast<int>(obs_data_get_int(settings, "radar_jpeg_quality"));
            next.teleport_enabled = obs_data_get_bool(settings, "teleport_enabled");
            next.menu_capture_visible = obs_data_get_bool(settings, "menu_capture_visible");
            next.console_virtual_key = static_cast<int>(obs_data_get_int(settings, "console_virtual_key"));
            next.console_delay_ms = static_cast<int>(obs_data_get_int(settings, "console_delay_ms"));
            next.type_delay_ms = static_cast<int>(obs_data_get_int(settings, "type_delay_ms"));
            {
                std::lock_guard lock(mutex_);
                next.revision = configuration_.revision + 1;
                configuration_ = next;
                publication_.reset();
            }
            if (!config_file_.empty()) {
                obs_data_t* saved = obs_data_create();
                obs_data_set_bool(saved, "enabled", next.enabled);
                obs_data_set_string(saved, "auxiliary_url", next.url.c_str());
                obs_data_set_string(saved, "capture_python", next.capture_python.c_str());
                obs_data_set_string(saved, "capture_root", next.capture_root.c_str());
                obs_data_set_string(saved, "capture_destination", next.capture_destination.c_str());
                obs_data_set_bool(saved, "radar_enabled", next.radar_enabled);
                obs_data_set_int(saved, "radar_roi_x", next.radar_roi_x);
                obs_data_set_int(saved, "radar_roi_y", next.radar_roi_y);
                obs_data_set_int(saved, "radar_roi_width", next.radar_roi_width);
                obs_data_set_int(saved, "radar_roi_height", next.radar_roi_height);
                obs_data_set_int(saved, "radar_menu_interval_ms", next.radar_menu_interval_ms);
                obs_data_set_int(saved, "radar_jpeg_quality", next.radar_jpeg_quality);
                obs_data_set_bool(saved, "teleport_enabled", next.teleport_enabled);
                obs_data_set_bool(saved, "menu_capture_visible", next.menu_capture_visible);
                obs_data_set_int(saved, "console_virtual_key", next.console_virtual_key);
                obs_data_set_int(saved, "console_delay_ms", next.console_delay_ms);
                obs_data_set_int(saved, "type_delay_ms", next.type_delay_ms);
                if (!obs_data_save_json_safe(saved, config_file_.c_str(), "tmp", "bak"))
                    blog(LOG_WARNING, "[xen-obs-overlay] 配置未能保存");
                obs_data_release(saved);
            }
            condition_.notify_all();
            if (const auto window = handle_.load()) PostMessageW(window, kApplySettings, 0, 0);
        } catch (...) { blog(LOG_WARNING, "[xen-obs-overlay] 配置未能更新"); }
    }

    void start() {
        if (started_) return;
        started_ = true;
        char* config_path = obs_module_config_path("settings.json");
        if (!config_path) throw std::runtime_error("OBS插件配置路径不可用");
        config_file_ = config_path; bfree(config_path);
        std::filesystem::create_directories(std::filesystem::path(wide(config_file_)).parent_path());
        obs_data_t* settings = obs_data_create_from_json_file_safe(config_file_.c_str(), "bak");
        if (!settings) settings = obs_data_create();
        obs_data_set_default_bool(settings, "enabled", true);
        obs_data_set_default_string(settings, "auxiliary_url", "http://127.0.0.1:5015");
        obs_data_set_default_bool(settings, "radar_enabled", false);
        obs_data_set_default_int(settings, "radar_roi_x", 10);
        obs_data_set_default_int(settings, "radar_roi_y", 10);
        obs_data_set_default_int(settings, "radar_roi_width", 479);
        obs_data_set_default_int(settings, "radar_roi_height", 479);
        obs_data_set_default_int(settings, "radar_menu_interval_ms", 300);
        obs_data_set_default_int(settings, "radar_jpeg_quality", 85);
        obs_data_set_default_bool(settings, "teleport_enabled", false);
        obs_data_set_default_bool(settings, "menu_capture_visible", false);
        obs_data_set_default_int(settings, "console_virtual_key", 0xC0);
        obs_data_set_default_int(settings, "console_delay_ms", 180);
        obs_data_set_default_int(settings, "type_delay_ms", 8);
        settings_source_ = obs_source_create_private(kSettingsSource, "Xen 道具提示设置", settings);
        obs_data_release(settings);
        if (!settings_source_) throw std::runtime_error("OBS提示设置源创建失败");

        char* html_path = obs_module_file("reference.html");
        if (!html_path) throw std::runtime_error("缺少reference.html");
        std::string path = html_path; bfree(html_path);
        page_url_ = xen_obs::file_url(std::filesystem::path(wide(path)));

        HMODULE instance = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&window_proc), &instance);
        WNDCLASSEXW descriptor{}; descriptor.cbSize = sizeof(descriptor);
        descriptor.lpfnWndProc = window_proc; descriptor.hInstance = instance;
        descriptor.lpszClassName = kWindowClass;
        descriptor.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!RegisterClassExW(&descriptor) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("OBS提示窗口注册失败");
        instance_ = instance;
        sync_source_session_="obs-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(GetTickCount64());
        const auto window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
            WS_EX_TRANSPARENT, kWindowClass, L"Xen OBS 道具提示", WS_POPUP,
            0, 0, kDefaultCardWidth, kDefaultCardHeight, nullptr, nullptr, instance_, this);
        if (!window) throw std::runtime_error("OBS提示窗口创建失败");
        handle_.store(window);
        prepare_window(window, 230, !configuration_.menu_capture_visible);
        obs_data_t* browser_settings = obs_data_create();
        obs_data_set_bool(browser_settings, "is_local_file", false);
        obs_data_set_string(browser_settings, "url", (page_url_ + "?payload=%7B%7D").c_str());
        obs_data_set_int(browser_settings, "width", kDefaultCardWidth);
        obs_data_set_int(browser_settings, "height", kDefaultCardHeight);
        obs_data_set_int(browser_settings, "fps", 20);
        obs_data_set_bool(browser_settings, "fps_custom", true);
        obs_data_set_bool(browser_settings, "shutdown", false);
        obs_data_set_bool(browser_settings, "reroute_audio", false);
        browser_ = obs_source_create_private("browser_source", "Xen 道具参考渲染", browser_settings);
        obs_data_release(browser_settings);
        if (!browser_) throw std::runtime_error("OBS浏览器源不可用");
        obs_source_set_muted(browser_, true);

        if (!recreate_reference_display(window, kDefaultCardWidth, kDefaultCardHeight))
            throw std::runtime_error("OBS提示GPU显示创建失败");
        verify_capture_exclusion(window, configuration_.menu_capture_visible);
        Configuration menu_capture_config;
        { std::lock_guard lock(mutex_); menu_capture_config = configuration_; }
        menu_window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            kWindowClass, L"Xen OBS 道具菜单", WS_POPUP, 0, 0, kMenuWidth, kMenuHeight,
            nullptr, nullptr, instance_, this);
        if (!menu_window_) throw std::runtime_error("OBS道具菜单创建失败");
        prepare_window(menu_window_, 235, !menu_capture_config.menu_capture_visible);
        obs_data_t* menu_settings = obs_data_create();
        obs_data_set_string(menu_settings, "url", "about:blank");
        obs_data_set_int(menu_settings, "width", kMenuWidth);
        obs_data_set_int(menu_settings, "height", kMenuHeight);
        obs_data_set_int(menu_settings, "fps", 20);
        obs_data_set_bool(menu_settings, "fps_custom", true);
        obs_data_set_bool(menu_settings, "shutdown", false);
        menu_browser_ = obs_source_create_private("browser_source", "Xen 道具菜单渲染", menu_settings);
        obs_data_release(menu_settings);
        if (!menu_browser_) throw std::runtime_error("OBS菜单浏览器源不可用");
        obs_source_set_muted(menu_browser_, true);
        if (!configuration_.url.empty()) {
            const auto url = configuration_.url + "/obs-menu";
            obs_data_t* startup = obs_source_get_settings(menu_browser_);
            obs_data_set_string(startup, "url", url.c_str());
            obs_source_update(menu_browser_, startup); obs_data_release(startup);
            menu_page_loaded_ = true; menu_page_url_ = url;
            obs_source_inc_showing(menu_browser_);
        }
        if (!recreate_menu_display(menu_window_, kMenuWidth, kMenuHeight))
            throw std::runtime_error("OBS菜单GPU显示创建失败");
        verify_menu_capture_exclusion(menu_window_, menu_capture_config.menu_capture_visible);
        create_hud_windows();
        applied_capture_visible_ = menu_capture_config.menu_capture_visible;
        sync_window_=CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
            WS_EX_LAYERED | WS_EX_TRANSPARENT,kWindowClass,L"Xen 录像同步标记",WS_POPUP,
            0,0,560,64,nullptr,nullptr,instance_,this);
        if (!sync_window_ || xen_obs::prepare_sync_window(sync_window_) != ERROR_SUCCESS)
            throw std::runtime_error("录像同步窗口创建或录制属性设置失败");
        for (size_t index=0;index<hotkey_ids_.size();++index)
            hotkey_ids_[index] = GlobalAddAtomW(xen_obs::kHotkeys[index].atom_name);
        SetTimer(window, 1, 100, nullptr);
        // 自动走位单独用 10ms 定时器释放脉冲，避免 100ms 主定时器把 80ms/30ms 脉冲
        // 实际延长到约 100ms；雷达位置仍由雷达线程约 80ms 更新。主 tick 不再调用走位。
        SetTimer(window, 2, 10, nullptr);
        worker_ = std::thread([this] { poll(); });
        radar_worker_ = std::thread([this] { radar_loop(); });
        blog(LOG_INFO, "[xen-obs-overlay] 已加载：OBS私有浏览器源与桌面显示，不加入NDI场景");
    }

    void open_settings() {
        if (settings_source_) obs_frontend_open_source_properties(settings_source_);
    }

    struct HudRects { long x, y, w, h; };
    HudRects hud_rects() const {
        const auto desktop = primary_monitor_rect();
        return {desktop.left + configuration_.radar_roi_x + 4,
                desktop.top + configuration_.radar_roi_y + configuration_.radar_roi_height + 80,
                std::max(360L, static_cast<long>(configuration_.radar_roi_width)),
                132};
    }
    std::string hud_base() const {
        std::string url = configuration_.url;
        while (!url.empty() && url.back() == '/') url.pop_back();
        return url;
    }
    void update_hud_url(obs_source_t* browser, const char* side, const std::string& base) {
        if (!browser) return;
        obs_data_t* settings = obs_source_get_settings(browser);
        obs_data_set_string(settings,"url",(base + "/auto-hud?side=" + side).c_str());
        obs_source_update(browser,settings); obs_data_release(settings);
    }
    void update_hud_urls(const std::string& url) {
        std::string base = url;
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (base.empty() || base == hud_url_) return;
        hud_url_ = base;
        update_hud_url(hud_left_browser_,"left",base);
        update_hud_url(hud_right_browser_,"right",base);
    }
    static void draw_hud_browser(obs_source_t* source, uint32_t cx, uint32_t cy) {
        if (!source) return;
        gs_viewport_push(); gs_projection_push(); gs_matrix_push();
        gs_set_viewport(0, 0, cx, cy);
        gs_ortho(0.0f, static_cast<float>(obs_source_get_width(source)), 0.0f,
                 static_cast<float>(obs_source_get_height(source)), -100.0f, 100.0f);
        gs_matrix_identity();
        obs_source_video_render(source);
        gs_matrix_pop(); gs_projection_pop(); gs_viewport_pop();
    }
    static void draw_hud_left(void* data, uint32_t cx, uint32_t cy) {
        auto* self = static_cast<Manager*>(data);
        draw_hud_browser(self->hud_left_browser_, cx, cy);
    }
    static void draw_hud_right(void* data, uint32_t cx, uint32_t cy) {
        auto* self = static_cast<Manager*>(data);
        draw_hud_browser(self->hud_right_browser_, cx, cy);
    }
    void create_hud_windows() {
        const auto rects = hud_rects();
        const auto create = [&](const wchar_t* title, long x, long y, long w, long h, HWND& window) {
            window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
                WS_EX_LAYERED | WS_EX_TRANSPARENT, kWindowClass, title, WS_POPUP,
                x, y, w, h, nullptr, nullptr, instance_, this);
            if (!window) throw std::runtime_error("OBS 自动点位 HUD 窗口创建失败");
            prepare_colorkey_window(window, RGB(0,0,0), !configuration_.menu_capture_visible);
            xen_obs::round_desktop_window(window, w, h);
            SetWindowPos(window, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
            ShowWindow(window, SW_HIDE);
        };
        create(L"Xen 自动点位 HUD", rects.x, rects.y, rects.w, rects.h, hud_left_window_);
    }
    void paint_hud(HWND window, HDC dc) {
        RECT client{}; GetClientRect(window,&client);
        HBRUSH brush = CreateSolidBrush(RGB(0,0,0));
        FillRect(dc,&client,brush); DeleteObject(brush);
        SetBkMode(dc,TRANSPARENT);
        Json data; std::string throwTime; Json moveHud; bool showMoveHud = false;
        {
            std::lock_guard lock(hud_mutex_);
            data = hud_display_;
            throwTime = hud_throw_time_;
            moveHud = movement_hud_;
            showMoveHud = hud_show_movement_;
        }
        const bool matched = data.value("matched",false);
        const bool moveMatched = showMoveHud && moveHud.value("matched",false);
        const bool positionMatched = data.value("position_matched",false);
        const auto u8 = [&](const char* key) {
            std::string value;
            if (data.contains(key) && data[key].is_string()) value = data[key].get<std::string>();
            return wide(value);
        };
        const auto held = u8("held");
        std::wstring plan = matched ? u8("plan") : std::wstring{};
        const int spIdx = data.value("station_plan_index", 0);
        const int spCnt = data.value("station_plan_count", 0);
        if (matched && spCnt >= 2 && spIdx >= 1) {
            plan += L"  [" + std::to_wstring(spIdx) + L"/" + std::to_wstring(spCnt) + L" · ]切点]";
        }
        const auto target = u8("target_item");
        HFONT valueFont = CreateFontW(-19,0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH|FF_DONTCARE,
            L"Microsoft YaHei UI");
        HFONT labelFont = CreateFontW(-15,0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH|FF_DONTCARE,
            L"Microsoft YaHei UI");
        HFONT statusFont = CreateFontW(-13,0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH|FF_DONTCARE,
            L"Microsoft YaHei UI");
        const auto draw = [&](const std::wstring& text, RECT rect, HFONT font, UINT format, COLORREF color) {
            const HFONT previous = font ? static_cast<HFONT>(SelectObject(dc,font)) : nullptr;
            SetTextColor(dc,color);
            DrawTextW(dc,text.c_str(),-1,&rect,format);
            if (previous) SelectObject(dc,previous);
        };
        const auto label = [&](const wchar_t* text, int x, int y) {
            RECT rect{x,y,x+68,y+22};
            draw(text,rect,labelFont,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX,RGB(255,214,102));
        };
        const auto value = [&](const std::wstring& text, int x, int y, int right, COLORREF color=RGB(255,255,255)) {
            RECT rect{x,y,right,y+22};
            draw(text,rect,valueFont,DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS|DT_NOPREFIX,color);
        };
        const auto planValue = [&](const std::wstring& text, int x, int y, int right, int bottom) {
            RECT rect{x,y,right,bottom};
            draw(text,rect,valueFont,DT_WORDBREAK|DT_NOPREFIX,RGB(255,255,255));
        };
        const auto status = [&](const std::wstring& text, int x, int y, int right, COLORREF color) {
            RECT rect{x,y,right,y+22};
            draw(text,rect,statusFont,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX,color);
        };
        if (moveMatched) {
            const auto mu8 = [&](const char* key) {
                std::string value;
                if (moveHud.contains(key) && moveHud[key].is_string()) value = moveHud[key].get<std::string>();
                return wide(value);
            };
            std::wstring mName = mu8("name");
            const int mCandIdx = moveHud.value("candidate_index", 0);
            const int mCandCnt = moveHud.value("candidate_count", 0);
            if (mCandCnt >= 2 && mCandIdx >= 1) {
                mName += L"  [" + std::to_wstring(mCandIdx) + L"/" + std::to_wstring(mCandCnt) + L" · ]切点]";
            }
            const auto mState = moveHud.value("state",std::string{});
            const auto mMsg = mu8("message");
            const double mDist = moveHud.value("distance",0.0);
            const double mDyaw = moveHud.value("yaw_delta",0.0);
            const bool mKnife = moveHud.value("holding_knife",false);
            label(L"身法点位",8,2);
            planValue(mName,78,2,client.right-6,52);
            std::wostringstream posLine;
            posLine << L"距离 " << std::fixed << std::setprecision(1) << mDist << L"u · 水平差 "
                    << (mDyaw >= 0 ? L"+" : L"") << mDyaw << L"°";
            const COLORREF stateColor = (mState == "completed" || mState == "running")
                ? RGB(127,227,163)
                : (mState == "stuck" || mState == "failed" || mState == "need_knife")
                    ? RGB(255,150,90)
                    : RGB(130,210,255);
            status(posLine.str(),78,54,client.right-6,stateColor);
            label(L"当前状态",8,78);
            value(mMsg,78,78,client.right-6,stateColor);
            label(L"持刀校验",8,102);
            value(mKnife ? L"已持刀（就绪）" : L"未持刀（请切刀）",78,102,client.right-6,
                  mKnife ? RGB(127,227,163) : RGB(255,180,80));
            if (labelFont) DeleteObject(labelFont);
            if (valueFont) DeleteObject(valueFont);
            if (statusFont) DeleteObject(statusFont);
            return;
        }
        const auto measuredPlanHeight = [&] {
            RECT rect{0,0,std::max(1,static_cast<int>(client.right)-84),0};
            const HFONT previous = valueFont ? static_cast<HFONT>(SelectObject(dc,valueFont)) : nullptr;
            DrawTextW(dc,plan.c_str(),-1,&rect,DT_CALCRECT|DT_WORDBREAK|DT_NOPREFIX);
            if (previous) SelectObject(dc,previous);
            return std::clamp<int>(static_cast<int>(rect.bottom-rect.top),24,50);
        }();
        const int planBottom = 2 + measuredPlanHeight;
        const int positionTop = planBottom + 2;
        const int itemTop = positionTop + 24;
        const int timeTop = itemTop + 24;
        label(L"自动瞄点",8,2);
        planValue(plan,78,2,client.right-6,planBottom);
        if (matched) {
            std::wostringstream positionText;
            const auto spawnStatus = xen_obs::hud_spawn_status(data);
            if (!spawnStatus.empty()) {
                positionText << wide(spawnStatus);
            } else if (data.value("position_pending",false) || !data.contains("position_distance") ||
                       !data["position_distance"].is_number()) {
                positionText << L"站位待确认";
            } else {
                const double positionDistance = data["position_distance"].get<double>();
                const double positionExcess = xen_obs::hud_position_excess(positionDistance);
                positionText << (positionMatched ? L"位置匹配 " : L"位置不匹配 ")
                             << std::fixed << std::setprecision(1) << positionDistance << L"u"
                             << L" · 还差 " << positionExcess << L"u";
            }
            status(positionText.str(),78,positionTop,client.right-6,
                positionMatched?RGB(127,227,163):RGB(255,180,80));
        }
        label(L"目标道具",8,itemTop);
        value(target,78,itemTop,194);
        label(L"手持道具",200,itemTop);
        value(held,270,itemTop,client.right-6);
        label(L"投掷时间",8,timeTop);
        value(wide(throwTime),78,timeTop,client.right-6);
        if (labelFont) DeleteObject(labelFont);
        if (valueFont) DeleteObject(valueFont);
        if (statusFont) DeleteObject(statusFont);
    }
    LRESULT hud_message(HWND window, UINT message, WPARAM wp, LPARAM lp) noexcept {
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window,&paint);
            paint_hud(window,dc);
            EndPaint(window,&paint);
            return 0;
        }
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_CLOSE) { ShowWindow(window,SW_HIDE); return 0; }
        return DefWindowProcW(window,message,wp,lp);
    }
    void show_hud_windows(bool show) noexcept {
        if (!hud_left_window_) return;
        if (show == hud_visible_) return;
        if (show) {
            ShowWindow(hud_left_window_, SW_SHOWNOACTIVATE);
        } else {
            ShowWindow(hud_left_window_, SW_HIDE);
        }
        hud_visible_ = show;
    }

    void stop() noexcept {
        if (stopping_.exchange(true)) return;
        radar_stopping_.store(true);
        condition_.notify_all();
        if (radar_worker_.joinable()) radar_worker_.join();
        if (worker_.joinable()) worker_.join();
        if (const auto window = handle_.load()) KillTimer(window, 1);
        close_menu(false);
        for (size_t index=0;index<hotkey_ids_.size();++index) if (hotkey_ids_[index]) {
            UnregisterHotKey(handle_.load(), hotkey_ids_[index]); GlobalDeleteAtom(hotkey_ids_[index]);
        }
        if (capture_process_) {
            TerminateProcess(capture_process_, 1); WaitForSingleObject(capture_process_, 2000);
            CloseHandle(capture_process_); capture_process_ = nullptr;
        }
        if (menu_display_) {
            obs_display_remove_draw_callback(menu_display_, draw_menu, this);
            obs_display_destroy(menu_display_); menu_display_ = nullptr;
        }
        if (menu_browser_) { obs_source_release(menu_browser_); menu_browser_ = nullptr; }
        if (menu_window_) { DestroyWindow(menu_window_); menu_window_ = nullptr; }
        show_hud_windows(false);
        if (hud_left_display_) {
            obs_display_remove_draw_callback(hud_left_display_, draw_hud_left, this);
            obs_display_destroy(hud_left_display_); hud_left_display_ = nullptr;
        }
        if (hud_right_display_) {
            obs_display_remove_draw_callback(hud_right_display_, draw_hud_right, this);
            obs_display_destroy(hud_right_display_); hud_right_display_ = nullptr;
        }
        if (hud_left_browser_) { obs_source_release(hud_left_browser_); hud_left_browser_ = nullptr; }
        if (hud_right_browser_) { obs_source_release(hud_right_browser_); hud_right_browser_ = nullptr; }
        if (hud_left_window_) { DestroyWindow(hud_left_window_); hud_left_window_ = nullptr; }
        if (hud_right_window_) { DestroyWindow(hud_right_window_); hud_right_window_ = nullptr; }
        if (sync_window_) { DestroyWindow(sync_window_); sync_window_=nullptr; }
        set_visible(false);
        // 先解绑GPU回调并销毁display，之后才能释放它访问的browser和本对象。
        if (display_) {
            obs_display_remove_draw_callback(display_, draw, this);
            obs_display_destroy(display_); display_ = nullptr;
        }
        if (browser_) { obs_source_release(browser_); browser_ = nullptr; }
        if (settings_source_) { obs_source_release(settings_source_); settings_source_ = nullptr; }
        if (const auto window = handle_.exchange(nullptr)) DestroyWindow(window);
        if (instance_) UnregisterClassW(kWindowClass, instance_);
    }

private:
    static void prepare_window(HWND window, BYTE opacity, bool exclude_from_capture = true) noexcept {
        const auto error = xen_obs::prepare_desktop_window(window, opacity, exclude_from_capture);
        if (error != ERROR_SUCCESS)
            blog(LOG_WARNING, "[xen-obs-overlay] 窗口截图属性设置失败 error=%lu", error);
    }

    static void prepare_colorkey_window(HWND window, COLORREF key, bool exclude_from_capture = true) noexcept {
        const auto error = xen_obs::prepare_colorkey_window(window, key, exclude_from_capture);
        if (error != ERROR_SUCCESS)
            blog(LOG_WARNING, "[xen-obs-overlay] HUD窗口截图属性设置失败 error=%lu", error);
    }

    bool recreate_reference_display(HWND window, uint32_t width, uint32_t height) noexcept {
        if (display_) {
            obs_display_remove_draw_callback(display_, draw, this);
            obs_display_destroy(display_);
            display_ = nullptr;
        }
        if (!window) return false;
        gs_init_data graphics{};
        graphics.window.hwnd = window;
        graphics.cx = std::max<uint32_t>(1, width);
        graphics.cy = std::max<uint32_t>(1, height);
        graphics.format = GS_BGRA;
        graphics.zsformat = GS_ZS_NONE;
        graphics.num_backbuffers = 2;
        display_ = obs_display_create(&graphics, 0xFF181818);
        if (!display_) return false;
        obs_display_add_draw_callback(display_, draw, this);
        obs_display_set_enabled(display_, false);
        return true;
    }

    bool recreate_menu_display(HWND window, uint32_t width, uint32_t height) noexcept {
        if (menu_display_) {
            obs_display_remove_draw_callback(menu_display_, draw_menu, this);
            obs_display_destroy(menu_display_);
            menu_display_ = nullptr;
        }
        if (!window) return false;
        gs_init_data graphics{};
        graphics.window.hwnd = window;
        graphics.cx = std::max<uint32_t>(1, width);
        graphics.cy = std::max<uint32_t>(1, height);
        graphics.format = GS_BGRA;
        graphics.zsformat = GS_ZS_NONE;
        graphics.num_backbuffers = 2;
        menu_display_ = obs_display_create(&graphics, 0xFF181818);
        if (!menu_display_) return false;
        obs_display_add_draw_callback(menu_display_, draw_menu, this);
        obs_display_set_enabled(menu_display_, false);
        return true;
    }

    void apply_capture_visibility(bool capture_visible) noexcept {
        if (applied_capture_visible_.has_value() && *applied_capture_visible_ == capture_visible) return;
        if (menu_visible_) close_menu(false);
        if (visible_) set_visible(false);
        // 切换 WDA_EXCLUDEFROMCAPTURE / WDA_NONE 前先释放活跃 DXGI SwapChain，避免 DWM 合成状态错乱。
        if (display_) {
            obs_display_remove_draw_callback(display_, draw, this);
            obs_display_destroy(display_);
            display_ = nullptr;
        }
        if (menu_display_) {
            obs_display_remove_draw_callback(menu_display_, draw_menu, this);
            obs_display_destroy(menu_display_);
            menu_display_ = nullptr;
        }
        const bool exclude = !capture_visible;
        if (const auto reference = handle_.load()) {
            prepare_window(reference, 230, exclude);
            if (!recreate_reference_display(reference, card_width_, card_height_))
                blog(LOG_WARNING, "[xen-obs-overlay] 切换捕获属性后参考卡GPU显示重建失败");
            verify_capture_exclusion(reference, capture_visible);
        }
        if (menu_window_) {
            prepare_window(menu_window_, 235, exclude);
            if (!recreate_menu_display(menu_window_, kMenuWidth, kMenuHeight))
                blog(LOG_WARNING, "[xen-obs-overlay] 切换捕获属性后菜单GPU显示重建失败");
            verify_menu_capture_exclusion(menu_window_, capture_visible);
        }
        if (hud_left_window_) prepare_colorkey_window(hud_left_window_, RGB(0, 0, 0), exclude);
        if (hud_right_window_) prepare_colorkey_window(hud_right_window_, RGB(0, 0, 0), exclude);
        applied_capture_visible_ = capture_visible;
    }

    static void verify_capture_exclusion(HWND window, bool capture_visible = false) noexcept {
        DWORD affinity = WDA_NONE;
        if (!GetWindowDisplayAffinity(window, &affinity)) {
            blog(LOG_WARNING, "[xen-obs-overlay] 实际显示窗口截图属性回读失败");
            return;
        }
        if (capture_visible) {
            if (affinity == WDA_NONE)
                blog(LOG_INFO, "[xen-obs-overlay] 实际显示窗口允许截图（调试）已回读：0x0");
            else
                blog(LOG_WARNING, "[xen-obs-overlay] 实际显示窗口允许截图未生效 value=0x%lx", affinity);
        } else if (affinity == WDA_EXCLUDEFROMCAPTURE) {
            blog(LOG_INFO, "[xen-obs-overlay] 实际显示窗口截图排除已回读：0x11");
        } else {
            blog(LOG_WARNING, "[xen-obs-overlay] 实际显示窗口截图排除未生效 value=0x%lx", affinity);
        }
    }

    static void verify_menu_capture_exclusion(HWND window, bool capture_visible) noexcept {
        DWORD affinity = WDA_NONE;
        if (!GetWindowDisplayAffinity(window, &affinity)) {
            blog(LOG_WARNING, "[xen-obs-overlay] 菜单窗口截图属性回读失败");
            return;
        }
        if (capture_visible) {
            if (affinity == WDA_NONE)
                blog(LOG_INFO, "[xen-obs-overlay] 菜单窗口允许截图（调试）已回读：0x0");
            else
                blog(LOG_WARNING, "[xen-obs-overlay] 菜单窗口允许截图未生效 value=0x%lx", affinity);
        } else if (affinity == WDA_EXCLUDEFROMCAPTURE) {
            blog(LOG_INFO, "[xen-obs-overlay] 菜单窗口截图排除已回读：0x11");
        } else {
            blog(LOG_WARNING, "[xen-obs-overlay] 菜单窗口截图排除未生效 value=0x%lx", affinity);
        }
    }

    static bool game_window(HWND window) noexcept {
        DWORD pid = 0; GetWindowThreadProcessId(window, &pid);
        const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) return false;
        wchar_t path[32768]; DWORD length = static_cast<DWORD>(std::size(path));
        const bool queried = QueryFullProcessImageNameW(process, 0, path, &length) != FALSE;
        CloseHandle(process);
        if (!queried) return false;
        const auto file = std::filesystem::path(std::wstring(path, length)).filename().wstring();
        return _wcsicmp(file.c_str(), L"cs2.exe") == 0;
    }

    static bool send_virtual_key(WORD key) noexcept {
        INPUT inputs[2]{};
        for (auto& input : inputs) { input.type = INPUT_KEYBOARD; input.ki.wVk = key; }
        inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        return SendInput(2,inputs,sizeof(INPUT)) == 2;
    }

    static bool type_ascii_text(const std::string& text,int delay_ms) noexcept {
        for (const unsigned char value : text) {
            INPUT inputs[2]{};
            for (auto& input : inputs) {
                input.type = INPUT_KEYBOARD;
                input.ki.wScan = static_cast<WORD>(value);
                input.ki.dwFlags = KEYEVENTF_UNICODE;
            }
            inputs[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            if (SendInput(2,inputs,sizeof(INPUT)) != 2) return false;
            if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        return true;
    }

    void update_hotkeys(bool enabled) noexcept {
        const auto foreground = GetForegroundWindow();
        if (foreground != checked_foreground_) {
            checked_foreground_ = foreground;
            foreground_is_game_ = game_window(foreground);
        }
        const bool wanted = enabled && (foreground_is_game_ || foreground == menu_window_);
        for (size_t index=0;index<hotkey_ids_.size();++index) {
            const auto& binding = xen_obs::kHotkeys[index];
            const bool sync = binding.capture_role && std::string_view(binding.capture_role)=="sync";
            const bool binding_wanted = wanted && (!sync || sync_available_.load());
            if (binding_wanted == hotkeys_registered_[index] || !hotkey_ids_[index]) continue;
            if (binding_wanted) {
                const auto& binding = xen_obs::kHotkeys[index];
                hotkeys_registered_[index] = RegisterHotKey(handle_.load(), hotkey_ids_[index], binding.modifiers, binding.virtual_key) != FALSE;
                if (!hotkeys_registered_[index] && !hotkey_error_logged_[index]) {
                    blog(LOG_WARNING, "[xen-obs-overlay] 热键注册失败 vk=%u modifiers=0x%x error=%lu", binding.virtual_key, binding.modifiers, GetLastError());
                    hotkey_error_logged_[index] = true;
                }
            } else { UnregisterHotKey(handle_.load(), hotkey_ids_[index]); hotkeys_registered_[index] = false; }
        }
    }

    void toggle_menu() noexcept {
        if (menu_visible_) { close_menu(); return; }
        if (capture_process_ || pending_capture_ || !menu_browser_) return;
        try {
            Configuration config; Json selection;
            { std::lock_guard lock(mutex_); config = configuration_; if (publication_) selection = publication_->selection; }
            if (!config.enabled) return;
            const auto target = endpoint(config.url);
            return_window_ = GetForegroundWindow();
            menu_selection_.open(selection);
            menu_configuration_ = config.revision;
            MONITORINFO info{}; info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(MonitorFromWindow(return_window_, MONITOR_DEFAULTTOPRIMARY), &info))
                throw std::runtime_error("菜单显示器尺寸不可用");
            const auto screen_width = info.rcMonitor.right - info.rcMonitor.left;
            const auto screen_height = info.rcMonitor.bottom - info.rcMonitor.top;
            const auto available_width = std::max(1L,screen_width-32);
            const auto available_height = std::max(1L,screen_height-32);
            const long avoid_left = info.rcMonitor.left + std::max(0L,static_cast<long>(config.radar_roi_x)) +
                std::max(64L,static_cast<long>(config.radar_roi_width)) + 24;
            const long radar_available = info.rcMonitor.right - 16 - avoid_left;
            long width = std::min(std::clamp(screen_width * 11 / 16,960L,static_cast<long>(kMenuWidth)),
                std::min(available_width,available_height * static_cast<long>(kMenuWidth) / static_cast<long>(kMenuHeight)));
            long left = info.rcMonitor.left + (screen_width - width) / 2;
            if (config.radar_enabled && radar_available >= 900) {
                width = std::min(width,radar_available);
                left = avoid_left;
            }
            const long height = std::min(available_height,std::max(1L,
                width * static_cast<long>(kMenuHeight) / static_cast<long>(kMenuWidth)));
            const long top = info.rcMonitor.top + std::max(16L,(screen_height - height) / 2);
            // 每次呼出刷新GSI与清单；旧选择只作基线，不能立即关闭刚打开的菜单。
            obs_data_t* settings = obs_source_get_settings(menu_browser_);
            // 页面只在首次加载/地址变化时导航；菜单反复开关不能重载页面，否则两点标定的
            // 未保存点1会丢失，切换阵营后无法继续记录点2。
            const auto url = target.base + "/obs-menu";
            if (!menu_page_loaded_ || menu_page_url_ != url) {
                obs_data_set_string(settings, "url", url.c_str());
                menu_page_loaded_ = true;
                menu_page_url_ = url;
            }
            // 以真实客户区像素排版，不能将固定小纹理拉伸到大窗口造成文字发虚。
            obs_data_set_int(settings, "width", width);
            obs_data_set_int(settings, "height", height);
            obs_source_update(menu_browser_, settings); obs_data_release(settings);
            apply_capture_visibility(config.menu_capture_visible);
            set_visible(false);
            if (!menu_display_ && !recreate_menu_display(menu_window_, static_cast<uint32_t>(width), static_cast<uint32_t>(height)))
                throw std::runtime_error("OBS菜单GPU显示不可用");
            obs_display_resize(menu_display_, width, height);
            obs_source_inc_showing(menu_browser_); obs_display_set_enabled(menu_display_, true);
            menu_visible_ = true;
            radar_menu_active_.store(true);
            SetWindowPos(menu_window_, HWND_TOPMOST, left, top, width, height, 0);
            xen_obs::round_desktop_window(menu_window_, width, height);
            ShowWindow(menu_window_, SW_SHOW);
            verify_menu_capture_exclusion(menu_window_, config.menu_capture_visible);
            blog(LOG_INFO, "[xen-obs-overlay] 菜单窗口与Browser均为%ldx%ld，原尺寸渲染", width, height);
            if (SetForegroundWindow(menu_window_)) {
                SetFocus(menu_window_); ClipCursor(nullptr);
                obs_source_send_focus(menu_browser_, true);
            } else blog(LOG_WARNING, "[xen-obs-overlay] 菜单已显示，但系统未授予前台焦点");
        } catch (const std::exception& error) { blog(LOG_WARNING, "[xen-obs-overlay] 菜单未打开：%s", error.what()); }
    }

    void close_menu(bool restore = true) noexcept {
        if (!menu_visible_) return;
        const bool owns_focus = GetForegroundWindow() == menu_window_;
        menu_visible_ = false;
        radar_menu_active_.store(false);
        if (GetCapture() == menu_window_) ReleaseCapture();
        obs_source_send_focus(menu_browser_, false);
        ShowWindow(menu_window_, SW_HIDE); obs_display_set_enabled(menu_display_, false);
        obs_source_dec_showing(menu_browser_); menu_selection_.reset();
        if (restore && owns_focus && IsWindow(return_window_)) SetForegroundWindow(return_window_);
    }

    LRESULT menu_message(HWND window, UINT message, WPARAM wp, LPARAM lp) noexcept {
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_MOUSEACTIVATE) return MA_ACTIVATE;
        if (message == WM_NCHITTEST) return HTCLIENT;
        if (message == WM_CLOSE || (message == WM_KEYDOWN && wp == VK_ESCAPE)) { close_menu(); return 0; }
        if (message == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE && menu_visible_) { close_menu(false); return 0; }
        if (!menu_browser_) return DefWindowProcW(window, message, wp, lp);
        if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
            obs_source_send_focus(menu_browser_, message == WM_SETFOCUS); return 0;
        }
        if (message == WM_KEYDOWN || message == WM_KEYUP) {
            // 菜单本身是原生窗口，浏览器源只通过 OBS 的 obs_source_send_key_click
            // 接收键盘；此前只转发鼠标，页面输入框因此无法键入。
            obs_key_event event{};
            event.native_vkey = static_cast<uint32_t>(wp);
            event.native_scancode = static_cast<uint32_t>((lp >> 16) & 0xff);
            event.modifiers = keyboard_modifiers();
            event.native_modifiers = event.modifiers;
            const char* empty = "";
            event.text = const_cast<char*>(empty);
            obs_source_send_key_click(menu_browser_, &event, message == WM_KEYUP);
            return 0;
        }
        if (message == WM_CHAR) {
            if (wp < 0x20) return 0;
            const auto text = utf16_to_utf8(static_cast<wchar_t>(wp));
            if (text.empty()) return 0;
            obs_key_event event{};
            event.native_vkey = 0;
            event.native_scancode = 0;
            event.modifiers = keyboard_modifiers();
            event.native_modifiers = event.modifiers;
            event.text = const_cast<char*>(text.c_str());
            obs_source_send_key_click(menu_browser_, &event, false);
            return 0;
        }
        if (message == WM_MOUSEMOVE || message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ||
            message == WM_MOUSEWHEEL || message == WM_MOUSELEAVE) {
            POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (message == WM_MOUSEWHEEL) ScreenToClient(window, &point);
            RECT client{}; GetClientRect(window, &client);
            obs_mouse_event event{};
            event.x = point.x * static_cast<int>(obs_source_get_width(menu_browser_)) / std::max(1L, client.right);
            event.y = point.y * static_cast<int>(obs_source_get_height(menu_browser_)) / std::max(1L, client.bottom);
            if (GetKeyState(VK_LBUTTON) & 0x8000) event.modifiers |= INTERACT_MOUSE_LEFT;
            if (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP) {
                if (message == WM_LBUTTONDOWN) SetCapture(window);
                obs_source_send_mouse_click(menu_browser_, &event, MOUSE_LEFT, message == WM_LBUTTONUP, 1);
                if (message == WM_LBUTTONUP && GetCapture() == window) ReleaseCapture();
            } else if (message == WM_MOUSEWHEEL) obs_source_send_mouse_wheel(menu_browser_, &event, 0, GET_WHEEL_DELTA_WPARAM(wp));
            else {
                obs_source_send_mouse_move(menu_browser_, &event, message == WM_MOUSELEAVE);
                if (message == WM_MOUSEMOVE) { TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0}; TrackMouseEvent(&tracking); }
            }
            return 0;
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    static void draw_menu(void* data, uint32_t cx, uint32_t cy) {
        const auto* self = static_cast<Manager*>(data);
        if (!self->menu_browser_) return;
        gs_viewport_push(); gs_projection_push(); gs_matrix_push();
        gs_set_viewport(0, 0, cx, cy);
        gs_ortho(0, static_cast<float>(obs_source_get_width(self->menu_browser_)),
            0, static_cast<float>(obs_source_get_height(self->menu_browser_)), -100, 100);
        gs_matrix_identity();
        obs_source_video_render(self->menu_browser_);
        gs_matrix_pop(); gs_projection_pop(); gs_viewport_pop();
    }

    void notice(std::string message) {
        blog(LOG_INFO, "[xen-obs-overlay] %s", message.c_str());
        notice_ = {{"title", "道具截图"}, {"message",std::move(message)}, {"notification",true}};
        notice_until_ = Clock::now() + std::chrono::seconds(6);
    }

    void request_capture(const char* role) noexcept {
        if (capture_process_ || pending_capture_) return;
        if (sync_window_) ShowWindow(sync_window_,SW_HIDE);
        capture_role_ = role;
        if (menu_visible_) close_menu();
        pending_capture_ = GetForegroundWindow();
        set_visible(false); notice_until_ = {};
        // 全屏采集前让桌面合成移除插件窗口，不把提示卡写进原图。
        capture_after_ = Clock::now() + std::chrono::milliseconds(150);
    }

    // 仅训练模式：合成键盘打开控制台、输入setpos/setang、关闭控制台，必要时触发采集。
    // 不产生鼠标输出，不读取游戏内存；任何焦点/SendInput失败只记录并停止。
    void execute_teleport(const Configuration& config,const Json& request,
                          HINTERNET session,HINTERNET connection) noexcept {
        try {
            if (!config.teleport_enabled) {
                blog(LOG_INFO,"[xen-obs-overlay] 收到传送请求，但训练模式一键传送未启用");
                return;
            }
            const auto command = string_field(request,"command");
            const auto warmup = string_field(request,"warmup");
            const auto plan_id = string_field(request,"plan_id");
            const auto request_id = request.value("id",static_cast<std::uint64_t>(0));
            if (command.empty() || plan_id.empty()) return;
            if (capture_process_ || pending_capture_) {
                blog(LOG_WARNING,"[xen-obs-overlay] 传送请求被跳过：已有采集任务");
                return;
            }
            if (menu_visible_) close_menu();
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::max(200,config.console_delay_ms)));
            if (!game_window(GetForegroundWindow())) {
                blog(LOG_WARNING,"[xen-obs-overlay] 传送请求被跳过：游戏不在前台");
                return;
            }
            const WORD console_key = static_cast<WORD>(config.console_virtual_key > 0
                ? config.console_virtual_key : 0xC0);
            const auto send_command = [&](const std::string& text) {
                bool sent = send_virtual_key(console_key);
                std::this_thread::sleep_for(std::chrono::milliseconds(config.console_delay_ms));
                sent = sent && type_ascii_text(text,std::max(2,config.type_delay_ms));
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                sent = sent && send_virtual_key(VK_RETURN);
                std::this_thread::sleep_for(std::chrono::milliseconds(180));
                sent = sent && send_virtual_key(console_key);
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                return sent;
            };
            bool sent = true;
            if (!warmup.empty()) {
                sent = send_command(warmup);
                // 热身后会重新出生并进入下一回合；必须等回合真正 live 后再发
                // setpos，否则热身重生会覆盖刚发出的传送点。
                if (sent) {
                    const auto deadline = Clock::now() + std::chrono::seconds(30);
                    bool live = false;
                    while (Clock::now() < deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                        try {
                            const auto context = get_json(session, connection, "/context.json");
                            if (context.status == 200 && context.document.is_object() &&
                                context.document.value("round_phase",std::string{}) == "live") {
                                live = true;
                                break;
                            }
                        } catch (...) {}
                    }
                    if (!live)
                        blog(LOG_WARNING,"[xen-obs-overlay] 热身在30秒内未进入live，仍发送传送指令 plan=%s",
                            plan_id.c_str());
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                }
            }
            if (sent) sent = send_command(command);
            // 已执行或已失败都回执，避免5秒内重复注入。
            const Json ack{{"id",request_id}};
            try { request_json(session,connection,"/teleport/ack.json",&ack); } catch (...) {}
            if (!sent) {
                blog(LOG_WARNING,"[xen-obs-overlay] 传送键盘注入失败 plan=%s",plan_id.c_str());
                return;
            }
            blog(LOG_INFO,"[xen-obs-overlay] 已发送传送指令 plan=%s",plan_id.c_str());
            // 记录采集时的雷达快照；失败不影响采集。
            try {
                const Json note{{"plan_id",plan_id}};
                request_json(session,connection,"/radar/capture-note.json",&note);
            } catch (...) {}
            if (request.value("capture",true)) request_capture("aim");
        } catch (const std::exception& error) {
            blog(LOG_WARNING,"[xen-obs-overlay] 传送异常：%s",error.what());
        }
    }

    static std::wstring quote_argument(const std::wstring& value) {
        std::wstring result = L"\""; size_t slashes = 0;
        for (const auto c : value) {
            if (c == L'\\') { ++slashes; continue; }
            result.append(c == L'\"' ? slashes*2+1 : slashes, L'\\'); slashes = 0; result.push_back(c);
        }
        result.append(slashes*2, L'\\'); result.push_back(L'\"'); return result;
    }

    void start_capture(const Configuration& config) {
        const auto foreground = pending_capture_; pending_capture_ = nullptr;
        try {
            const auto target = endpoint(config.url);
            if (config.capture_python.empty() || config.capture_root.empty() || config.capture_destination.empty())
                throw std::runtime_error("采集路径尚未配置，请在OBS道具设置中填写");
            const auto root = std::filesystem::path(wide(config.capture_root));
            const auto jobs = root / L"capture-jobs"; std::filesystem::create_directories(jobs);
            capture_status_ = jobs / (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L".json");
            char* script_path = obs_module_file("capture/worker.py");
            if (!script_path) throw std::runtime_error("采集内部作业未安装");
            const std::string script_text = script_path; bfree(script_path);
            const auto script = std::filesystem::canonical(std::filesystem::path(wide(script_text)));
            DWORD process = 0; GetWindowThreadProcessId(foreground, &process);
            const auto executable = wide(config.capture_python);
            std::wstring arguments = quote_argument(executable) + L" -X utf8 -B " + quote_argument(script.wstring());
            const auto add = [&](const wchar_t* name, const std::wstring& value) { arguments += L" "; arguments += name; arguments += L" "; arguments += quote_argument(value); };
            add(L"--host", target.host); add(L"--web-port", std::to_wstring(target.port));
            add(L"--root", root.wstring()); add(L"--destination", wide(config.capture_destination));
            add(L"--window", std::to_wstring(reinterpret_cast<std::uintptr_t>(foreground)));
            add(L"--process", std::to_wstring(process)); add(L"--job-status", capture_status_.wstring());
            add(L"--role", wide(capture_role_));
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION launched{};
            if (!CreateProcessW(executable.c_str(), arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                nullptr, script.parent_path().c_str(), &startup, &launched))
                throw std::runtime_error("无法启动采集内部作业，请核对Python路径");
            CloseHandle(launched.hThread); capture_process_ = launched.hProcess;
            capture_job_.start(GetTickCount64());
            blog(LOG_INFO, "[xen-obs-overlay] %s采集作业已开始", capture_role_ == "standing" ? "PgUp站位图" : "PgDn瞄点图");
        } catch (const std::exception& error) { notice(error.what()); }
    }

    void poll_capture() {
        if (!capture_process_) return;
        Json status;
        try {
            if (std::filesystem::file_size(capture_status_) < 16384) {
                std::ifstream input(capture_status_); status = Json::parse(input, nullptr, false);
            }
        } catch (...) {}
        DWORD code = STILL_ACTIVE; GetExitCodeProcess(capture_process_, &code);
        if (!capture_job_.running()) {
            if (code != STILL_ACTIVE) { CloseHandle(capture_process_); capture_process_ = nullptr; }
            return;
        }
        const auto message = capture_job_.poll(GetTickCount64(), code == STILL_ACTIVE ? std::nullopt : std::optional<int>(code), status);
        if (!message) return;
        if (code == STILL_ACTIVE) {
            TerminateProcess(capture_process_, 1);
            if (WaitForSingleObject(capture_process_, 2000) != WAIT_OBJECT_0) {
                blog(LOG_WARNING, "[xen-obs-overlay] 采集作业停止未确认");
                notice(*message + "；作业停止尚未确认，原资源保留");
                return; // 继续持有句柄，实际退出前不能并行写下一份资源。
            }
        }
        CloseHandle(capture_process_); capture_process_ = nullptr;
        notice(*message);
    }

    void fail_sync(const std::string& reason, const std::string& marker_id = {}) noexcept {
        try {
            {
                std::lock_guard lock(mutex_);
                if (!marker_id.empty() && marker_id!=sync_current_id_) return;
                sync_failure_=reason; sync_job_.reset(); sync_show_.reset(); sync_show_permit_.reset();
                sync_current_id_.clear(); sync_inflight_.store(false);
            }
            blog(LOG_WARNING,"[xen-obs-sync] 同步标记未确认：%s",reason.c_str());
            if (const auto window=handle_.load()) PostMessageW(window,kSyncFailure,0,0);
        } catch (...) {}
    }

    void expire_sync_show() noexcept {
        try {
            std::string expired;
            {
                std::lock_guard lock(mutex_);
                if (sync_show_permit_ && xen_obs::sync_show_expired(*sync_show_permit_,steady_ns()))
                    expired=sync_show_permit_->marker_id;
            }
            if (!expired.empty()) fail_sync(expired+"：同步显示请求超过两秒，已取消，不自动重放",expired);
        } catch (...) {}
    }

    void request_sync_marker() noexcept {
        if (capture_process_ || pending_capture_ || menu_visible_ || !sync_available_.load() ||
            (sync_window_ && IsWindowVisible(sync_window_)) || sync_inflight_.exchange(true)) return;
        try {
            std::lock_guard lock(mutex_);
            if (!configuration_.enabled) { sync_inflight_.store(false); return; }
            SyncJob job; job.marker_id="SYNC-"+sync_source_session_+"-"+std::to_string(++sync_sequence_);
            job.configuration=configuration_.revision;
            job.issued_at_ns=steady_ns();
            sync_current_id_=job.marker_id;
            sync_show_permit_=xen_obs::SyncShowPermit{job.marker_id,job.configuration,job.issued_at_ns};
            sync_job_=std::move(job);
            condition_.notify_all();
        } catch (...) { fail_sync("同步请求创建失败"); }
    }

    void show_sync_marker() noexcept {
        std::string marker_id;
        try {
            SyncJob job;
            {
                std::lock_guard lock(mutex_);
                if (!sync_show_) return;
                job=std::move(*sync_show_); sync_show_.reset();
                marker_id=job.marker_id;
                if (!configuration_.enabled || configuration_.revision!=job.configuration)
                    throw std::runtime_error("标记显示前插件设置已改变");
                if (!sync_show_permit_ || !xen_obs::sync_show_current(*sync_show_permit_,job.marker_id,
                        configuration_.revision,steady_ns()))
                    throw std::runtime_error("同步显示请求已过期或被新编号替代");
            }
            const auto foreground=GetForegroundWindow();
            if (!sync_window_ || !game_window(foreground) || capture_process_ || pending_capture_ || menu_visible_)
                throw std::runtime_error("请在游戏前台且没有采集作业时同步");
            MONITORINFO info{}; info.cbSize=sizeof(info);
            if (!GetMonitorInfoW(MonitorFromWindow(foreground,MONITOR_DEFAULTTOPRIMARY),&info))
                throw std::runtime_error("同步标记显示器不可用");
            const auto& screen=info.rcMonitor;
            RECT marker{screen.left+12,screen.top+12,screen.left+572,screen.top+76};
            const LONG center_x=(screen.left+screen.right)/2, center_y=(screen.top+screen.bottom)/2;
            RECT roi{center_x-160,center_y-160,center_x+160,center_y+160}, overlap{};
            if (marker.right>screen.right || marker.bottom>screen.bottom || IntersectRect(&overlap,&marker,&roi))
                throw std::runtime_error("显示器不足以在中央ROI外显示同步标记");
            active_sync_=std::move(job);
            sync_text_=wide(active_sync_.marker_id);
            sync_paint_pending_=true;
            sync_until_=Clock::now()+std::chrono::seconds(2);
            SetWindowPos(sync_window_,HWND_TOPMOST,marker.left,marker.top,560,64,SWP_NOACTIVATE);
            ShowWindow(sync_window_,SW_SHOWNOACTIVATE);
            if (!RedrawWindow(sync_window_,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW))
                throw std::runtime_error("同步标记绘制请求失败");
        } catch (const std::exception& error) {
            sync_paint_pending_=false;
            if (sync_window_) ShowWindow(sync_window_,SW_HIDE);
            fail_sync(error.what(),marker_id);
        } catch (...) { fail_sync("同步标记显示失败",marker_id); }
    }

    LRESULT sync_message(HWND window, UINT message, WPARAM wp, LPARAM lp) noexcept {
        if (message==WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message==WM_NCHITTEST) return HTTRANSPARENT;
        if (message==WM_ERASEBKGND) return 1;
        if (message==WM_CLOSE) { ShowWindow(window,SW_HIDE); return 0; }
        if (message==WM_PAINT) {
            // 这是源机GDI绘制调用区间；窗口合成和录像首个可见帧仍须由成片确认。
            const auto began=steady_ns(), utc=system_ns();
            PAINTSTRUCT paint{}; const auto dc=BeginPaint(window,&paint);
            RECT client{}; GetClientRect(window,&client);
            const bool drawn=dc && xen_obs::paint_sync_window(dc,client,sync_text_.c_str());
            const bool ended=EndPaint(window,&paint)!=FALSE;
            const auto completed=steady_ns();
            if (sync_paint_pending_) {
                sync_paint_pending_=false;
                if (!drawn || !ended) { fail_sync("同步标记绘制未完成",active_sync_.marker_id); return 0; }
                try {
                    active_sync_.painted=true;
                    active_sync_.packet=xen_obs::sync_paint_packet(active_sync_.marker_id,sync_source_session_,began,completed,utc);
                    {
                        std::lock_guard lock(mutex_);
                        if (!sync_show_permit_ || !xen_obs::sync_show_current(*sync_show_permit_,active_sync_.marker_id,
                                configuration_.revision,completed))
                            throw std::runtime_error("同步绘制完成时显示请求已过期");
                        sync_job_=active_sync_; sync_show_permit_.reset();
                    }
                    condition_.notify_all();
                    blog(LOG_INFO,"[xen-obs-sync] 绘制完成 id=%s source_begin=%lld source_end=%lld utc=%lld；非视频PTS",
                        active_sync_.marker_id.c_str(),static_cast<long long>(began),
                        static_cast<long long>(completed),static_cast<long long>(utc));
                } catch (...) { fail_sync("同步标记证据创建失败或已过期",active_sync_.marker_id); }
            }
            return 0;
        }
        return DefWindowProcW(window,message,wp,lp);
    }

    void process_sync(const Configuration& config) noexcept {
        std::optional<SyncJob> job;
        { std::lock_guard lock(mutex_); job=std::move(sync_job_); sync_job_.reset(); }
        if (!job) return;
        const auto marker_id=job->marker_id;
        try {
            if (!config.enabled || config.revision!=job->configuration)
                throw std::runtime_error("同步期间插件设置已改变");
            const auto target=endpoint(config.url);
            InternetHandle session(WinHttpOpen(L"XenObsVideoSync/1",WINHTTP_ACCESS_TYPE_NO_PROXY,
                WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0));
            if (!session.value) throw std::runtime_error("同步HTTP初始化失败");
            WinHttpSetTimeouts(session.value,250,250,250,250);
            InternetHandle connection(WinHttpConnect(session.value,target.host.c_str(),target.port,0));
            if (!connection.value) throw std::runtime_error("同步HTTP连接失败");
            if (!job->painted) {
                const auto status=get_json(session.value,connection.value,"/sync-status.json");
                if (status.status!=200 || !xen_obs::sync_status_available(status.document)) {
                    const auto reason=string_field(status.document,"reason");
                    throw std::runtime_error(reason.empty() ? "辅机未开启详细运行记录、Runtime未就绪或F7已被占用" : reason);
                }
                {
                    std::lock_guard lock(mutex_);
                    if (!sync_show_permit_ || !xen_obs::sync_show_current(*sync_show_permit_,marker_id,
                            config.revision,steady_ns()))
                        throw std::runtime_error("同步预检查完成时显示请求已过期");
                    sync_show_=std::move(job);
                }
                if (!PostMessageW(handle_.load(),kShowSyncMarker,0,0))
                    throw std::runtime_error("同步显示请求未送达");
                return;
            }
            job->packet["source_send_steady_ns"]=std::to_string(steady_ns());
            job->packet["source_send_system_unix_ns"]=std::to_string(system_ns());
            blog(LOG_INFO,"[xen-obs-sync] 发送绘制证据 id=%s source_send=%s utc=%s",
                job->marker_id.c_str(),job->packet.at("source_send_steady_ns").get_ref<const std::string&>().c_str(),
                job->packet.at("source_send_system_unix_ns").get_ref<const std::string&>().c_str());
            std::int64_t received=0;
            const auto reply=request_json(session.value,connection.value,"/sync-marker.json",&job->packet,&received);
            if (reply.status<200 || reply.status>=300 || !xen_obs::sync_reply_accepted(reply.document,job->marker_id)) {
                const auto reason=string_field(reply.document,"reason");
                throw std::runtime_error(reason.empty() ? "辅机拒绝同步标记或未返回匹配的排队回执" : reason);
            }
            const auto receipt=xen_obs::sync_receipt_packet(job->packet,reply.document,received);
            // 原始四时戳独立保存，辅助机后续校准不依赖本机与辅机UTC已经一致。
            blog(LOG_INFO,"[xen-obs-sync] 四时戳 id=%s source_send=%s aux_received=%s aux_replied=%s source_received=%lld",
                job->marker_id.c_str(),job->packet.at("source_send_steady_ns").get_ref<const std::string&>().c_str(),
                reply.document.at("aux_received_steady_ns").get_ref<const std::string&>().c_str(),
                reply.document.at("aux_replied_steady_ns").get_ref<const std::string&>().c_str(),static_cast<long long>(received));
            const auto final=request_json(session.value,connection.value,"/sync-marker.json",&receipt);
            if (final.status<200 || final.status>=300 || !xen_obs::sync_reply_accepted(final.document,job->marker_id))
                throw std::runtime_error("同步绘制已排队，但四时戳补充回执未确认");
            {
                std::lock_guard lock(mutex_);
                if (sync_current_id_==marker_id) { sync_current_id_.clear(); sync_inflight_.store(false); }
            }
            blog(LOG_INFO,"[xen-obs-sync] 同步证据已排队 id=%s；落盘以辅机归档为准",job->marker_id.c_str());
        } catch (const std::exception& error) { fail_sync(marker_id+"："+error.what(),marker_id); }
        catch (...) { fail_sync(marker_id+"：同步传输失败",marker_id); }
    }

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        Manager* self = reinterpret_cast<Manager*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Manager*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && window == self->menu_window_) return self->menu_message(window, message, wp, lp);
        if (self && window == self->sync_window_) return self->sync_message(window,message,wp,lp);
        if (self && (window == self->hud_left_window_ || window == self->hud_right_window_))
            return self->hud_message(window,message,wp,lp);
        if (self && message == kShowSyncMarker) { self->show_sync_marker(); return 0; }
        if (self && message == kSyncFailure) {
            std::string reason;
            { std::lock_guard lock(self->mutex_); reason=self->sync_failure_; }
            self->notice("录像同步失败："+reason); return 0;
        }
        if (self && message == WM_HOTKEY) {
            for (size_t index=0;index<self->hotkey_ids_.size();++index) {
                if (wp != self->hotkey_ids_[index]) continue;
                const auto role = xen_obs::kHotkeys[index].capture_role;
                if (role && std::string_view(role)=="sync") self->request_sync_marker();
                else if (role) self->request_capture(role); else self->toggle_menu();
                break;
            }
            return 0;
        }
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        if (message == WM_ERASEBKGND) return 1;
        if (self && message == WM_TIMER && wp == 2) {
            self->update_auto_walk(self->loaded_configuration());
            return 0;
        }
        if (self && (message == WM_TIMER || message == kApplySettings)) { self->tick(); return 0; }
        if (message == WM_CLOSE) { ShowWindow(window, SW_HIDE); return 0; }
        return DefWindowProcW(window, message, wp, lp);
    }

    static void draw(void* data, uint32_t cx, uint32_t cy) {
        auto* self = static_cast<Manager*>(data);
        if (!self->browser_) return;
        gs_viewport_push(); gs_projection_push(); gs_matrix_push();
        gs_set_viewport(0, 0, cx, cy);
        gs_ortho(0.0f, static_cast<float>(obs_source_get_width(self->browser_)), 0.0f,
                 static_cast<float>(obs_source_get_height(self->browser_)), -100.0f, 100.0f);
        gs_matrix_identity();
        obs_source_video_render(self->browser_);
        gs_matrix_pop(); gs_projection_pop(); gs_viewport_pop();
    }

    static RECT primary_monitor_rect() noexcept {
        RECT desktop{};
        const HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info{}; info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) desktop = info.rcMonitor;
        else { desktop.right = GetSystemMetrics(SM_CXSCREEN); desktop.bottom = GetSystemMetrics(SM_CYSCREEN); }
        return desktop;
    }

    // 右上角参考卡仅显示放大后的瞄点图（不再显示站位图），按当前主显示器分辨率自适应放大，
    // 同时严格位于中央 320×320 ROI 右侧之外；含后续打法时在瞄点图下方预留紧凑文本区。
    static std::pair<uint32_t, uint32_t> reference_card_size(bool has_tactics = false,
                                                             bool has_recommended = false) noexcept {
        const RECT desktop = primary_monitor_rect();
        const long sw = std::max(640L, desktop.right - desktop.left);
        const long sh = std::max(480L, desktop.bottom - desktop.top);
        const long tactics_extra = has_tactics ? 84L : 0L;
        const long recommended_extra = has_recommended ? 28L : 0L;
        // 中央 ROI 右界为 sw/2 + 160；预留 16px 右边距 + 至少 24px 与 ROI 隔离缝。
        const long right_strip = std::max(344L, (sw - kCenterRoiSide) / 2 - 40);
        // 卡片总宽 = 瞄点图宽 + 24px 内边距；上限 760（瞄点图约 736×414，约 3 倍放大）。
        const long max_w_by_height = std::max(344L,
            (sh - 32 - 152 - tactics_extra - recommended_extra) * 16 / 9 + 24);
        const long card_w = std::clamp(std::min(right_strip, max_w_by_height), 344L, static_cast<long>(kDefaultCardWidth));
        const long aim_w = std::max(320L, card_w - 24);
        const long aim_h = aim_w * 9 / 16;
        // 卡片总高 = 顶栏(24) + 瞄点标题(22) + 瞄点图(aim_h) + 底部信息与内外间距(106) + 后续打法区(tactics_extra)
        const long card_h = std::min(sh - 32,
            24 + 22 + aim_h + 106 + tactics_extra + recommended_extra);
        return {static_cast<uint32_t>(card_w), static_cast<uint32_t>(std::max(300L, card_h))};
    }

    void set_visible(bool show) noexcept {
        const auto window = handle_.load();
        if (!window || !browser_) return;
        if (show == visible_) return;
        if (show) {
            obs_source_inc_showing(browser_);
            if (display_) obs_display_set_enabled(display_, true);
            const auto hud = hud_rects();
            SetWindowPos(window, HWND_TOPMOST, hud.x, hud.y + hud.h + 2,
                         card_width_, card_height_, SWP_NOACTIVATE);
            xen_obs::round_desktop_window(window, card_width_, card_height_);
            ShowWindow(window, SW_SHOWNOACTIVATE);
            verify_capture_exclusion(window, applied_capture_visible_.value_or(false));
        } else {
            ShowWindow(window, SW_HIDE);
            if (display_) obs_display_set_enabled(display_, false);
            if (visible_) obs_source_dec_showing(browser_);
        }
        visible_ = show;
    }

    static bool is_grenade_utility(const std::string& value) {
        return value == "smoke" || value == "flash" || value == "molotov" ||
            value == "he" || value == "decoy";
    }
    bool obs_mouse_permitted() const noexcept {
        if (stopping_.load() || !foreground_is_game_) return false;
        const SHORT blocked = GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) |
            GetAsyncKeyState(VK_UP) | GetAsyncKeyState(VK_DOWN) | GetAsyncKeyState(VK_LEFT) |
            GetAsyncKeyState(VK_RIGHT) | GetAsyncKeyState(VK_NUMPAD6) |
            GetAsyncKeyState(VK_OEM_6) | GetAsyncKeyState(VK_END) |
            GetAsyncKeyState('W') | GetAsyncKeyState('A') | GetAsyncKeyState('S') | GetAsyncKeyState('D');
        return (blocked & 0x8000) == 0;
    }
    bool smooth_obs_mouse_move_2d(int dx_counts, int dy_counts, double counts_per_degree) noexcept {
        if (dx_counts == 0 && dy_counts == 0) return true;
        const int sx = dx_counts >= 0 ? 1 : -1;
        const int sy = dy_counts >= 0 ? 1 : -1;
        const int ax = std::abs(dx_counts);
        const int ay = std::abs(dy_counts);
        const double cpd = (std::isfinite(counts_per_degree) && counts_per_degree > 1.0)
            ? counts_per_degree : (1.0 / (1.4 * 0.022));
        auto px = xen_obs::human_turn_profile(static_cast<double>(ax) / cpd, false);
        auto py = xen_obs::human_turn_profile(static_cast<double>(ay) / cpd, true);
        const double dur_x = ax > 0 ? px.duration_s : 0.0;
        const double dur_y = ay > 0 ? py.duration_s : 0.0;
        const double total_dur = std::max(dur_x, dur_y);
        if (ax > 0 && ay > 0) {
            // 双轴同步斜向平滑：同时起步，水平略早收口、垂直温和落位，避免 L 形机械折线。
            px.duration_s = std::max(dur_x, total_dur * 0.72);
            py.duration_s = total_dur;
        }
        const auto started = Clock::now();
        int sent_x = 0, sent_y = 0;
        while (sent_x < ax || sent_y < ay) {
            if (!obs_mouse_permitted()) return false;
            const double elapsed_s = std::chrono::duration<double>(Clock::now() - started).count();
            int step_x = 0, step_y = 0;
            if (sent_x < ax) {
                const double prog_x = xen_obs::human_turn_progress(elapsed_s, px);
                const int target_x = (elapsed_s >= px.duration_s) ? ax
                    : static_cast<int>(std::lround(static_cast<double>(ax) * prog_x));
                step_x = std::clamp(target_x - sent_x, 0, ax - sent_x);
            }
            if (sent_y < ay) {
                const double prog_y = xen_obs::human_turn_progress(elapsed_s, py);
                const int target_y = (elapsed_s >= py.duration_s) ? ay
                    : static_cast<int>(std::lround(static_cast<double>(ay) * prog_y));
                step_y = std::clamp(target_y - sent_y, 0, ay - sent_y);
            }
            if (step_x > 0 || step_y > 0) {
                INPUT input{};
                input.type = INPUT_MOUSE;
                input.mi.dwFlags = MOUSEEVENTF_MOVE;
                input.mi.dx = sx * step_x;
                input.mi.dy = sy * step_y;
                if (SendInput(1, &input, sizeof(input)) != 1) return false;
                sent_x += step_x;
                sent_y += step_y;
            }
            if (sent_x < ax || sent_y < ay) std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        return true;
    }
    void process_auto_align(const Configuration& config, HINTERNET session, HINTERNET connection) noexcept {
        std::optional<AlignJob> job;
        {
            std::lock_guard lock(mutex_);
            if (!pending_align_job_) return;
            job = std::move(pending_align_job_);
            pending_align_job_.reset();
        }
        if (!config.enabled || !job || job->plan_id.empty()) return;
        try {
            const Json body{{"plan_id", job->plan_id}};
            const auto reply = request_json(session, connection, "/align-grenade.json", &body);
            if (reply.status == 200 && reply.document.value("queued", false)) {
                blog(LOG_INFO, "[xen-obs-overlay] 道具到位已自动触发辅机视觉精对: %s", job->plan_id.c_str());
                return;
            }
            if (!job->has_angles || !obs_mouse_permitted()) return;
            // 辅机视觉精对暂不可用时，由 OBS 插件单次同步斜向平滑转向水平 yaw + 垂直预抬头。
            constexpr double kCountsPerDeg = 1.0 / (1.4 * 0.022);
            int dx_counts = 0, dy_counts = 0;
            {
                const auto pos = get_json(session, connection, "/radar/position.json");
                if (pos.status == 200 && pos.document.value("valid", false)) {
                    const double dyaw = std::remainder(job->target_yaw - pos.document.value("yaw_game", 0.0), 360.0);
                    if (std::abs(dyaw) > 1.2) dx_counts = static_cast<int>(std::lround(-dyaw * kCountsPerDeg));
                }
            }
            if (std::abs(job->target_pitch) >= 5.0) {
                const double clamped_pitch = std::clamp(job->target_pitch, -75.0, 75.0);
                dy_counts = static_cast<int>(std::lround(clamped_pitch * kCountsPerDeg));
            }
            if (!smooth_obs_mouse_move_2d(dx_counts, dy_counts, kCountsPerDeg)) return;
            // 仅当水平仍有 >1.5° 残差时做一次极轻水平微修，绝不重复触发垂直移动。
            std::this_thread::sleep_for(std::chrono::milliseconds(85));
            if (obs_mouse_permitted()) {
                const auto pos2 = get_json(session, connection, "/radar/position.json");
                if (pos2.status == 200 && pos2.document.value("valid", false)) {
                    const double dyaw2 = std::remainder(job->target_yaw - pos2.document.value("yaw_game", 0.0), 360.0);
                    if (std::abs(dyaw2) > 1.5) {
                        const int trim_x = static_cast<int>(std::lround(-dyaw2 * kCountsPerDeg));
                        (void)smooth_obs_mouse_move_2d(trim_x, 0, kCountsPerDeg);
                    }
                }
            }
            blog(LOG_INFO, "[xen-obs-overlay] 已由 OBS 同步斜向转向兜底: %s (yaw=%.1f pitch=%.1f)",
                 job->plan_id.c_str(), job->target_yaw, job->target_pitch);
        } catch (...) {}
    }
    void send_walk_keys(bool w, bool a, bool s, bool d, bool shift) noexcept {
        const bool desired[5] = {w, a, s, d, shift};
        const WORD keys[5] = {'W', 'A', 'S', 'D', VK_SHIFT};
        for (size_t index = 0; index < 5; ++index) {
            if (desired[index] == walk_keys_[index]) continue;
            INPUT input{};
            input.type = INPUT_KEYBOARD;
            input.ki.wVk = keys[index];
            input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(keys[index], MAPVK_VK_TO_VSC));
            input.ki.dwFlags = desired[index] ? 0 : KEYEVENTF_KEYUP;
            if (SendInput(1, &input, sizeof(input)) == 1) walk_keys_[index] = desired[index];
        }
    }
    void update_auto_walk(const Configuration& config) noexcept {
        Json hud = Json::object(), radar = Json::object();
        std::string held;
        std::uint64_t radar_seq = 0;
        Clock::time_point radar_rx_at{};
        {
            std::lock_guard lock(hud_mutex_);
            hud = auto_hud_;
            radar = radar_position_;
            held = held_utility_;
            radar_seq = radar_position_seq_;
            radar_rx_at = radar_position_received_at_;
        }
        const auto now = Clock::now();
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();
        const auto targetItem = hud.value("target_item",std::string{});
        const bool holdingTargetItem = !targetItem.empty() &&
            targetItem == xen_obs::grenade_utility_label(held);
        double autoWalkRange = xen_obs::auto_walk_max_distance();
        if (hud.contains("auto_walk_range") && hud["auto_walk_range"].is_number()) {
            autoWalkRange = std::clamp(hud["auto_walk_range"].get<double>(),8.0,
                xen_obs::auto_walk_max_distance());
        }
        const bool spawnTarget = hud.value("spawn",false);
        const bool manualBlock =
            ((GetAsyncKeyState(VK_UP) | GetAsyncKeyState(VK_DOWN) | GetAsyncKeyState(VK_LEFT) |
              GetAsyncKeyState(VK_RIGHT) | GetAsyncKeyState(VK_NUMPAD6) |
              GetAsyncKeyState(VK_OEM_6) |
              GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000) != 0;
        // 固定出生点不需要修正站位：在出生点范围内不自动走位，离开后再恢复。
        const bool inSpawnMargin = radar.value("valid",false) && radar.value("spawn_slot",0) > 0 &&
            radar.value("spawn_distance_units",1e9) <= radar.value("spawn_margin_units",0);
        const auto planId = hud.value("plan_id",std::string{});
        const auto targetKey = planId + "|" + hud.value("coordinate",std::string{});
        const bool newTarget = targetKey != walk_target_;
        if (newTarget) {
            walk_target_ = targetKey;
            auto_align_done_key_.clear();
        }

        double sx = 0, sy = 0, sz = 0;
        bool hasCoord = false;
        {
            const auto coordinate = hud.value("coordinate",std::string{});
            std::istringstream stream(coordinate);
            char comma{};
            hasCoord = static_cast<bool>(stream >> sx >> comma >> sy >> comma >> sz);
        }

        xen_obs::AutoWalkInput input;
        input.now_ms = now_ms;
        input.new_target = newTarget;
        input.eligible = config.enabled && foreground_is_game_ && hud_content_visible_ &&
            !assist_hold_ && !manualBlock && !inSpawnMargin &&
            is_grenade_utility(held) && holdingTargetItem && !spawnTarget &&
            hud.value("auto_selected",false) && hasCoord;
        input.radar_valid = radar.value("valid",false) && radar.value("refined",true);
        input.radar_seq = radar_seq;
        input.radar_x = radar.value("x",0.0);
        input.radar_y = radar.value("y",0.0);
        input.yaw_game_deg = radar.value("yaw_game",0.0);
        const double extra_age = (radar_rx_at != Clock::time_point{})
            ? std::chrono::duration<double, std::milli>(now - radar_rx_at).count()
            : 0.0;
        input.radar_age_ms = radar.value("age_ms",0.0) + std::max(0.0, extra_age);
        input.target_x = sx;
        input.target_y = sy;
        input.max_range_u = autoWalkRange;

        const auto out = walk_controller_.step(input);
        walk_settled_ = out.settled;
        grenade_walk_fast_mode_.store(out.fast_radar, std::memory_order_relaxed);
        send_walk_keys((out.wasd_mask & 1U) != 0, (out.wasd_mask & 2U) != 0,
                       (out.wasd_mask & 4U) != 0, (out.wasd_mask & 8U) != 0,
                       out.shift);

        // 全自动闭环（方案3）：走位停稳进 ≤5u 后立即自动触发水平粗转 + 预抬头 + aim.png 视觉精对；
        // 离开点位 >8u、切走道具或切换同站位新点位时自动重置触发锁。
        const double curDist = (hasCoord && input.radar_valid)
            ? std::hypot(sx - input.radar_x, sy - input.radar_y) : 1e9;
        if (!holdingTargetItem || curDist > 8.0) {
            auto_align_done_key_.clear();
        } else if (input.eligible && out.settled && curDist <= 5.0 &&
                   !planId.empty() && auto_align_done_key_ != targetKey) {
            auto_align_done_key_ = targetKey;
            AlignJob job;
            job.plan_id = planId;
            job.has_angles = hud.value("has_target_angles", false);
            job.target_yaw = hud.value("target_yaw", 0.0);
            job.target_pitch = hud.value("target_pitch", 0.0);
            {
                std::lock_guard lock(mutex_);
                pending_align_job_ = std::move(job);
            }
            condition_.notify_one();
        }
    }
    Configuration loaded_configuration() {
        std::lock_guard lock(mutex_);
        return configuration_;
    }
    void tick() noexcept {
        try {
            if (stopping_) return;
            Configuration config;
            std::shared_ptr<const Publication> current;
            { std::lock_guard lock(mutex_); config = configuration_; current = publication_; }
            if (menu_page_reload_.exchange(false) && menu_browser_ && !config.url.empty()) {
                const auto url = config.url + "/obs-menu";
                obs_data_t* settings = obs_source_get_settings(menu_browser_);
                // 同一 URL 直接 update 可能被浏览器源忽略；先清到 about:blank 再导航一次。
                obs_data_set_string(settings, "url", "about:blank");
                obs_source_update(menu_browser_, settings); obs_data_release(settings);
                menu_page_loaded_ = false; menu_page_url_.clear();
                menu_reload_target_ = url;
                menu_reload_pending_ = true;
                menu_reload_at_ = Clock::now() + std::chrono::milliseconds(150);
            }
            if (menu_reload_pending_ && Clock::now() >= menu_reload_at_ && menu_browser_ &&
                !menu_reload_target_.empty()) {
                obs_data_t* settings = obs_source_get_settings(menu_browser_);
                obs_data_set_string(settings, "url", menu_reload_target_.c_str());
                obs_source_update(menu_browser_, settings); obs_data_release(settings);
                menu_page_loaded_ = true; menu_page_url_ = menu_reload_target_;
                menu_reload_pending_ = false; menu_reload_target_.clear();
            }
            update_hotkeys(config.enabled);
            radar_game_active_.store(config.enabled && foreground_is_game_);
            update_hud_urls(config.url);
            apply_capture_visibility(config.menu_capture_visible);
            Json auto_hud, move_hud;
            std::string held_now;
            { std::lock_guard lock(hud_mutex_); auto_hud = auto_hud_; move_hud = movement_hud_; held_now = held_utility_; }
            std::string throw_time;
            if (current && current->hud_card_payload.is_object() &&
                current->hud_card_payload.contains("recommended_throw_time") &&
                current->hud_card_payload["recommended_throw_time"].is_string())
                throw_time = current->hud_card_payload["recommended_throw_time"].get<std::string>();
            if (throw_time.empty() && current && current->view.payload.contains("recommended_throw_time") &&
                current->view.payload["recommended_throw_time"].is_string())
                throw_time = current->view.payload["recommended_throw_time"].get<std::string>();
            if (throw_time.empty() && last_images_payload_.is_object() &&
                last_images_payload_.contains("recommended_throw_time") &&
                last_images_payload_["recommended_throw_time"].is_string())
                throw_time = last_images_payload_["recommended_throw_time"].get<std::string>();
            { std::lock_guard lock(hud_mutex_); hud_throw_time_ = throw_time; }
            Json display = auto_hud;
            const bool display_has_plan = display.value("matched",false) &&
                !display.value("plan",std::string{}).empty();
            std::string guidance_state;
            if (current && current->selection.contains("guidance") &&
                current->selection["guidance"].is_object())
                guidance_state = current->selection["guidance"].value("state",std::string{});
            const auto hud_plan_id = auto_hud.value("plan_id", std::string{});
            const auto sel_plan_id = current ? current->selection.value("actual_plan_id", std::string{}) : std::string{};
            const bool same_plan = !hud_plan_id.empty() && hud_plan_id == sel_plan_id;
            const bool aligning_now = guidance_state == "aligning";
            const bool guidance_active = aligning_now ||
                (same_plan && !guidance_state.empty() && guidance_state != "hidden");
            // 仅在正在对齐或同一方案仍匹配（固定号位确认或普通站位 ≤5u）的已对齐/失败态暂停自动走位，
            // 绝不让离开旧站位后的残留 aligned 状态锁死下一个点位的自动走位。
            assist_hold_ = aligning_now ||
                (same_plan && auto_hud.value("position_matched", false) &&
                 (guidance_state == "aligned" || guidance_state == "failed"));
            const auto mstate = move_hud.value("state",std::string{});
            const bool move_active = mstate == "walking" || mstate == "aligning_yaw" ||
                mstate == "running" || mstate == "stuck" || mstate == "completed" || mstate == "failed";
            const bool grenade_card_allowed = config.menu_capture_visible || guidance_active ||
                display.value("position_matched",false) || display.value("selected",false) ||
                display_has_plan;
            const auto hud_vis = xen_obs::resolve_hud_visibility(
                display_has_plan, grenade_card_allowed, guidance_active,
                is_grenade_utility(held_now), move_hud.value("matched",false), move_active);
            if (!hud_vis.show_grenade_card) last_images_payload_ = Json::object();
            {
                std::lock_guard lock(hud_mutex_);
                hud_display_ = display;
                hud_show_movement_ = hud_vis.show_movement_hud;
            }
            const bool content_visible = hud_vis.show_grenade_hud || hud_vis.show_movement_hud;
            hud_content_visible_ = hud_vis.show_grenade_hud;
            show_hud_windows(config.enabled && foreground_is_game_ && content_visible);
            if (hud_visible_) {
                if (hud_left_window_) InvalidateRect(hud_left_window_,nullptr,FALSE);
                if (hud_right_window_) InvalidateRect(hud_right_window_,nullptr,FALSE);
            }
            expire_sync_show();
            if (sync_window_ && IsWindowVisible(sync_window_) &&
                (Clock::now()>=sync_until_ || !config.enabled || !foreground_is_game_))
                ShowWindow(sync_window_,SW_HIDE);
            poll_capture();
            if (pending_capture_ && Clock::now() >= capture_after_) start_capture(config);
            if (menu_visible_) {
                if (!config.enabled || menu_configuration_ != config.revision) close_menu();
                // 点选方案只更新当前选择，不自动收起菜单；用户可继续点“一键传送并采集”
                // 或按右键/Esc 收起查看参考卡。
                else { set_visible(false); return; }
            }
            if (capture_process_ || pending_capture_) { set_visible(false); return; }
            if (Clock::now() < notice_until_) { show_payload(notice_, kNoticeWidth, kNoticeHeight); return; }
            if (!config.enabled || !current || current->configuration != config.revision ||
                Clock::now() - current->received > std::chrono::milliseconds(1200) ||
                !foreground_is_game_ ||
                (!hud_vis.show_grenade_card && !menu_visible_)) {
                set_visible(false); return;
            }
            Json payload = (display_has_plan && current->hud_card_payload.is_object() &&
                            !current->hud_card_payload.empty())
                ? current->hud_card_payload
                : current->view.payload;
            const bool imagesReady = payload.value("aim_ready",false) ||
                payload.value("standing_ready",false) ||
                payload.contains("aim_url") || payload.contains("standing_url");
            if (imagesReady) last_images_payload_ = payload;
            else if (last_images_payload_.is_object() && !last_images_payload_.empty())
                payload = last_images_payload_;
            const bool has_tactics = payload.contains("tactics") &&
                payload["tactics"].is_string() &&
                !payload["tactics"].get_ref<const std::string&>().empty();
            const bool has_recommended = payload.contains("recommended_throw_time") &&
                payload["recommended_throw_time"].is_string() &&
                !payload["recommended_throw_time"].get_ref<const std::string&>().empty();
            const bool images = payload.value("aim_ready",false) ||
                payload.value("standing_ready",false) ||
                payload.contains("aim_url") || payload.contains("standing_url");
            if (!images) { set_visible(false); return; }
            const auto currentPlan = !hud_plan_id.empty() ? hud_plan_id
                : current->selection.value("actual_plan_id",std::string{});
            const auto payloadPlan = payload.value("plan_id",std::string{});
            if (!currentPlan.empty() && !payloadPlan.empty() && currentPlan != payloadPlan) {
                set_visible(false); return;
            }
            uint32_t w = 0, h = 0;
            if (images) {
                const auto hud = hud_rects();
                w = static_cast<uint32_t>(std::max(360L, hud.w));
                h = w * 9 / 16 * 2 + 6;
            } else {
                const auto size = reference_card_size(has_tactics, has_recommended);
                w = size.first; h = size.second;
            }
            show_payload(payload, w, h);
        } catch (...) { set_visible(false); }
    }

    void show_payload(const Json& value, uint32_t width, uint32_t height) {
            const auto payload = value.dump();
            if (payload != last_payload_ || width != card_width_ || height != card_height_) {
                set_visible(false);
                card_width_ = width;
                card_height_ = height;
                obs_display_resize(display_, width, height);
                obs_data_t* settings = obs_source_get_settings(browser_);
                obs_data_set_int(settings, "width", width);
                obs_data_set_int(settings, "height", height);
                const bool images = value.contains("aim_url") || value.contains("standing_url") ||
                    value.contains("aim_ready") || value.contains("standing_ready");
                obs_data_set_string(settings, "url", (page_url_ + "?payload=" +
                    xen_obs::percent_encode(payload) + (images ? "&images=1" : "")).c_str());
                obs_source_update(browser_, settings); obs_data_release(settings);
                last_payload_ = payload;
            }
            set_visible(true);
    }

    void poll() noexcept {
        xen_obs::Model model;
        uint64_t last_configuration = 0;
        std::string cache_identity;
        Json reference = Json::object(), catalog = Json::array();
        Clock::time_point next_reference{};
        bool online = false;
        std::uint64_t last_teleport_id = 0;
        while (!stopping_) {
            Configuration config;
            { std::lock_guard lock(mutex_); config = configuration_; }
            expire_sync_show();
            process_sync(config);
            if (config.revision != last_configuration) {
                model.reset(); cache_identity.clear(); reference = Json::object(); catalog = Json::array();
                last_configuration = config.revision;
                radar_request_id_.store(0);
                freeze_capture_until_ms_.store(0,std::memory_order_relaxed);
                last_teleport_id = 0;
            }
            if (config.enabled) try {
                const auto target = endpoint(config.url);
                InternetHandle session(WinHttpOpen(L"XenObsOverlay/1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
                if (!session.value) throw std::runtime_error("HTTP初始化失败");
                WinHttpSetTimeouts(session.value, 2000, 2000, 5000, 5000);
                InternetHandle connection(WinHttpConnect(session.value, target.host.c_str(), target.port, 0));
                if (!connection.value) throw std::runtime_error("HTTP连接初始化失败");
                // 同步端点单独失败不能重置道具模型/图片publication。
                try {
                    const auto sync_status=get_json(session.value,connection.value,"/sync-status.json");
                    sync_available_.store(sync_status.status==200 && xen_obs::sync_status_available(sync_status.document));
                } catch (...) { sync_available_.store(false); }
                const auto selection = get_json(session.value, connection.value, "/selection.json");
                if (selection.status != 200 || !selection.document.is_object())
                    throw std::runtime_error("辅机方案状态不可用");
                Json hud_doc = Json::object();
                try {
                    const auto hud = get_json(session.value,connection.value,"/auto-hud.json");
                    if (hud.status == 200 && hud.document.is_object()) {
                        hud_doc = hud.document;
                        std::lock_guard lock(hud_mutex_);
                        auto_hud_ = std::move(hud.document);
                    }
                } catch (...) {}
                const auto id = string_field(selection.document, "actual_plan_id");
                const auto hud_plan = hud_doc.value("matched", false) ? string_field(hud_doc, "plan_id") : std::string{};
                const auto active_ref_id = xen_obs::valid_plan_id(hud_plan) ? hud_plan : id;
                const auto identity = string_field(selection.document, "generation") + "\n" + active_ref_id;
                if (identity != cache_identity) {
                    reference = Json::object(); next_reference = {};
                    if (xen_obs::valid_plan_id(active_ref_id) && catalog.empty()) {
                        auto list = get_json(session.value, connection.value, "/catalog.json");
                        if (list.status == 200 && list.document.is_array()) catalog = std::move(list.document);
                    }
                    cache_identity = identity;
                }
                if (xen_obs::valid_plan_id(active_ref_id) && Clock::now() >= next_reference) {
                    auto resources = get_json(session.value, connection.value, "/reference.json?plan_id=" + xen_obs::percent_encode(active_ref_id));
                    reference = resources.status == 200 && resources.document.is_object()
                        ? std::move(resources.document) : Json::object();
                    next_reference = Clock::now() + std::chrono::seconds(1);
                }
                // 雷达请求只读context；任何解析/网络失败都不影响道具菜单与采集。
                Json freeze_context;
                try {
                    const auto context = get_json(session.value,connection.value,"/context.json");
                    if (context.status == 200 && context.document.is_object()) {
                        const auto map = string_field(context.document,"map");
                        const auto team = string_field(context.document,"team");
                        { std::lock_guard lock(mutex_); radar_map_ = map; radar_team_ = team; }
                        const auto it = context.document.find("radar_request");
                        if (it != context.document.end() && it->is_object()) {
                            const auto request = it->value("id",static_cast<std::uint64_t>(0));
                            const auto reason = it->value("reason",std::string{});
                            if (request > 0 && (reason == "spawn" || reason == "coarse"))
                                radar_request_id_.store(request);
                        }
                        const auto teleport = context.document.find("teleport_request");
                        if (teleport != context.document.end() && teleport->is_object()) {
                            const auto id = teleport->value("id",static_cast<std::uint64_t>(0));
                            if (id > 0 && id != last_teleport_id) {
                                last_teleport_id = id;
                                execute_teleport(config,*teleport,session.value,connection.value);
                            }
                        }
                        std::string held;
                        const auto heldIt = context.document.find("held_item");
                        if (heldIt != context.document.end() && heldIt->is_object())
                            held = heldIt->value("utility",std::string{});
                        { std::lock_guard lock(hud_mutex_); held_utility_ = held; }
                        freeze_context = context.document;
                    }
                } catch (...) {}
                // 只为同图同队、尚未确认的冻结期续期。请求阻塞或断线后自行回到普通节拍。
                std::int64_t freeze_until = 0;
                try {
                    const auto position = get_json(session.value,connection.value,"/radar/position.json");
                    if (position.status == 200 && position.document.is_object()) {
                        if (xen_obs::waiting_for_spawn(freeze_context,position.document))
                            freeze_until = steady_ns()/1000000 + 400;
                        std::lock_guard lock(hud_mutex_);
                        radar_position_ = std::move(position.document);
                        radar_position_received_at_ = Clock::now();
                        ++radar_position_seq_;
                    }
                } catch (...) {}
                freeze_capture_until_ms_.store(freeze_until,std::memory_order_relaxed);
                try {
                    const auto mhud = get_json(session.value,connection.value,"/movement-hud.json");
                    if (mhud.status == 200 && mhud.document.is_object()) {
                        const auto mstate = mhud.document.value("state",std::string{});
                        radar_fast_mode_.store(
                            mstate == "nearby" || mstate == "walking" || mstate == "aligning_yaw",
                            std::memory_order_relaxed);
                        std::lock_guard lock(hud_mutex_);
                        movement_hud_ = std::move(mhud.document);
                    }
                } catch (...) { radar_fast_mode_.store(false, std::memory_order_relaxed); }
                process_auto_align(config, session.value, connection.value);
                auto next = std::make_shared<Publication>();
                next->view = model.update(selection.document, reference, catalog, target.base);
                next->selection = selection.document;
                // 直接按当前 HUD 匹配的 active_ref_id 构建同步图卡负载，避免离位/对齐清理 guidance 后重回同站位出现“有文字无图、投掷时间为空”。
                if (xen_obs::valid_plan_id(active_ref_id) && reference.is_object() &&
                    string_field(reference, "plan_id") == active_ref_id) {
                    const auto rev = string_field(reference, "revision");
                    const bool aim_ok = !rev.empty() && reference.value("aim_ready", reference.value("ready", false));
                    const bool stand_ok = !rev.empty() && reference.value("standing_ready", reference.value("ready", false));
                    if (aim_ok || stand_ok || (!rev.empty() && reference.contains("spawn_map"))) {
                        Json card = reference;
                        card["plan_id"] = active_ref_id;
                        card["ready"] = aim_ok;
                        card["aim_ready"] = aim_ok;
                        card["standing_ready"] = stand_ok;
                        xen_obs::bind_reference_images(card,target.base);
                        if (string_field(card, "recommended_throw_time").empty() && catalog.is_array()) {
                            for (const auto& entry : catalog) {
                                if (entry.is_object() && string_field(entry, "id") == active_ref_id) {
                                    const auto rec = string_field(entry, "recommended_throw_time");
                                    if (!rec.empty()) card["recommended_throw_time"] = rec;
                                    break;
                                }
                            }
                        }
                        next->hud_card_payload = std::move(card);
                    }
                }
                next->received = Clock::now(); next->configuration = config.revision;
                { std::lock_guard lock(mutex_); if (configuration_.revision == config.revision) publication_ = std::move(next); }
                if (!online) {
                    online = true;
                    // OBS 可能先于辅机启动，启动时菜单页会加载失败且不会自行重试；
                    // 辅机首次连通后让 UI 线程重载一次菜单页。
                    menu_page_reload_.store(true);
                    blog(LOG_INFO, "[xen-obs-overlay] 辅机只读状态已连接");
                }
            } catch (const std::exception&) {
                model.reset();
                sync_available_.store(false);
                { std::lock_guard lock(mutex_); publication_.reset(); }
                if (online) { online = false; blog(LOG_WARNING, "[xen-obs-overlay] 辅机状态不可用，提示已隐藏，等待连接恢复"); }
            } catch (...) {
                model.reset();
                sync_available_.store(false);
                std::lock_guard lock(mutex_); publication_.reset();
            }
            std::unique_lock lock(mutex_);
            const int poll_wait_ms = grenade_walk_fast_mode_.load(std::memory_order_relaxed) ? 30 : 125;
            condition_.wait_for(lock, std::chrono::milliseconds(poll_wait_ms), [&] {
                return stopping_ || configuration_.revision != config.revision ||
                    sync_job_.has_value() || pending_align_job_.has_value();
            });
        }
    }

    // 独立雷达线程：不进入250ms状态轮询和OBS渲染线程；黑帧/失败不上传，
    // 按有界退避自动重试，抓到正常帧后自动恢复上传，不关闭雷达功能。
    void radar_loop() noexcept {
        using xen_obs::radar::AttemptOutcome;
        using xen_obs::radar::RadarLoopAction;
        using xen_obs::radar::RecoveryState;
        uint64_t last_request = 0, configuration = 0;
        auto next_capture = Clock::time_point{};
        RecoveryState recovery;
        xen_obs::radar::RadarUploader uploader;
        const auto now_ms = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now().time_since_epoch()).count();
        };
        for (;;) {
            Configuration config;
            {
                std::lock_guard lock(mutex_);
                config = configuration_;
                if (config.revision != configuration) {
                    configuration = config.revision;
                    recovery.reset();
                    uploader.reset();
                    last_request = 0;
                    next_capture = Clock::time_point{};
                }
            }
            if (!config.radar_enabled) {
                if (xen_obs::radar::radar_loop_action(radar_stopping_.load(), false, false, false) ==
                    RadarLoopAction::exit) break;
                // 用户关闭雷达设置：立即清空退避并停止抓帧；线程保持可退出。
                recovery.reset();
                uploader.reset();
                last_request = 0;
                next_capture = Clock::time_point{};
                std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue;
            }
            const bool menu = radar_menu_active_.load();
            const bool game = radar_game_active_.load();
            const auto request = radar_request_id_.load();
            const auto now = Clock::now();
            const bool scheduled = (menu || game) && now >= next_capture;
            const bool requested = request > last_request;
            const auto action = xen_obs::radar::radar_loop_action(
                radar_stopping_.load(), true, scheduled || requested, recovery.ready(now_ms()));
            if (action == RadarLoopAction::exit) break;
            const bool fast_radar = radar_fast_mode_.load(std::memory_order_relaxed) ||
                grenade_walk_fast_mode_.load(std::memory_order_relaxed);
            const int interval = xen_obs::radar::capture_interval_ms(game,fast_radar,now_ms(),
                freeze_capture_until_ms_.load(std::memory_order_relaxed),config.radar_menu_interval_ms);
            if (action != RadarLoopAction::capture) {
                const bool rapid = game && interval < 80 && !recovery.paused();
                std::this_thread::sleep_for(std::chrono::milliseconds(rapid ? 2 : 50));
                continue;
            }
            if (scheduled) next_capture = now + std::chrono::milliseconds(interval);
            std::string map, team;
            { std::lock_guard lock(mutex_); map = radar_map_; team = radar_team_; }
            const xen_obs::radar::Roi roi{config.radar_roi_x,config.radar_roi_y,
                config.radar_roi_width,config.radar_roi_height};
            const std::int64_t captured_at = system_ns();
            const std::uint64_t req_id = request > last_request ? request : 0;
            const auto query = "?map=" + xen_obs::percent_encode(map) + "&team=" +
                xen_obs::percent_encode(team) + "&request_id=" +
                std::to_string(req_id) + (req_id == 0 ? "&async=1" : "");
            const auto result = xen_obs::radar::capture_and_upload(uploader,roi,config.url,query,
                std::clamp(config.radar_jpeg_quality,40,100),250,captured_at);
            if (request > last_request) last_request = request;
            const auto update = recovery.on_attempt(
                xen_obs::radar::attempt_outcome(result.ok, result.black), now_ms());
            if (update.log_failure) {
                if (update.outcome == AttemptOutcome::black_frame) {
                    blog(LOG_ERROR,
                        "[xen-obs-overlay] 雷达抓帧黑屏，已暂停上传并自动重试（退避 %lld ms）；请检查独占全屏或ROI设置：%s",
                        static_cast<long long>(update.backoff_ms), result.error.c_str());
                } else {
                    blog(LOG_WARNING,
                        "[xen-obs-overlay] 雷达抓帧/上传失败，已暂停上传并自动重试（退避 %lld ms）：%s",
                        static_cast<long long>(update.backoff_ms), result.error.c_str());
                }
            } else if (update.log_recovered) {
                blog(LOG_INFO, "[xen-obs-overlay] 雷达抓帧已恢复正常，继续上传");
            }
        }
    }

    std::atomic<bool> stopping_{false};
    std::atomic<HWND> handle_{nullptr};
    bool started_ = false, visible_ = false;
    HINSTANCE instance_ = nullptr;
    obs_source_t* settings_source_ = nullptr;
    obs_source_t* browser_ = nullptr;
    obs_display_t* display_ = nullptr;
    std::string config_file_, page_url_, last_payload_;
    std::mutex mutex_;
    std::condition_variable condition_;
    Configuration configuration_;
    std::shared_ptr<const Publication> publication_;
    std::thread worker_;
    std::thread radar_worker_;
    std::atomic<bool> radar_stopping_{false}, radar_menu_active_{false};
    std::atomic<bool> radar_game_active_{false}, radar_fast_mode_{false}, grenade_walk_fast_mode_{false};
    std::atomic<std::uint64_t> radar_request_id_{0};
    std::atomic<std::int64_t> freeze_capture_until_ms_{0};
    std::string radar_map_, radar_team_;
    HWND menu_window_ = nullptr, return_window_ = nullptr, checked_foreground_ = nullptr, pending_capture_ = nullptr;
    HWND sync_window_ = nullptr;
    std::atomic<bool> sync_available_{false}, sync_inflight_{false};
    std::optional<SyncJob> sync_job_, sync_show_;
    std::optional<AlignJob> pending_align_job_;
    std::optional<xen_obs::SyncShowPermit> sync_show_permit_;
    SyncJob active_sync_;
    std::string sync_source_session_, sync_failure_, sync_current_id_;
    std::wstring sync_text_;
    uint64_t sync_sequence_ = 0;
    bool sync_paint_pending_ = false;
    Clock::time_point sync_until_{};
    obs_source_t* menu_browser_ = nullptr;
    obs_display_t* menu_display_ = nullptr;
    HWND hud_left_window_ = nullptr, hud_right_window_ = nullptr;
    obs_source_t* hud_left_browser_ = nullptr;
    obs_source_t* hud_right_browser_ = nullptr;
    obs_display_t* hud_left_display_ = nullptr;
    obs_display_t* hud_right_display_ = nullptr;
    bool hud_visible_ = false;
    std::string hud_url_;
    Json auto_hud_ = Json::object();
    Json hud_display_ = Json::object();
    Json movement_hud_ = Json::object();
    std::mutex hud_mutex_;
    Json last_images_payload_ = Json::object();
    Json radar_position_ = Json::object();
    std::uint64_t radar_position_seq_ = 0;
    Clock::time_point radar_position_received_at_{};
    std::string held_utility_;
    std::array<bool,5> walk_keys_{};
    xen_obs::AutoWalkController walk_controller_;
    bool hud_content_visible_ = false;
    bool hud_show_movement_ = false;
    bool walk_settled_ = false;
    std::string walk_target_;
    std::string auto_align_done_key_;
    std::string hud_throw_time_;
    std::string align_target_;
    Clock::time_point align_next_{};
    bool assist_hold_ = false;
    bool menu_visible_ = false, foreground_is_game_ = false;
    std::array<bool,xen_obs::kHotkeys.size()> hotkeys_registered_{};
    std::array<bool,xen_obs::kHotkeys.size()> hotkey_error_logged_{};
    std::array<ATOM,xen_obs::kHotkeys.size()> hotkey_ids_{};
    std::string capture_role_ = "aim";
    uint64_t menu_configuration_ = 0;
    bool menu_page_loaded_ = false;
    std::atomic_bool menu_page_reload_{false};
    bool menu_reload_pending_ = false;
    std::string menu_reload_target_;
    Clock::time_point menu_reload_at_{};
    std::string menu_page_url_;
    uint32_t card_width_ = kDefaultCardWidth;
    uint32_t card_height_ = kDefaultCardHeight;
    std::optional<bool> applied_capture_visible_;
    xen_obs::MenuSelectionState menu_selection_;
    xen_obs::CaptureJobState capture_job_;
    HANDLE capture_process_ = nullptr;
    std::filesystem::path capture_status_;
    Clock::time_point capture_after_{}, notice_until_{};
    Json notice_;
};

const char* settings_name(void*) { return "Xen 道具提示"; }
void* settings_create(obs_data_t* settings, obs_source_t*) {
    if (manager) manager->configure(settings);
    return manager.get();
}
void settings_destroy(void*) {}
void settings_update(void* data, obs_data_t* settings) {
    if (data) static_cast<Manager*>(data)->configure(settings);
}
void settings_defaults(obs_data_t* settings) {
    obs_data_set_default_bool(settings, "enabled", true);
    obs_data_set_default_string(settings, "auxiliary_url", "http://127.0.0.1:5015");
    obs_data_set_default_bool(settings, "radar_enabled", false);
    obs_data_set_default_int(settings, "radar_roi_x", 10);
    obs_data_set_default_int(settings, "radar_roi_y", 10);
    obs_data_set_default_int(settings, "radar_roi_width", 479);
    obs_data_set_default_int(settings, "radar_roi_height", 479);
    obs_data_set_default_int(settings, "radar_menu_interval_ms", 300);
    obs_data_set_default_int(settings, "radar_jpeg_quality", 85);
    obs_data_set_default_bool(settings, "teleport_enabled", false);
    obs_data_set_default_bool(settings, "menu_capture_visible", false);
    obs_data_set_default_int(settings, "console_virtual_key", 0xC0);
    obs_data_set_default_int(settings, "console_delay_ms", 180);
    obs_data_set_default_int(settings, "type_delay_ms", 8);
}
obs_properties_t* settings_properties(void*) {
    auto* properties = obs_properties_create();
    auto* enabled = obs_properties_add_bool(properties, "enabled", "启用道具提示、采集和视频同步标记");
    obs_property_set_long_description(enabled, "小键盘右键开关道具菜单，PgUp/PgDn分别采集站位/瞄点。辅机Runtime和详细运行记录就绪且F7未被控制占用时，游戏前台Ctrl+F7显示两秒录像同步编号；不启停Runtime、不发送游戏输入。N卡需启用桌面录制，并先确认短样片录到编号。");
    auto* menu_capture = obs_properties_add_bool(properties, "menu_capture_visible", "允许截图捕获 OBS 菜单（调试）");
    obs_property_set_long_description(menu_capture, "默认关闭：OBS 菜单窗口不进入外部截图/录屏。调试时勾选后菜单窗口不再设置WDA_EXCLUDEFROMCAPTURE，可被系统截图捕获以核对预览；参考卡和同步标记的捕获策略不变。仅用于调试，常规使用请关闭。");
    auto* address = obs_properties_add_text(properties, "auxiliary_url", "辅机接口地址", OBS_TEXT_DEFAULT);
    obs_property_set_long_description(address, "填写辅机接口地址，例如http://192.168.3.20:5015。复用原地址读取道具和同步可用状态，提交点选方案及视频同步证据，不增加监听服务。");
    auto* python = obs_properties_add_path(properties, "capture_python", "采集Python", OBS_PATH_FILE, "Python (*.exe)", nullptr);
    obs_property_set_long_description(python, "使用主机已有Python 3，安装时自动填写；只在PgUp/PgDn采集作业期间启动，无语音模型依赖。");
    auto* root = obs_properties_add_path(properties, "capture_root", "采集本地目录", OBS_PATH_DIRECTORY, nullptr, nullptr);
    obs_property_set_long_description(root, "保留原图、自动命名资源及待发送记录；沿用主机cache/grenade。");
    auto* destination = obs_properties_add_text(properties, "capture_destination", "辅机资源目录", OBS_TEXT_DEFAULT);
    obs_property_set_long_description(destination, "辅机cache/grenade的已有共享路径；PgUp/PgDn自动打包同步，不需要单独启动采集程序。");
    auto* radar = obs_properties_add_bool(properties, "radar_enabled", "启用雷达抓帧（GDI + JPEG + HTTP）");
    obs_property_set_long_description(radar, "独立线程抓取屏幕左上角雷达ROI并POST到辅机/radar/frame；不链OpenCV、不改OBS画布/NDI。独占全屏等黑屏或上传失败时不上传，按有界退避自动重试，画面恢复后自动继续；不影响菜单/采集/同步。");
    auto* roi_x = obs_properties_add_int(properties, "radar_roi_x", "雷达ROI X", -8192, 8192, 1);
    obs_property_set_long_description(roi_x, "2560×1440、HUD 1.25、缩放0.40、方形雷达的实测左上角为10。");
    auto* roi_y = obs_properties_add_int(properties, "radar_roi_y", "雷达ROI Y", -8192, 8192, 1);
    obs_property_set_long_description(roi_y, "同上，实测为10。");
    auto* roi_w = obs_properties_add_int(properties, "radar_roi_width", "雷达ROI 宽", 64, 2048, 1);
    obs_property_set_long_description(roi_w, "实测雷达面板为479×479；HUD/缩放/分辨率变化后需重新测量。");
    auto* roi_h = obs_properties_add_int(properties, "radar_roi_height", "雷达ROI 高", 64, 2048, 1);
    obs_property_set_long_description(roi_h, "实测雷达面板为479×479。");
    auto* interval = obs_properties_add_int(properties, "radar_menu_interval_ms", "菜单打开时抓帧间隔(ms)", 100, 2000, 10);
    obs_property_set_long_description(interval, "菜单打开期间按该间隔抓帧，关闭立即停止；默认300ms。");
    auto* quality = obs_properties_add_int(properties, "radar_jpeg_quality", "雷达JPEG质量", 40, 100, 1);
    obs_property_set_long_description(quality, "默认85；479×479约20～40KB。");
    auto* teleport = obs_properties_add_bool(properties, "teleport_enabled", "训练模式一键传送（合成键盘）");
    obs_property_set_long_description(teleport, "页面点“一键传送并采集”后，插件关闭菜单、恢复游戏焦点、按控制台键输入setpos/setang并自动触发PgDn采集。仅训练模式使用；会产生游戏键盘输入，失败不重试。默认关闭。");
    auto* console_key = obs_properties_add_int(properties, "console_virtual_key", "控制台键VK码", 0, 255, 1);
    obs_property_set_long_description(console_key, "默认192（~键）。只有改过CS2控制台键时才需要修改。");
    auto* console_delay = obs_properties_add_int(properties, "console_delay_ms", "控制台开/关等待(ms)", 50, 1000, 10);
    obs_property_set_long_description(console_delay, "默认180ms；游戏卡顿时可调大。");
    auto* type_delay = obs_properties_add_int(properties, "type_delay_ms", "逐字符输入间隔(ms)", 2, 50, 1);
    obs_property_set_long_description(type_delay, "默认8ms；命令约50字符，单次传送约0.6～0.9秒。");
    return properties;
}
void settings_menu(void*) { if (manager) manager->open_settings(); }
void frontend_event(enum obs_frontend_event event, void*) {
    if (!manager) return;
    if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
        try { manager->start(); }
        catch (const std::exception& error) { blog(LOG_ERROR, "[xen-obs-overlay] %s", error.what()); manager->stop(); }
    } else if (event == OBS_FRONTEND_EVENT_EXIT) manager->stop();
}
}

bool obs_module_load(void) {
    try {
        manager = std::make_unique<Manager>();
        obs_source_info info{};
        info.id = kSettingsSource; info.type = OBS_SOURCE_TYPE_INPUT;
        info.output_flags = OBS_SOURCE_DO_NOT_DUPLICATE;
        info.get_name = settings_name; info.create = settings_create; info.destroy = settings_destroy;
        info.update = settings_update; info.get_defaults = settings_defaults; info.get_properties = settings_properties;
        obs_register_source(&info);
        obs_frontend_add_tools_menu_item("Xen 道具提示", settings_menu, nullptr);
        obs_frontend_add_event_callback(frontend_event, nullptr);
        return true;
    } catch (...) { manager.reset(); return false; }
}

void obs_module_unload(void) {
    obs_frontend_remove_event_callback(frontend_event, nullptr);
    manager.reset();
}
