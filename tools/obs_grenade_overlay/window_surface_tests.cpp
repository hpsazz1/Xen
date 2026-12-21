// SPDX-License-Identifier: GPL-2.0-or-later
#include "window_surface.h"
#include "hotkeys.h"
#include <iostream>
#include <set>
#include <string_view>
#include <vector>

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* reason) {
        if (!value) { std::cerr << reason << '\n'; ++failures; }
    };
    check(xen_obs::kHotkeys.size()==7,"热键表应包含原六个菜单/采集入口及独立视频同步组合");
    check(xen_obs::kHotkeys[0].virtual_key==VK_RIGHT&&xen_obs::kHotkeys[1].virtual_key==VK_NUMPAD6&&
        !xen_obs::kHotkeys[0].capture_role&&!xen_obs::kHotkeys[1].capture_role,"原Right/Num6菜单入口保持");
    std::set<std::wstring_view> names;
    std::set<std::pair<UINT,UINT>> keys;
    std::set<ATOM> atoms;
    for (const auto& binding : xen_obs::kHotkeys) {
        check(binding.virtual_key!=VK_F9&&binding.virtual_key!=VK_F10,"旧F9/F10采集热键不得继续注册");
        check(names.insert(binding.atom_name).second,"每个热键应使用独立atom名称");
        check(keys.insert({binding.virtual_key,binding.modifiers}).second,"热键表不能重复键位和修饰键组合");
        check((binding.modifiers&MOD_NOREPEAT)!=0,"普通和蹲姿采集均应保持按住不重复");
        const auto atom=GlobalAddAtomW(binding.atom_name);
        check(atom!=0&&atoms.insert(atom).second,"生产表中的atom应能建立且互不重复");
    }
    for (const auto atom : atoms) GlobalDeleteAtom(atom);
    {
        const auto& sync=xen_obs::kHotkeys.back();
        check(sync.virtual_key==VK_F7 && sync.modifiers==(MOD_CONTROL|MOD_NOREPEAT) &&
            sync.capture_role && std::string_view(sync.capture_role)=="sync",
            "同步只用Ctrl+F7，不复用会启停Runtime的F8基础键");
        const auto window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_LAYERED|
            WS_EX_NOACTIVATE|WS_EX_TRANSPARENT,L"STATIC",L"Xen同步录制离线检查",WS_POPUP,
            -10000,-10000,560,64,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        check(window!=nullptr,"创建独立同步窗口");
        if (window) {
            check(xen_obs::prepare_sync_window(window)==ERROR_SUCCESS,"同步窗口生产初始化允许捕获");
            DWORD affinity=WDA_EXCLUDEFROMCAPTURE;
            check(GetWindowDisplayAffinity(window,&affinity) && affinity==WDA_NONE,
                "同步窗口回读WDA_NONE；参考卡默认仍独立截图排除");
            const auto style=GetWindowLongPtrW(window,GWL_EXSTYLE);
            check((style&WS_EX_NOACTIVATE) && (style&WS_EX_TRANSPARENT),"同步窗不抢焦点且鼠标穿透");
            const auto screen=GetDC(nullptr), bitmap_dc=CreateCompatibleDC(screen);
            const auto bitmap=CreateCompatibleBitmap(screen,560,64);
            const auto old=bitmap ? SelectObject(bitmap_dc,bitmap) : nullptr;
            const RECT client{0,0,560,64};
            check(screen && bitmap_dc && bitmap && xen_obs::paint_sync_window(bitmap_dc,client,L"SYNC-obs-test-1"),
                "生产同步绘制函数在隐藏位图中完成，不启动游戏或显示覆盖窗");
            if (old) SelectObject(bitmap_dc,old);
            if (bitmap) DeleteObject(bitmap);
            if (bitmap_dc) DeleteDC(bitmap_dc);
            if (screen) ReleaseDC(nullptr,screen);
            DestroyWindow(window);
        }
    }
    for (const auto key : {UINT(VK_NEXT),UINT(VK_PRIOR)}) {
        const xen_obs::HotkeyBinding* ordinary=nullptr;
        const xen_obs::HotkeyBinding* crouched=nullptr;
        for (const auto& binding : xen_obs::kHotkeys) {
            if(binding.virtual_key!=key) continue;
            if(binding.modifiers==MOD_NOREPEAT) ordinary=&binding;
            if(binding.modifiers==(MOD_CONTROL|MOD_NOREPEAT)) crouched=&binding;
        }
        check(ordinary&&ordinary->capture_role,"PgUp/PgDn应进入单次采集入口");
        check(crouched&&crouched->capture_role,"手动保持Ctrl蹲姿时也应有PgUp/PgDn采集入口");
        if (ordinary&&crouched&&ordinary->capture_role&&crouched->capture_role)
            check(std::string_view(ordinary->capture_role)==crouched->capture_role&&
                std::string_view(ordinary->capture_role)==(key==VK_NEXT?"aim":"standing"),
                "Ctrl采集必须与普通键路由到相同图片角色");
        if (ordinary&&crouched)
            check(std::wstring_view(ordinary->atom_name).ends_with(key==VK_NEXT?L".PageDown":L".PageUp")&&
                std::wstring_view(crouched->atom_name).ends_with(key==VK_NEXT?L".CtrlPageDown":L".CtrlPageUp"),
                "PgUp/PgDn及Ctrl组合应使用各自新atom名称");
    }
    for (const DWORD ex_style : {
             DWORD(WS_EX_TOOLWINDOW | WS_EX_TOPMOST),
             DWORD(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT),
             DWORD(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED),
             DWORD(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT),
         }) {
        const auto window = CreateWindowExW(ex_style,
            L"STATIC", L"Xen截图排除离线检查", WS_POPUP, -10000, -10000, 800, 430,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window) { check(false, "创建测试窗口失败"); continue; }
        // 覆盖非分层 DXGI 窗（菜单/参考卡）与分层窗两种路径，窗口在屏幕外，不创建 OBS 场景。
        check(xen_obs::prepare_desktop_window(window, 235) == ERROR_SUCCESS, "窗口初始化后截图排除应成功");
        DWORD affinity = WDA_NONE;
        check(GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE,
            "真实窗口应回读0x11，不能只记录调用过API");
        for (const int height : {430, 576, 112}) {
            SetWindowPos(window, nullptr, -10000, -10000, 800, height, SWP_NOACTIVATE | SWP_NOZORDER);
            check(xen_obs::round_desktop_window(window, 800, height), "菜单、参考卡与通知尺寸均应建立圆角");
            const auto region = CreateRectRgn(0, 0, 0, 0);
            check(region && GetWindowRgn(window, region) != ERROR, "窗口应具有实际裁剪区域");
            if (region) {
                check(!PtInRegion(region, 0, 0) && PtInRegion(region, 400, height / 2),
                    "圆角排除外角但保留内容中心");
                DeleteObject(region);
            }
            check(GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE,
                "调整尺寸和圆角后截图排除保持");
        }
        check(xen_obs::prepare_desktop_window(window, 235, false) == ERROR_SUCCESS &&
            GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_NONE,
            "调试允许捕获菜单时应回读WDA_NONE");
        check(xen_obs::prepare_desktop_window(window, 235, true) == ERROR_SUCCESS &&
            GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE,
            "关闭调试允许捕获后应恢复截图排除0x11");
        if ((ex_style & WS_EX_LAYERED) == 0) {
            // Win10 上旧路径重显时也回读 0x11。记录并执行真实写入，单看最终值会漏掉黑块。
            std::vector<DWORD> writes;
            const auto set_affinity = [&](HWND target, DWORD value) {
                writes.push_back(value);
                return SetWindowDisplayAffinity(target, value);
            };
            // 复用同一个 HWND，交替显示与隐藏；窗口保持在屏幕外，不改变前台焦点。
            for (const bool exclude : {true, true, false, false, true}) {
                const DWORD expected = exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
                writes.clear();
                check(xen_obs::prepare_desktop_window(window, 230, exclude, set_affinity) == ERROR_SUCCESS,
                    "隐藏时可以重新准备参考卡或菜单的捕获属性");
                check(writes == (exclude ? std::vector<DWORD>{WDA_NONE, WDA_EXCLUDEFROMCAPTURE}
                                         : std::vector<DWORD>{WDA_NONE}),
                    "每次重显前在隐藏窗口解除旧属性再排除，允许录制时只需解除");
                ShowWindow(window, SW_SHOWNOACTIVATE);
                check(IsWindowVisible(window) && GetWindowDisplayAffinity(window, &affinity) &&
                    affinity == expected, "复用窗口重显后必须保留对应捕获设置");
                writes.clear();
                check(xen_obs::prepare_desktop_window(window, 230, !exclude, set_affinity) == ERROR_INVALID_STATE &&
                    writes.empty() &&
                    GetWindowDisplayAffinity(window, &affinity) && affinity == expected,
                    "窗口可见期间禁止刷新捕获属性，避免短暂泄露或遮挡");
                ShowWindow(window, SW_HIDE);
            }
            check(xen_obs::prepare_desktop_window(window, 230, true, [](HWND target, DWORD value) {
                if (value == WDA_NONE) return SetWindowDisplayAffinity(target, value);
                SetLastError(ERROR_ACCESS_DENIED);
                return FALSE;
            }) == ERROR_ACCESS_DENIED && !IsWindowVisible(window),
                "重新排除失败时应向调用方报告错误并保持隐藏");
        }
        DestroyWindow(window);
    }
    {
        const auto hud = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT,
            L"STATIC", L"Xen HUD抠色截图排除离线检查", WS_POPUP, -10000, -10000, 480, 132,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        check(hud != nullptr, "创建HUD抠色测试窗口");
        if (hud) {
            DWORD affinity = WDA_NONE;
            check(xen_obs::prepare_colorkey_window(hud, RGB(0, 0, 0), true) == ERROR_SUCCESS &&
                GetWindowDisplayAffinity(hud, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE,
                "HUD抠色窗口初始化后应回读0x11");
            check(xen_obs::prepare_colorkey_window(hud, RGB(0, 0, 0), false) == ERROR_SUCCESS &&
                GetWindowDisplayAffinity(hud, &affinity) && affinity == WDA_NONE,
                "HUD抠色窗口切换允许捕获后应回读WDA_NONE");
            check(xen_obs::prepare_colorkey_window(hud, RGB(0, 0, 0), true) == ERROR_SUCCESS &&
                GetWindowDisplayAffinity(hud, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE,
                "HUD抠色窗口恢复排除后应回读0x11");
            DestroyWindow(hud);
        }
    }
    return failures ? 1 : 0;
}
