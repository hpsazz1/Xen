#ifndef CONFIG_INTERNAL_H
#define CONFIG_INTERNAL_H

#include "config/config.h"

#include <SimpleIni.h>

#ifdef ERROR
#undef ERROR
#endif

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace config::detail {

inline constexpr std::size_t kMaxLogModuleOverrides = 64;
inline constexpr std::size_t kMaxLogModuleNameLength = 64;

std::filesystem::path config_path_from_utf8(const std::string& path);
std::string lowercase_ascii(std::string value);
std::vector<int> parse_int_list(const char* value,
                                const std::vector<int>& fallback);
std::string format_int_list(const std::vector<int>& values);

BackendType parse_backend(const char* value, BackendType fallback);
const char* backend_name(BackendType backend) noexcept;

OpenVinoDevice parse_openvino_device(const char* value,
                                     OpenVinoDevice fallback);
const char* openvino_device_name(OpenVinoDevice device) noexcept;

CaptureBackend parse_capture_backend(const char* value,
                                     CaptureBackend fallback);
const char* capture_backend_name(CaptureBackend backend) noexcept;

MouseBackend parse_mouse_backend(const char* value, MouseBackend fallback);
const char* mouse_backend_name(MouseBackend backend) noexcept;

NetworkFrameLayout parse_network_frame_layout(
    const char* value, NetworkFrameLayout fallback);
const char* network_frame_layout_name(NetworkFrameLayout layout) noexcept;

OutputFormat parse_output_format(const char* value, OutputFormat fallback);
const char* output_format_name(OutputFormat format) noexcept;

bool parse_log_level(const char* value, LogLevel& result);
const char* log_level_name(LogLevel level) noexcept;
bool valid_log_module_name(const std::string& name) noexcept;

UiTheme parse_ui_theme(const char* value, UiTheme fallback);
const char* ui_theme_name(UiTheme theme) noexcept;

void set_error(std::string& error, const std::string& value) noexcept;

bool validate_typed_config_values(const CSimpleIniA& ini, std::string& error);

} // namespace config::detail

#endif // CONFIG_INTERNAL_H
