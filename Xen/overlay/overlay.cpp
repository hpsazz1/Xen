#include "overlay/overlay_impl_internal.h"
#include "overlay/imgui_lifecycle_internal.h"
#include "weapon/weapon_catalog.h"
#include "log/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>

#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

using Microsoft::WRL::ComPtr;
using namespace overlay::detail;

HRESULT Overlay::Impl::present_swap_chain(
        void* context,
        unsigned int sync_interval,
        unsigned int flags) noexcept {
    auto* self = static_cast<Impl*>(context);
    return self && self->swap_chain
        ? self->swap_chain->Present(sync_interval, flags)
        : E_POINTER;
}

void Overlay::Impl::destroy_target(void* context) noexcept {
    static_cast<Impl*>(context)->destroy_render_target();
}

HRESULT Overlay::Impl::resize_target(void* context, unsigned int width,
                                     unsigned int height) noexcept {
    auto* self = static_cast<Impl*>(context);
    return self->swap_chain->ResizeBuffers(
        0, width, height, DXGI_FORMAT_UNKNOWN, 0);
}

bool Overlay::Impl::create_target(void* context) noexcept {
    return static_cast<Impl*>(context)->create_render_target();
}

void Overlay::Impl::draw_target(void* context) noexcept {
    auto* self = static_cast<Impl*>(context);
    const ImVec4 clear_color = rgba(kCanvas);
    const float colors[4] = {clear_color.x, clear_color.y,
                            clear_color.z, clear_color.w};
    self->context->OMSetRenderTargets(
        1, self->render_target.GetAddressOf(), nullptr);
    self->context->ClearRenderTargetView(self->render_target.Get(), colors);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

RenderTargetAdapter Overlay::Impl::render_target_adapter() noexcept {
    return {this, destroy_target, resize_target, create_target, draw_target};
}

void Overlay::Impl::update_movement_hud(
        const RuntimeSnapshot& snapshot,
        const KeyboardPollResult* keyboard_poll,
        const AppConfig& app_config) noexcept {
    const bool enabled = app_config.ui.movement_hud_enabled;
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
    } else if (app_config.mouse.backend == MouseBackend::WIN32_SEND_INPUT) {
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
    if (movement_hud_x != app_config.ui.movement_hud_x ||
        movement_hud_y != app_config.ui.movement_hud_y) {
        movement_hud_x = app_config.ui.movement_hud_x;
        movement_hud_y = app_config.ui.movement_hud_y;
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

LRESULT CALLBACK Overlay::Impl::window_proc(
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
            if (should_post_quit_on_main_window_destroy(
                    self && self->programmatic_shutdown)) {
                PostQuitMessage(0);
            }
            return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CALLBACK Overlay::Impl::detached_preview_window_proc(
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

bool Overlay::Impl::create_device() noexcept {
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

bool Overlay::Impl::create_render_target() noexcept {
    ComPtr<ID3D11Texture2D> back_buffer;
    if (!swap_chain || FAILED(swap_chain->GetBuffer(
            0, IID_PPV_ARGS(&back_buffer)))) {
        return false;
    }
    return SUCCEEDED(device->CreateRenderTargetView(
        back_buffer.Get(), nullptr, &render_target));
}

void Overlay::Impl::destroy_render_target() noexcept {
    // ResizeBuffers 要求同时释放 context 持有的 backbuffer view 引用。
    if (context) context->OMSetRenderTargets(0, nullptr, nullptr);
    render_target.Reset();
}

void Overlay::Impl::release_preview_texture() noexcept {
    preview_srv.Reset();
    preview_texture.Reset();
    preview_texture_width = 0;
    preview_texture_height = 0;
    preview_uploaded_sequence = 0;
}

bool Overlay::Impl::ensure_preview_texture(int width, int height) noexcept {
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

bool Overlay::Impl::upload_preview(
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

bool Overlay::Impl::ensure_detached_preview_window() noexcept {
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

void Overlay::Impl::sync_detached_preview(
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

    const bool preview_changed = detached_preview_content_changed(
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

void Overlay::Impl::release_detached_paint_buffer() noexcept {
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

bool Overlay::Impl::ensure_detached_paint_buffer(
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

void Overlay::Impl::paint_detached_preview(HWND hwnd) noexcept {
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
    const auto display = fit_detached_preview_size(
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
    const auto range_center = map_preview_point(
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
        const auto role = classify_detection_role(
            detection.class_id, person_class_ids, head_class_ids);
        SelectObject(
            dc, role == DetectionRole::HEAD
                    ? head_pen
                    : role == DetectionRole::PERSON
                        ? person_pen
                        : other_pen);
        const auto rectangle = map_preview_rect(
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
            const auto role = classify_detection_role(
                detection.class_id, person_class_ids, head_class_ids);
            const wchar_t* role_name =
                role == DetectionRole::HEAD
                    ? L"头部"
                    : role == DetectionRole::PERSON
                        ? L"身体"
                        : L"类别";
            SetTextColor(
                dc, role == DetectionRole::HEAD
                        ? RGB(245, 185, 66)
                        : role == DetectionRole::PERSON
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
        const auto target_rect = map_preview_rect(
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
        const auto aim_point = map_preview_point(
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
            const auto prediction_point = map_preview_point(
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

bool Overlay::Impl::editable(const RuntimeSnapshot& snapshot) const noexcept {
    return snapshot.state != RuntimeState::RUNNING &&
           snapshot.state != RuntimeState::STARTING &&
           snapshot.state != RuntimeState::STOPPING;
}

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
            preview_subscription_required(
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
    shutdown_imgui_context(impl_->imgui_context);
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
