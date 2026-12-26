#ifndef XEN_APP_SERVICES_INTERNAL_H
#define XEN_APP_SERVICES_INTERNAL_H

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#ifdef ERROR
#undef ERROR
#endif

#include "config/config_store.h"
#include "mouse/mouse.h"
#include "weapon/weapon.h"

#include <string>

namespace app::detail {

inline void append_message(std::string& message, const std::string& addition) {
    if (addition.empty()) return;
    if (!message.empty()) message += "；";
    message += addition;
}

inline void show_startup_error(void*, const std::string& message) {
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, message.data(),
        static_cast<int>(message.size()), nullptr, 0);
    std::wstring wide(
        length > 0 ? static_cast<std::size_t>(length) : 0, L'\0');
    if (length > 0) {
        MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, message.data(),
            static_cast<int>(message.size()), wide.data(), length);
    } else {
        wide = L"Xen 启动失败";
    }
    MessageBoxW(
        nullptr, wide.c_str(), L"Xen", MB_OK | MB_ICONERROR);
}

inline bool same_mouse_config(const MouseConfig& first,
                              const MouseConfig& second) noexcept {
    return first.backend == second.backend &&
           first.allow_send_input == second.allow_send_input &&
           first.kmbox_ip == second.kmbox_ip &&
           first.kmbox_port == second.kmbox_port &&
           first.kmbox_uuid == second.kmbox_uuid &&
           first.kmbox_connect_timeout_ms == second.kmbox_connect_timeout_ms &&
           first.kmbox_command_timeout_ms == second.kmbox_command_timeout_ms &&
           first.makcu_port == second.makcu_port &&
           first.makcu_baud_rate == second.makcu_baud_rate &&
           first.makcu_connect_timeout_ms == second.makcu_connect_timeout_ms &&
           first.makcu_command_timeout_ms == second.makcu_command_timeout_ms;
}

inline bool same_gsi_config(const weapon::GsiConfig& a, const weapon::GsiConfig& b) noexcept {
    return a.enabled == b.enabled && a.bind_address == b.bind_address && a.port == b.port &&
        a.allowed_peer_ipv4 == b.allowed_peer_ipv4 && a.ttl_ms == b.ttl_ms &&
        a.request_timeout_ms == b.request_timeout_ms && a.max_body_bytes == b.max_body_bytes &&
        a.max_clock_skew_ms == b.max_clock_skew_ms;
}

} // namespace app::detail

#endif // XEN_APP_SERVICES_INTERNAL_H
