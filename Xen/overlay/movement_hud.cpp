#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#ifdef ERROR
#undef ERROR
#endif

#include "overlay/movement_hud.h"
#include "config/ui_palette.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace {
constexpr int kWidth = 360;
constexpr int kHeight = 326;
constexpr wchar_t kWindowClass[] = L"XenMovementHudWindow";

COLORREF color(unsigned int rgb) noexcept {
    return RGB((rgb >> 16U) & 0xffU, (rgb >> 8U) & 0xffU, rgb & 0xffU);
}

COLORREF theme_color(UiTheme theme, unsigned int token) noexcept {
    return color(xen_ui::themed_rgb(theme, token));
}

std::wstring signed_integer(int value) {
    if (value > 0) return L"+" + std::to_wstring(value);
    return std::to_wstring(value);
}

std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int count = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
        result.data(), count);
    return result;
}

const wchar_t* input_source_text(MovementHudInputSource source) noexcept {
    switch (source) {
    case MovementHudInputSource::MONITOR: return L"物理监视";
    case MovementHudInputSource::OS_FALLBACK: return L"OS回退";
    case MovementHudInputSource::NONE: return L"输入不可用";
    }
    return L"输入不可用";
}
} // namespace

class MovementHud::Impl {
public:
    ~Impl() { destroy_window(); }
    bool failed() const noexcept { return !error_.empty(); }
    const char* last_error() const noexcept { return error_.c_str(); }

    bool set_visible(bool visible) noexcept {
        try {
            visible_ = visible;
            if (!visible) {
                if (window_) ShowWindow(window_, SW_HIDE);
                return true;
            }
            if (!ensure_window()) return false;
            ShowWindow(window_, SW_SHOWNOACTIVATE);
            SetWindowPos(window_, HWND_TOPMOST, x_, y_, kWidth, kHeight,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(window_, nullptr, FALSE);
            return true;
        } catch (...) {
            error_ = "移动 HUD 显示失败";
            return false;
        }
    }

    void set_position(int x, int y) noexcept {
        const int screen_left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int screen_top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int screen_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int screen_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        const int maximum_x = std::max(screen_left,
            screen_left + screen_width - kWidth);
        const int maximum_y = std::max(screen_top,
            screen_top + screen_height - kHeight);
        x_ = std::clamp(x, screen_left, maximum_x);
        y_ = std::clamp(y, screen_top, maximum_y);
        if (window_) {
            SetWindowPos(window_, HWND_TOPMOST, x_, y_, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    void update(const MovementHudFrame& frame) noexcept {
        frame_ = frame;
        if (!window_ || !visible_) return;
        const auto now = GetTickCount64();
        if (now - last_invalidate_ >= 40) {
            last_invalidate_ = now;
            InvalidateRect(window_, nullptr, FALSE);
        }
    }

    void destroy_window() noexcept {
        if (window_) {
            DestroyWindow(window_);
            window_ = nullptr;
        }
        if (font_small_) { DeleteObject(font_small_); font_small_ = nullptr; }
        if (font_key_) { DeleteObject(font_key_); font_key_ = nullptr; }
        if (font_speed_) { DeleteObject(font_speed_); font_speed_ = nullptr; }
        if (font_shot_) { DeleteObject(font_shot_); font_shot_ = nullptr; }
        if (font_title_) { DeleteObject(font_title_); font_title_ = nullptr; }
    }

    bool ensure_window() noexcept {
        if (window_) return true;
        HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW type{sizeof(WNDCLASSEXW)};
        type.style = CS_HREDRAW | CS_VREDRAW;
        type.lpfnWndProc = window_proc;
        type.hInstance = instance;
        type.lpszClassName = kWindowClass;
        if (!RegisterClassExW(&type) &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            error_ = "移动 HUD 窗口类注册失败";
            return false;
        }
        window_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
                WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kWindowClass, L"Xen 移动数据", WS_POPUP,
            x_, y_, kWidth, kHeight,
            nullptr, nullptr, instance, this);
        if (!window_) {
            error_ = "移动 HUD 窗口创建失败";
            return false;
        }
        if (!SetLayeredWindowAttributes(window_, 0, 238, LWA_ALPHA)) {
            error_ = "移动 HUD 透明属性设置失败";
            DestroyWindow(window_);
            window_ = nullptr;
            return false;
        }
        ensure_fonts();
        return true;
    }

    void ensure_fonts() noexcept {
        const auto make = [](int height, int weight) noexcept -> HFONT {
            HFONT font = CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE,
                FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                L"Microsoft YaHei UI");
            if (!font) {
                font = CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                    L"Microsoft YaHei");
            }
            return font;
        };
        if (!font_small_) font_small_ = make(13, FW_NORMAL);
        if (!font_key_) font_key_ = make(15, FW_NORMAL);
        if (!font_speed_) font_speed_ = make(38, FW_BOLD);
        if (!font_shot_) font_shot_ = make(27, FW_BOLD);
        if (!font_title_) font_title_ = make(15, FW_BOLD);
    }

    void paint(HWND hwnd) noexcept {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        if (!dc) return;
        RECT client{};
        GetClientRect(hwnd, &client);
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        HDC memory = CreateCompatibleDC(dc);
        HBITMAP bitmap = memory ? CreateCompatibleBitmap(dc, width, height) : nullptr;
        if (!memory || !bitmap) {
            if (bitmap) DeleteObject(bitmap);
            if (memory) DeleteDC(memory);
            EndPaint(hwnd, &paint);
            return;
        }
        const HGDIOBJ old_bitmap = SelectObject(memory, bitmap);
        RECT background{0, 0, width, height};
        const auto surface = brush(theme_color(UiTheme::DARK, xen_ui::kSurface));
        FillRect(memory, &background, surface);
        DeleteObject(surface);
        const auto border_brush = brush(theme_color(UiTheme::DARK, xen_ui::kBorderStrong));
        const auto grid_brush = brush(theme_color(UiTheme::DARK, xen_ui::kFieldSurface));
        const auto active_brush = brush(theme_color(UiTheme::DARK, xen_ui::kAccentSoft));
        const auto divider = brush(theme_color(UiTheme::DARK, xen_ui::kBorder));
        const auto draw_text = [&](const wchar_t* text, int x, int y, int w, int h,
                                   HFONT font, COLORREF text_color,
                                   UINT format = DT_LEFT | DT_TOP | DT_SINGLELINE |
                                               DT_NOPREFIX | DT_END_ELLIPSIS) {
            if (font) SelectObject(memory, font);
            SetTextColor(memory, text_color);
            SetBkMode(memory, TRANSPARENT);
            RECT rect{x, y, x + w, y + h};
            DrawTextW(memory, text, -1, &rect, format);
        };
        const auto key_box_owned = [&](int x, int y, int w, int h,
                                       const wchar_t* label, bool pressed) {
            RECT rect{x, y, x + w, y + h};
            FillRect(memory, &rect, pressed ? active_brush : grid_brush);
            const auto frame_brush = pressed
                ? brush(theme_color(UiTheme::DARK, xen_ui::kAccentStrong))
                : brush(theme_color(UiTheme::DARK, xen_ui::kBorderStrong));
            FrameRect(memory, &rect, frame_brush);
            DeleteObject(frame_brush);
            const COLORREF text = pressed
                ? theme_color(UiTheme::DARK, xen_ui::kOnAccent)
                : theme_color(UiTheme::DARK, xen_ui::kInk);
            draw_text(label, x, y, w, h, font_key_, text,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        };

        const auto ink = theme_color(UiTheme::DARK, xen_ui::kInk);
        const auto muted = theme_color(UiTheme::DARK, xen_ui::kMutedInk);
        const auto success = theme_color(UiTheme::DARK, xen_ui::kSuccess);
        const auto warning = theme_color(UiTheme::DARK, xen_ui::kWarning);
        draw_text(L"移动数据（输入模型估计）", 14, 9, 300, 22,
                  font_title_, ink);
        draw_text(L"速度", 16, 35, 90, 20, font_small_, muted);
        draw_text(L"垂直", 236, 35, 90, 20, font_small_, muted);
        const std::wstring horizontal = frame_.horizontal_available
            ? std::to_wstring(frame_.horizontal_speed) : L"—";
        const std::wstring vertical = frame_.vertical_available
            ? signed_integer(frame_.vertical_speed) : L"—";
        draw_text(horizontal.c_str(), 16, 48, 180, 48,
                  font_speed_, frame_.horizontal_available ? ink : muted);
        draw_text(L"u/s", 118, 74, 45, 18, font_small_, muted);
        draw_text(vertical.c_str(), 236, 50, 106, 40,
                  font_shot_, frame_.vertical_available ? ink : muted);
        RECT top_divider{14, 102, width - 14, 103};
        FillRect(memory, &top_divider, divider);

        key_box_owned(70, 112, 50, 36, L"W", frame_.keys[0]);
        key_box_owned(14, 152, 50, 36, L"A", frame_.keys[1]);
        key_box_owned(70, 152, 50, 36, L"S", frame_.keys[2]);
        key_box_owned(126, 152, 50, 36, L"D", frame_.keys[3]);
        key_box_owned(236, 112, 52, 82, L"M1", frame_.keys[4]);
        key_box_owned(292, 112, 52, 82, L"M2", frame_.keys[5]);
        key_box_owned(14, 196, 74, 36, L"SHIFT", frame_.keys[6]);
        key_box_owned(94, 196, 74, 36, L"CTRL", frame_.keys[7]);
        key_box_owned(174, 196, 56, 36, L"SPACE", frame_.keys[8]);

        RECT lower_divider{14, 242, width - 14, 243};
        FillRect(memory, &lower_divider, divider);
        draw_text(L"开火移速", 16, 252, 100, 20, font_small_, muted);
        const bool show_shot = frame_.has_shot && frame_.last_shot_available;
        const std::wstring shot = show_shot
            ? std::to_wstring(frame_.last_shot_speed) : L"—";
        COLORREF shot_color = muted;
        const wchar_t* verdict = L"";
        if (show_shot) {
            if (frame_.last_shot_verdict == weapon::ShotSpeedVerdict::ACCURATE) {
                shot_color = success;
                verdict = L"准确";
            } else if (frame_.last_shot_verdict == weapon::ShotSpeedVerdict::MOVING) {
                shot_color = warning;
                verdict = L"移动中";
            }
        }
        draw_text(shot.c_str(), 188, 246, 78, 36, font_shot_, shot_color,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        draw_text(L"u/s", 266, 254, 45, 18, font_small_, muted);
        draw_text(verdict, 300, 252, 50, 20, font_small_, shot_color);

        RECT bottom_divider{14, 286, width - 14, 287};
        FillRect(memory, &bottom_divider, divider);
        std::wstring status = input_source_text(frame_.source);
        if (frame_.ducking) {
            status += L"  ·  蹲下";
        } else if (frame_.walking) {
            status += L"  ·  静步";
        }
        status += L"  ·  ";
        if (frame_.weapon_label.empty()) {
            status += L"武器未知";
        } else {
            status += widen(frame_.weapon_label);
            if (frame_.accurate_threshold > 0) {
                status += L"  阈值 ";
                status += std::to_wstring(frame_.accurate_threshold);
            }
        }
        draw_text(status.c_str(), 16, 294, width - 32, 20, font_small_, muted);

        BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old_bitmap);
        DeleteObject(border_brush);
        DeleteObject(grid_brush);
        DeleteObject(active_brush);
        DeleteObject(divider);
        DeleteObject(bitmap);
        DeleteDC(memory);
        EndPaint(hwnd, &paint);
    }

private:
    static HBRUSH brush(COLORREF color_value) noexcept {
        return CreateSolidBrush(color_value);
    }

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message,
                                         WPARAM wparam, LPARAM lparam) noexcept {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<Impl*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        switch (message) {
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_CLOSE: ShowWindow(hwnd, SW_HIDE); return 0;
        case WM_PAINT: self->paint(hwnd); return 0;
        default: return DefWindowProcW(hwnd, message, wparam, lparam);
        }
    }

    HWND window_ = nullptr;
    HFONT font_small_ = nullptr;
    HFONT font_key_ = nullptr;
    HFONT font_speed_ = nullptr;
    HFONT font_shot_ = nullptr;
    HFONT font_title_ = nullptr;
    MovementHudFrame frame_;
    int x_ = 24;
    int y_ = 520;
    bool visible_ = false;
    ULONGLONG last_invalidate_ = 0;
    std::string error_;
};

MovementHud::MovementHud() : impl_(std::make_unique<Impl>()) {}
MovementHud::~MovementHud() = default;

bool MovementHud::set_visible(bool visible) noexcept {
    return impl_ && impl_->set_visible(visible) && !impl_->failed();
}

void MovementHud::set_position(int x, int y) noexcept {
    if (impl_) impl_->set_position(x, y);
}

void MovementHud::update(const MovementHudFrame& frame) noexcept {
    if (impl_) impl_->update(frame);
}

void MovementHud::shutdown() noexcept {
    if (impl_) impl_->destroy_window();
}

bool MovementHud::failed() const noexcept {
    return !impl_ || impl_->failed();
}

const char* MovementHud::last_error() const noexcept {
    return impl_ ? impl_->last_error() : "移动 HUD 未初始化";
}
