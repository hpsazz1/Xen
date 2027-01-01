#include "config/config_internal.h"
#include "config/hotkey_config_internal.h"
#include "aim/aim_config_internal.h"
#include "weapon/weapon_catalog.h"
#include "weapon/weapon_movement.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <limits>
#include <sstream>

namespace config::detail {

std::filesystem::path config_path_from_utf8(const std::string& path) {
    // 公有接口接收 UTF-8；Windows 的窄字符串路径构造依赖系统代码页。
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
    return value;
}

std::vector<int> parse_int_list(const char* value,
                                const std::vector<int>& fallback) {
    if (!value || *value == '\0') return fallback;
    std::vector<int> result;
    std::istringstream stream(value);
    std::string token;
    while (std::getline(stream, token, ',')) {
        try {
            std::size_t consumed = 0;
            const int parsed = std::stoi(token, &consumed);
            if (consumed != token.size() || parsed < 0) return fallback;
            result.push_back(parsed);
        } catch (...) {
            return fallback;
        }
    }
    return result;
}

std::string format_int_list(const std::vector<int>& values) {
    std::ostringstream stream;
    // 扩容失败不能被流吞掉后当成一个完整列表保存。
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) stream << ',';
        stream << values[index];
    }
    return stream.str();
}

BackendType parse_backend(const char* value, BackendType fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "cuda") return BackendType::CUDA;
    if (normalized == "tensorrt") return BackendType::TENSORRT;
    if (normalized == "directml") return BackendType::DIRECTML;
    if (normalized == "openvino") return BackendType::OPENVINO;
    if (normalized == "cpu") return BackendType::CPU;
    return fallback;
}

const char* backend_name(BackendType backend) noexcept {
    switch (backend) {
        case BackendType::CUDA: return "cuda";
        case BackendType::TENSORRT: return "tensorrt";
        case BackendType::DIRECTML: return "directml";
        case BackendType::OPENVINO: return "openvino";
        case BackendType::CPU: return "cpu";
    }
    return "cpu";
}

OpenVinoDevice parse_openvino_device(
        const char* value, OpenVinoDevice fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "gpu") return OpenVinoDevice::GPU;
    if (normalized == "cpu") return OpenVinoDevice::CPU;
    if (normalized == "npu") return OpenVinoDevice::NPU;
    return fallback;
}

const char* openvino_device_name(OpenVinoDevice device) noexcept {
    switch (device) {
        case OpenVinoDevice::GPU: return "gpu";
        case OpenVinoDevice::CPU: return "cpu";
        case OpenVinoDevice::NPU: return "npu";
    }
    return "unknown";
}

CaptureBackend parse_capture_backend(
        const char* value, CaptureBackend fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "desktop_duplication") {
        return CaptureBackend::DESKTOP_DUPLICATION;
    }
    if (normalized == "udp_mjpeg") return CaptureBackend::UDP_MJPEG;
    if (normalized == "xudp_jpeg") return CaptureBackend::XUDP_JPEG;
    if (normalized == "ndi") return CaptureBackend::NDI;
    return fallback;
}

const char* capture_backend_name(CaptureBackend backend) noexcept {
    switch (backend) {
        case CaptureBackend::DESKTOP_DUPLICATION:
            return "desktop_duplication";
        case CaptureBackend::UDP_MJPEG:
            return "udp_mjpeg";
        case CaptureBackend::XUDP_JPEG:
            return "xudp_jpeg";
        case CaptureBackend::NDI:
            return "ndi";
    }
    return "desktop_duplication";
}

MouseBackend parse_mouse_backend(
        const char* value, MouseBackend fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "win32_send_input") {
        return MouseBackend::WIN32_SEND_INPUT;
    }
    if (normalized == "kmbox_net") return MouseBackend::KMBOX_NET;
    if (normalized == "makcu") return MouseBackend::MAKCU;
    return fallback;
}

const char* mouse_backend_name(MouseBackend backend) noexcept {
    switch (backend) {
        case MouseBackend::WIN32_SEND_INPUT: return "win32_send_input";
        case MouseBackend::KMBOX_NET: return "kmbox_net";
        case MouseBackend::MAKCU: return "makcu";
    }
    return "win32_send_input";
}

NetworkFrameLayout parse_network_frame_layout(
        const char* value, NetworkFrameLayout fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "full_frame_1_to_1") {
        return NetworkFrameLayout::FULL_FRAME_1_TO_1;
    }
    if (normalized == "full_frame_scaled") {
        return NetworkFrameLayout::FULL_FRAME_SCALED;
    }
    if (normalized == "center_crop_1_to_1") {
        return NetworkFrameLayout::CENTER_CROP_1_TO_1;
    }
    return fallback;
}

const char* network_frame_layout_name(NetworkFrameLayout layout) noexcept {
    switch (layout) {
        case NetworkFrameLayout::FULL_FRAME_1_TO_1:
            return "full_frame_1_to_1";
        case NetworkFrameLayout::FULL_FRAME_SCALED:
            return "full_frame_scaled";
        case NetworkFrameLayout::CENTER_CROP_1_TO_1:
            return "center_crop_1_to_1";
    }
    return "full_frame_1_to_1";
}

OutputFormat parse_output_format(const char* value, OutputFormat fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "auto") return OutputFormat::AUTO;
    if (normalized == "channel_first") return OutputFormat::CHANNEL_FIRST;
    if (normalized == "anchor_first_objectness") {
        return OutputFormat::ANCHOR_FIRST_OBJECTNESS;
    }
    if (normalized == "end_to_end") return OutputFormat::END_TO_END;
    return fallback;
}

const char* output_format_name(OutputFormat format) noexcept {
    switch (format) {
        case OutputFormat::AUTO: return "auto";
        case OutputFormat::CHANNEL_FIRST: return "channel_first";
        case OutputFormat::ANCHOR_FIRST_OBJECTNESS:
            return "anchor_first_objectness";
        case OutputFormat::END_TO_END: return "end_to_end";
    }
    return "auto";
}

bool parse_log_level(const char* value, LogLevel& result) {
    if (!value) return true;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "trace") {
        result = LogLevel::TRACE;
    } else if (normalized == "debug") {
        result = LogLevel::DEBUG;
    } else if (normalized == "info") {
        result = LogLevel::INFO;
    } else if (normalized == "warn" || normalized == "warning") {
        result = LogLevel::WARN;
    } else if (normalized == "error") {
        result = LogLevel::ERROR;
    } else if (normalized == "off") {
        result = LogLevel::OFF;
    } else {
        return false;
    }
    return true;
}

const char* log_level_name(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::TRACE: return "trace";
        case LogLevel::DEBUG: return "debug";
        case LogLevel::INFO:  return "info";
        case LogLevel::WARN:  return "warn";
        case LogLevel::ERROR: return "error";
        case LogLevel::OFF:   return "off";
    }
    return "off";
}

bool valid_log_module_name(const std::string& name) noexcept {
    if (name.empty() || name.size() > kMaxLogModuleNameLength) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    });
}

UiTheme parse_ui_theme(const char* value, UiTheme fallback) {
    if (!value) return fallback;
    const std::string normalized = lowercase_ascii(value);
    if (normalized == "light") return UiTheme::LIGHT;
    if (normalized == "dark") return UiTheme::DARK;
    return fallback;
}

const char* ui_theme_name(UiTheme theme) noexcept {
    switch (theme) {
        case UiTheme::LIGHT: return "light";
        case UiTheme::DARK: return "dark";
    }
    return "light";
}

void set_error(std::string& error, const std::string& value) noexcept {
    try {
        error = value;
    } catch (...) {
    }
}

namespace {

bool finite_unit(float value) noexcept {
    return std::isfinite(value) && value >= 0.0f && value <= 1.0f;
}

bool valid_kmbox_uuid(const std::string& value) noexcept {
    if (value.size() != 8) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isxdigit(ch) != 0;
    });
}

bool valid_makcu_port(const std::string& value) noexcept {
    if (value.size() < 4U || value.size() > 6U ||
        std::tolower(static_cast<unsigned char>(value[0])) != 'c' ||
        std::tolower(static_cast<unsigned char>(value[1])) != 'o' ||
        std::tolower(static_cast<unsigned char>(value[2])) != 'm' ||
        (value.size() > 4U && value[3] == '0')) {
        return false;
    }
    int port_number = 0;
    for (std::size_t index = 3U; index < value.size(); ++index) {
        const unsigned char character =
            static_cast<unsigned char>(value[index]);
        if (!std::isdigit(character)) return false;
        port_number = port_number * 10 + static_cast<int>(character - '0');
    }
    return port_number >= 1 && port_number <= 256;
}

bool valid_ipv4_address(const std::string& value) noexcept {
    if (value.empty() || value.front() == '.' || value.back() == '.') {
        return false;
    }
    int part_count = 0;
    std::size_t begin = 0;
    while (begin < value.size()) {
        const std::size_t end = value.find('.', begin);
        const std::size_t length =
            (end == std::string::npos ? value.size() : end) - begin;
        if (length == 0 || length > 3) return false;
        int part = 0;
        for (std::size_t index = begin; index < begin + length; ++index) {
            const unsigned char ch =
                static_cast<unsigned char>(value[index]);
            if (!std::isdigit(ch)) return false;
            part = part * 10 + static_cast<int>(ch - '0');
        }
        if (part > 255) return false;
        ++part_count;
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return part_count == 4;
}

struct TypedConfigKey {
    const char* section;
    const char* key;
};

std::string qualified_key(const TypedConfigKey& key) {
    return std::string(key.section) + "." + key.key;
}

bool has_strict_integer(const CSimpleIniA& ini,
                        const TypedConfigKey& key) noexcept {
    if (!ini.GetValue(key.section, key.key, nullptr)) return true;
    // SimpleIni 4.19 的 strtol 溢出会返回相同饱和值，不能只比较默认值。
    errno = 0;
    const long first = ini.GetLongValue(key.section, key.key, (std::numeric_limits<long>::min)());
    if (errno == ERANGE) return false;
    errno = 0;
    const long second = ini.GetLongValue(key.section, key.key, (std::numeric_limits<long>::max)());
    return errno != ERANGE && first == second;
}

bool has_strict_number(const CSimpleIniA& ini,
                       const TypedConfigKey& key) noexcept {
    if (!ini.GetValue(key.section, key.key, nullptr)) return true;
    const double first = ini.GetDoubleValue(key.section, key.key, -1.0);
    const double second = ini.GetDoubleValue(key.section, key.key, 1.0);
    return first == second && std::isfinite(first);
}

bool has_strict_bool(const CSimpleIniA& ini,
                     const TypedConfigKey& key) {
    const char* value = ini.GetValue(key.section, key.key, nullptr);
    if (!value) return true;
    const std::string normalized = lowercase_ascii(value);
    return normalized == "true" || normalized == "false" ||
           normalized == "yes" || normalized == "no" ||
           normalized == "on" || normalized == "off" ||
           normalized == "1" || normalized == "0" ||
           normalized == "t" || normalized == "f" ||
           normalized == "y" || normalized == "n";
}

bool has_strict_int_list(const CSimpleIniA& ini,
                         const TypedConfigKey& key,
                         bool allow_empty) {
    const char* value = ini.GetValue(key.section, key.key, nullptr);
    if (!value || (allow_empty && *value == '\0')) return true;
    const std::vector<int> first_fallback{256};
    const std::vector<int> second_fallback{257};
    return parse_int_list(value, first_fallback) ==
           parse_int_list(value, second_fallback);
}

bool valid_disjoint_team_factions(const TeamFilterConfig& team_filter) {
    const auto valid_ids = [](const std::vector<int>& ids) {
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] < 0 ||
                std::find(ids.begin(), ids.begin() + i, ids[i]) != ids.begin() + i) {
                return false;
            }
        }
        return true;
    };
    return valid_ids(team_filter.ct_class_ids) &&
           valid_ids(team_filter.t_class_ids) &&
           std::none_of(team_filter.ct_class_ids.begin(),
                        team_filter.ct_class_ids.end(),
                        [&](int id) {
                            return std::find(team_filter.t_class_ids.begin(),
                                             team_filter.t_class_ids.end(),
                                             id) != team_filter.t_class_ids.end();
                        });
}

} // namespace

bool validate_typed_config_values(const CSimpleIniA& ini,
                                  std::string& error) {
    constexpr TypedConfigKey kIntegerKeys[]{
        {"movement", "jump_delay_ms"}, {"movement", "spin_duration_ms"},
        {"movement", "large_duration_ms"}, {"movement", "trigger_guard_ms"},
        {"movement", "large_ctrl_delay_ms"}, {"movement", "large_ctrl_hold_ms"},
        {"movement", "spin_virtual_key"}, {"movement", "large_virtual_key"},
        {"log", "ringbuf_capacity"},
        {"log", "file_max_size_mb"},
        {"log", "file_max_count"},
        {"detector", "device_id"},
        {"detector", "input_width"},
        {"detector", "input_height"},
        {"detector", "top_k"},
        {"capture", "adapter_index"},
        {"capture", "output_index"},
        {"capture", "udp_read_timeout_ms"},
        {"capture", "udp_disconnect_timeout_ms"},
        {"capture", "udp_source_width"},
        {"capture", "udp_source_height"},
        {"capture", "ndi_discovery_timeout_ms"},
        {"capture", "ndi_receive_timeout_ms"},
        {"capture", "ndi_disconnect_timeout_ms"},
        {"capture", "ndi_clock_sync_interval_ms"},
        {"capture", "ndi_clock_sync_timeout_ms"},
        {"capture", "ndi_clock_mapping_max_age_ms"},
        {"capture", "ndi_source_width"},
        {"capture", "ndi_source_height"},
        {"capture", "roi_width"},
        {"capture", "roi_height"},
        {"capture", "roi_x"},
        {"capture", "roi_y"},
        {"capture", "acquire_timeout_ms"},
        {"aim", "min_confirmed_hits"},
        {"aim", "max_lost_frames"},
        {"aim", "switch_confirm_frames"},
        {"aim", "switch_cooldown_frames"},
        {"mouse", "kmbox_port"},
        {"mouse", "kmbox_connect_timeout_ms"},
        {"mouse", "kmbox_command_timeout_ms"},
        {"mouse", "makcu_baud_rate"},
        {"mouse", "makcu_connect_timeout_ms"},
        {"mouse", "makcu_command_timeout_ms"},
        {"auto_stop", "activation_virtual_key"},
        {"auto_stop", "counter_hold_ms"}, {"auto_stop", "shot_after_release_ms"},
        {"auto_stop", "ak47_stable_speed"},
        {"auto_stop", "cycle_first_move_ms"}, {"auto_stop", "cycle_first_counter_ms"},
        {"auto_stop", "cycle_recovery_wait_ms"}, {"auto_stop", "cycle_a_recovery_wait_ms"},
        {"auto_stop", "cycle_d_recovery_wait_ms"}, {"auto_stop", "cycle_first_delay_ms"}, {"auto_stop", "cycle_move_ms"},
        {"auto_stop", "cycle_counter_ms"}, {"auto_stop", "cycle_delay_ms"},
        {"auto_stop", "cycle_a_first_move_ms"}, {"auto_stop", "cycle_a_first_counter_ms"},
        {"auto_stop", "cycle_a_first_delay_ms"}, {"auto_stop", "cycle_a_move_ms"},
        {"auto_stop", "cycle_a_counter_ms"}, {"auto_stop", "cycle_a_delay_ms"},
        {"auto_stop", "cycle_d_first_move_ms"}, {"auto_stop", "cycle_d_first_counter_ms"},
        {"auto_stop", "cycle_d_first_delay_ms"}, {"auto_stop", "cycle_d_move_ms"},
        {"auto_stop", "cycle_d_counter_ms"}, {"auto_stop", "cycle_d_delay_ms"},
        {"trigger", "hold_virtual_key"},
        {"trigger", "max_observation_age_ms"},
        {"recoil", "budget_window_ms"}, {"recoil", "max_observation_age_ms"}, {"recoil", "crouch_virtual_key"},
        {"gsi", "port"}, {"gsi", "ttl_ms"}, {"gsi", "request_timeout_ms"},
        {"keyboard", "aim_hold_virtual_key"},
        {"keyboard", "emergency_virtual_key"},
        {"keyboard", "runtime_toggle_virtual_key"},
        {"runtime", "profile_window"},
        {"ui", "width"},
        {"ui", "height"},
        {"ui", "movement_hud_x"},
        {"ui", "movement_hud_y"},
    };
    for (const auto& key : kIntegerKeys) {
        if (has_strict_integer(ini, key)) continue;
        set_error(error, "配置项 " + qualified_key(key) + " 类型非法");
        return false;
    }

    constexpr TypedConfigKey kNumberKeys[]{
        {"movement", "spin_angle_degrees"}, {"movement", "large_angle_degrees"},
        {"movement", "sensitivity"}, {"movement", "yaw_degrees_per_count"},
        {"detector", "conf_threshold"},
        {"detector", "nms_threshold"},
        {"aim", "high_confidence"},
        {"aim", "low_confidence"},
        {"aim", "min_iou"},
        {"aim", "max_center_distance"},
        {"aim", "switch_margin"},
        {"aim", "acquisition_range_percent"},
        {"aim", "body_aim_height_ratio"},
        {"aim", "body_aim_range_percent"},
        {"aim", "deadzone_pixels"},
        {"aim", "soft_zone_radius_percent"},
        {"aim", "soft_zone_min_strength"},
        {"aim", "smoothing"},
        {"aim", "counts_per_pixel_x"},
        {"aim", "counts_per_pixel_y"},
        {"aim", "plant_source_pixels_per_count_y"},
        {"aim", "max_counts_per_frame"},
        {"aim", "output_slew_counts_per_second"},
        {"aim", "target_transition_ms"},
        {"aim", "recoil_y_deadzone_pixels"},
        {"aim", "recoil_x_transfer_threshold_pixels"},
        {"aim", "recoil_x_transfer_max_counts_per_frame"},
        {"aim", "human_tempo_scale"},
        {"aim", "human_arc_strength"},
        {"aim", "human_micro_jitter_scale"},
        {"aim", "control_delay_ms"},
        {"aim", "max_delay_compensation_ms"},
        {"aim", "max_delay_compensation_percent"},
        {"aim", "max_prediction_lead_percent"},
        {"aim", "prediction_establishment_ms"},
        {"aim", "max_prediction_horizon_ms"},
        {"aim", "predicted_gain"},
        {"trigger", "general_width_percent"},
        {"trigger", "range_percent"},
        {"trigger", "general_height_percent"},
        {"trigger", "min_confidence"},
        // 兼容旧配置键名（TriggerConfig 内部字段保留给历史单测）
        {"trigger", "sniper_body_aim_height_ratio"},
        {"trigger", "lead_gate_ms"},
        {"grenade_alignment", "auto_walk_radius_units"},
        {"grenade_alignment", "max_error_px"},
        {"grenade_alignment", "comfort_error_px"},
        {"recoil", "sensitivity"}, {"recoil", "crouch_scale"},
    };
    for (const auto& key : kNumberKeys) {
        if (has_strict_number(ini, key)) continue;
        set_error(error, "配置项 " + qualified_key(key) + " 类型非法");
        return false;
    }

    constexpr TypedConfigKey kBoolKeys[]{
        {"runtime", "diagnostics_enabled"},
        {"runtime", "enable_performance_probes"},
        {"keyboard", "debug_test_enabled"},
        {"keyboard", "grenade_assist_enabled"},
        {"keyboard", "movement_assist_enabled"},
        {"log", "enable_console"},
        {"log", "enable_file"},
        {"log", "enable_debug_file"},
        {"log", "enable_ringbuf"},
        {"detector", "enable_fp16"},
        {"detector", "enable_trt_cuda_graph"},
        {"detector", "enable_gpu_preprocess"},
        {"capture", "enable_d3d11_cuda_interop"},
        {"capture", "enable_d3d11_directml_interop"},
        {"capture", "ndi_require_frame_metadata"},
        {"capture", "center_roi"},
        {"aim", "enable_delay_compensation"},
        {"aim", "enable_prediction"},
        {"movement", "enabled"}, {"movement", "wheel_down_positive"},
        {"movement", "spin_enabled"}, {"movement", "large_enabled"},
        {"movement", "large_ctrl_enabled"},
        {"auto_stop", "enabled"}, {"auto_stop", "cycle_enabled"},
        {"auto_stop", "use_counterpulse_timing"}, {"auto_stop", "experimental_hud_model"},
        {"auto_stop", "calibrated_speed_shadow"},
        {"auto_stop", "corrected_cycle_timing"},
        {"auto_stop", "cycle_use_direction_a"}, {"auto_stop", "cycle_use_direction_d"},
        {"trigger", "enabled"}, {"trigger", "fire_enabled"}, {"trigger", "require_stop"},
        {"trigger", "allow_estimated_stop"}, {"trigger", "random_timing_enabled"},
        {"trigger", "calibrated_speed_allow"},
        {"gsi", "enabled"},
        {"team_filter", "enabled"},
        {"grenade_alignment", "hf_consensus"},
        {"grenade_alignment", "auto_walk_enabled"},
        {"grenade_alignment", "relax_spawn_station_check"},
        {"radar", "enabled"},
        {"recoil", "enabled"}, {"recoil", "mixed_aim"}, {"recoil", "archive_enabled"}, {"recoil", "humanize_enabled"},
        {"recoil", "crouch_scale_enabled"},
        {"aim", "recoil_y_assist_enabled"},
        {"aim", "human_trajectory_enabled"},
        {"aim", "pistol_three_stage_reaim_enabled"},
        {"mouse", "allow_send_input"},
        {"ui", "enable_vsync"},
        {"ui", "open_detached_preview_on_start"},
        {"ui", "movement_hud_enabled"},
    };
    for (const auto& key : kBoolKeys) {
        if (has_strict_bool(ini, key)) continue;
        set_error(error, "配置项 " + qualified_key(key) + " 类型非法");
        return false;
    }

    const auto valid_enum = [&ini](
            const TypedConfigKey& key, auto first, auto second, auto parser) {
        const char* value = ini.GetValue(key.section, key.key, nullptr);
        return !value || parser(value, first) == parser(value, second);
    };
    const TypedConfigKey detector_backend{"detector", "backend"};
    const TypedConfigKey openvino_device{"detector", "openvino_device"};
    const TypedConfigKey output_format{"detector", "output_format"};
    const TypedConfigKey capture_backend{"capture", "backend"};
    const TypedConfigKey udp_layout{"capture", "udp_frame_layout"};
    const TypedConfigKey ndi_layout{"capture", "ndi_frame_layout"};
    const TypedConfigKey mouse_backend{"mouse", "backend"};
    const TypedConfigKey ui_theme{"ui", "theme"};
    if (!valid_enum(detector_backend, BackendType::CUDA, BackendType::CPU,
                    parse_backend)) {
        set_error(error, "配置项 detector.backend 类型非法");
        return false;
    }
    if (!valid_enum(openvino_device, OpenVinoDevice::GPU,
                    OpenVinoDevice::CPU, parse_openvino_device)) {
        set_error(error, "配置项 detector.openvino_device 类型非法");
        return false;
    }
    if (!valid_enum(output_format, OutputFormat::AUTO,
                    OutputFormat::CHANNEL_FIRST, parse_output_format)) {
        set_error(error, "配置项 detector.output_format 类型非法");
        return false;
    }
    if (!valid_enum(capture_backend, CaptureBackend::DESKTOP_DUPLICATION,
                    CaptureBackend::NDI, parse_capture_backend)) {
        set_error(error, "配置项 capture.backend 类型非法");
        return false;
    }
    if (!valid_enum(udp_layout, NetworkFrameLayout::FULL_FRAME_1_TO_1,
                    NetworkFrameLayout::FULL_FRAME_SCALED,
                    parse_network_frame_layout)) {
        set_error(error, "配置项 capture.udp_frame_layout 类型非法");
        return false;
    }
    if (!valid_enum(ndi_layout, NetworkFrameLayout::FULL_FRAME_1_TO_1,
                    NetworkFrameLayout::FULL_FRAME_SCALED,
                    parse_network_frame_layout)) {
        set_error(error, "配置项 capture.ndi_frame_layout 类型非法");
        return false;
    }
    if (!valid_enum(mouse_backend, MouseBackend::WIN32_SEND_INPUT,
                    MouseBackend::KMBOX_NET, parse_mouse_backend)) {
        set_error(error, "配置项 mouse.backend 类型非法");
        return false;
    }
    if (!valid_enum(ui_theme, UiTheme::LIGHT, UiTheme::DARK,
                    parse_ui_theme)) {
        set_error(error, "配置项 ui.theme 类型非法");
        return false;
    }

    constexpr TypedConfigKey kRequiredListKeys[]{
        {"aim", "person_class_ids"},
        {"aim", "head_class_ids"},
    };
    for (const auto& key : kRequiredListKeys) {
        if (has_strict_int_list(ini, key, false)) continue;
        set_error(error, "配置项 " + qualified_key(key) + " 类型非法");
        return false;
    }
    constexpr TypedConfigKey kOptionalListKeys[]{
        {"team_filter", "ct_class_ids"},
        {"team_filter", "t_class_ids"},
        {"auto_stop", "release_virtual_keys"},
        {"trigger", "general_class_ids"},
        {"keyboard", "aim_hold_virtual_keys"},
        {"keyboard", "emergency_virtual_keys"},
        {"keyboard", "runtime_toggle_virtual_keys"},
        {"keyboard", "debug_test_virtual_keys"},
        {"keyboard", "anomaly_mark_virtual_keys"},
        {"keyboard", "grenade_align_virtual_keys"},
        {"keyboard", "grenade_throw_virtual_keys"},
        {"keyboard", "grenade_cancel_virtual_keys"},
        {"keyboard", "movement_assist_virtual_keys"},
    };
    for (const auto& key : kOptionalListKeys) {
        if (has_strict_int_list(ini, key, true)) continue;
        set_error(error, "配置项 " + qualified_key(key) + " 类型非法");
        return false;
    }
    return true;
}

} // namespace config::detail

bool validate_app_config(const AppConfig& config,
                         std::string& error) noexcept {
    using namespace config::detail;
    try {
        constexpr int kMaxCaptureSourceDimension = 16384;
        constexpr int kMaxLogRingBufferCapacity = 65'536;
        constexpr int kMaxLogFileCount = 200'000;
        if (config.movement.enabled && !movement::valid_config(config.movement)) {
            error = "身法配置非法：检查模式、时长、角度、灵敏度与输入报告设置";
            return false;
        }
        if (config.detector.model_path.empty()) {
            error = "Detector 模型路径不能为空";
            return false;
        }
        const bool log_invalid =
            static_cast<int>(config.log.global_level) <
                static_cast<int>(LogLevel::TRACE) ||
            static_cast<int>(config.log.global_level) >
                static_cast<int>(LogLevel::OFF) ||
            (config.log.enable_ringbuf &&
             (config.log.ringbuf_capacity <= 0 ||
              config.log.ringbuf_capacity > kMaxLogRingBufferCapacity)) ||
            (config.log.enable_file &&
             (config.log.log_dir.empty() ||
              config.log.file_max_size_mb <= 0 ||
              config.log.file_max_count <= 0 ||
              config.log.file_max_count > kMaxLogFileCount)) ||
            (config.log.enable_debug_file && config.log.log_dir.empty());
        if (log_invalid) {
            error = "Log 配置非法";
            return false;
        }
        if (config.log.module_levels.size() > kMaxLogModuleOverrides) {
            error = "Log 模块等级数量超过上限";
            return false;
        }
        for (const auto& [module, level] : config.log.module_levels) {
            if (!valid_log_module_name(module) ||
                static_cast<int>(level) <
                    static_cast<int>(LogLevel::TRACE) ||
                static_cast<int>(level) >
                    static_cast<int>(LogLevel::OFF)) {
                error = "Log 模块等级配置非法";
                return false;
            }
        }
        const bool detector_backend_invalid =
            config.detector.backend != BackendType::CUDA &&
            config.detector.backend != BackendType::TENSORRT &&
            config.detector.backend != BackendType::DIRECTML &&
            config.detector.backend != BackendType::OPENVINO &&
            config.detector.backend != BackendType::CPU;
        const bool openvino_device_invalid =
            config.detector.openvino_device != OpenVinoDevice::GPU &&
            config.detector.openvino_device != OpenVinoDevice::CPU &&
            config.detector.openvino_device != OpenVinoDevice::NPU;
        const bool openvino_device_id_invalid =
            config.detector.backend == BackendType::OPENVINO &&
            config.detector.openvino_device != OpenVinoDevice::GPU &&
            config.detector.device_id != 0;
        if (detector_backend_invalid || openvino_device_invalid ||
            openvino_device_id_invalid || config.detector.device_id < 0 ||
            config.detector.input_width < 0 ||
            config.detector.input_height < 0 ||
            ((config.detector.input_width == 0) !=
             (config.detector.input_height == 0)) ||
            !finite_unit(config.detector.conf_threshold) ||
            !finite_unit(config.detector.nms_threshold) ||
            config.detector.top_k <= 0) {
            error = "Detector 配置非法";
            return false;
        }
        const auto valid_network_layout =
            [kMaxCaptureSourceDimension](NetworkFrameLayout layout,
                                         int source_width,
                                         int source_height,
                                         bool allow_missing_source) {
                if (layout == NetworkFrameLayout::FULL_FRAME_1_TO_1) {
                    return source_width == 0 && source_height == 0;
                }
                return (layout == NetworkFrameLayout::FULL_FRAME_SCALED ||
                        layout == NetworkFrameLayout::CENTER_CROP_1_TO_1) &&
                       ((allow_missing_source && source_width == 0 &&
                         source_height == 0) ||
                        (source_width > 0 && source_height > 0 &&
                         source_width <= kMaxCaptureSourceDimension &&
                         source_height <= kMaxCaptureSourceDimension));
            };
        const bool common_capture_invalid =
            (config.capture.backend != CaptureBackend::DESKTOP_DUPLICATION &&
             config.capture.backend != CaptureBackend::UDP_MJPEG &&
             config.capture.backend != CaptureBackend::XUDP_JPEG &&
             config.capture.backend != CaptureBackend::NDI) ||
            config.capture.roi_width <= 0 || config.capture.roi_height <= 0 ||
            (!config.capture.center_roi &&
             (config.capture.roi_x < 0 || config.capture.roi_y < 0)) ||
            config.capture.acquire_timeout_ms < 0;
        const bool desktop_invalid =
            config.capture.backend == CaptureBackend::DESKTOP_DUPLICATION &&
            (config.capture.adapter_index < 0 ||
             config.capture.output_index < 0);
        const bool udp_invalid =
            config.capture.backend == CaptureBackend::UDP_MJPEG &&
            (config.capture.udp_url.empty() ||
             config.capture.udp_read_timeout_ms <= 0 ||
             config.capture.udp_read_timeout_ms > 1000 ||
             config.capture.udp_disconnect_timeout_ms <
                 config.capture.udp_read_timeout_ms ||
             config.capture.udp_disconnect_timeout_ms > 60000 ||
             !valid_network_layout(config.capture.udp_frame_layout,
                                   config.capture.udp_source_width,
                                    config.capture.udp_source_height, false));
        const bool xudp_invalid =
            config.capture.backend == CaptureBackend::XUDP_JPEG &&
            (config.capture.udp_url.empty() ||
             config.capture.udp_read_timeout_ms <= 0 ||
             config.capture.udp_read_timeout_ms > 1000 ||
             config.capture.udp_disconnect_timeout_ms <
                 config.capture.udp_read_timeout_ms ||
             config.capture.udp_disconnect_timeout_ms > 60000 ||
             (!config.capture.ndi_clock_sync_url.empty() &&
              (config.capture.ndi_clock_sync_interval_ms < 50 ||
               config.capture.ndi_clock_sync_interval_ms > 10000 ||
               config.capture.ndi_clock_sync_timeout_ms < 10 ||
               config.capture.ndi_clock_sync_timeout_ms > 5000 ||
               config.capture.ndi_clock_mapping_max_age_ms <
                   config.capture.ndi_clock_sync_interval_ms ||
               config.capture.ndi_clock_mapping_max_age_ms > 60000)));
        const bool ndi_invalid =
            config.capture.backend == CaptureBackend::NDI &&
            (config.capture.ndi_source_name.empty() ||
             (!config.capture.ndi_source_address.empty() &&
              !capture::detail::is_ipv4_literal(
                  config.capture.ndi_source_address)) ||
             config.capture.ndi_discovery_timeout_ms <= 0 ||
             config.capture.ndi_discovery_timeout_ms > 60000 ||
             config.capture.ndi_receive_timeout_ms <= 0 ||
             config.capture.ndi_receive_timeout_ms > 1000 ||
             config.capture.ndi_disconnect_timeout_ms <
                 config.capture.ndi_receive_timeout_ms ||
             config.capture.ndi_disconnect_timeout_ms > 60000 ||
             (!config.capture.ndi_clock_sync_url.empty() &&
              (config.capture.ndi_clock_sync_interval_ms < 50 ||
               config.capture.ndi_clock_sync_interval_ms > 10000 ||
               config.capture.ndi_clock_sync_timeout_ms < 10 ||
               config.capture.ndi_clock_sync_timeout_ms > 5000 ||
               config.capture.ndi_clock_mapping_max_age_ms <
                   config.capture.ndi_clock_sync_interval_ms ||
               config.capture.ndi_clock_mapping_max_age_ms > 60000)) ||
             !valid_network_layout(config.capture.ndi_frame_layout,
                                   config.capture.ndi_source_width,
                                   config.capture.ndi_source_height,
                                   config.capture.ndi_require_frame_metadata));
        const bool d3d11_cuda_interop_invalid =
            config.capture.enable_d3d11_cuda_interop &&
            (config.capture.backend !=
                 CaptureBackend::DESKTOP_DUPLICATION ||
             config.detector.backend != BackendType::TENSORRT ||
             !config.detector.enable_trt_cuda_graph ||
             !config.detector.enable_gpu_preprocess ||
             (config.detector.input_width > 0 &&
              (config.detector.input_width != config.capture.roi_width ||
               config.detector.input_height != config.capture.roi_height)));
        const bool d3d11_directml_interop_invalid =
            config.capture.enable_d3d11_directml_interop &&
            (config.capture.backend !=
                 CaptureBackend::DESKTOP_DUPLICATION ||
             config.detector.backend != BackendType::DIRECTML ||
             (config.detector.input_width > 0 &&
              (config.detector.input_width != config.capture.roi_width ||
               config.detector.input_height != config.capture.roi_height)));
        const bool d3d11_interop_modes_conflict =
            config.capture.enable_d3d11_cuda_interop &&
            config.capture.enable_d3d11_directml_interop;
        if (common_capture_invalid || desktop_invalid || udp_invalid ||
            xudp_invalid || ndi_invalid || d3d11_cuda_interop_invalid ||
            d3d11_directml_interop_invalid ||
            d3d11_interop_modes_conflict) {
            error = "Capture 配置非法";
            return false;
        }
        if (!aim::detail::valid_aim_config(config.aim)) {
            error = "Aim 配置非法";
            return false;
        }
        const bool mouse_backend_invalid =
            config.mouse.backend != MouseBackend::WIN32_SEND_INPUT &&
            config.mouse.backend != MouseBackend::KMBOX_NET &&
            config.mouse.backend != MouseBackend::MAKCU;
        const bool kmbox_invalid =
            config.mouse.backend == MouseBackend::KMBOX_NET &&
            (!valid_ipv4_address(config.mouse.kmbox_ip) ||
             config.mouse.kmbox_port <= 0 ||
             config.mouse.kmbox_port > 65535 ||
             !valid_kmbox_uuid(config.mouse.kmbox_uuid) ||
             config.mouse.kmbox_connect_timeout_ms <= 0 ||
             config.mouse.kmbox_connect_timeout_ms > 10000 ||
             config.mouse.kmbox_command_timeout_ms <= 0 ||
             config.mouse.kmbox_command_timeout_ms > 1000);
        const bool makcu_invalid =
            config.mouse.backend == MouseBackend::MAKCU &&
            (!valid_makcu_port(config.mouse.makcu_port) ||
             config.mouse.makcu_baud_rate != 4000000 ||
             config.mouse.makcu_connect_timeout_ms <= 0 ||
             config.mouse.makcu_connect_timeout_ms > 10000 ||
             config.mouse.makcu_command_timeout_ms <= 0 ||
             config.mouse.makcu_command_timeout_ms > 1000);
        if (mouse_backend_invalid || kmbox_invalid || makcu_invalid) {
            error = "Mouse 配置非法";
            return false;
        }
        if (hotkey_config_conflicts(config)) {
            error = "快捷键非法或与其他已启用功能冲突"; return false;
        }
        const int stable = config.auto_stop.ak47_stable_speed;
        if (stable != 0 && (stable <= 5 || stable > weapon::accurate_speed("ak47") ||
            (config.auto_stop.enabled && (!config.auto_stop.experimental_hud_model ||
             !config.auto_stop.use_counterpulse_timing || !config.auto_stop.calibrated_speed_shadow ||
             (config.trigger.enabled && !config.trigger.require_stop))))) {
            error = "AK-47 横移标定须在 6 至武器精度参考上限之间，依赖 HUD 急停和速度影子；启用扳机时还须等待急停，标定提前释放的请求会在开火前复核速度。设为 0 恢复旧制动。";
            return false;
        }
        if (config.auto_stop.corrected_cycle_timing) {
            if (config.auto_stop.enabled &&
                (!config.auto_stop.cycle_enabled || !config.auto_stop.use_counterpulse_timing)) {
                error = "纠正时序循环须启用自动急停和移动点射循环";
                return false;
            }
            if (!valid_auto_stop_cycle_timing(config.auto_stop.cycle_timing) ||
                (config.auto_stop.cycle_use_direction_a && !valid_auto_stop_cycle_timing(config.auto_stop.cycle_timing_a)) ||
                (config.auto_stop.cycle_use_direction_d && !valid_auto_stop_cycle_timing(config.auto_stop.cycle_timing_d))) {
                error = "纠正时序各段须在允许毫秒范围内且启用方向的时序不能全零";
                return false;
            }
        }
        if (config.auto_stop.enabled) {
            if (config.auto_stop.counter_hold_ms < 1 || config.auto_stop.counter_hold_ms > 200 ||
                config.auto_stop.shot_after_release_ms < 0 || config.auto_stop.shot_after_release_ms > 200) {
                error = "H40急停反向保持须为1至200ms，释放后等待须为0至200ms"; return false;
            }
            std::array<bool, 256> release_keys{};
            for (const int key : config.auto_stop.release_virtual_keys) {
                if (key <= 0 || key > 255 || release_keys[key]) {
                    error = "急停释放键非法、重复、使用 WASD 或与允许键冲突";
                    return false;
                }
                release_keys[key] = true;
            }
            if (config.mouse.backend != MouseBackend::KMBOX_NET) {
                error = "自动急停仅支持 KMBOX NET 后端";
                return false;
            }
        }
        if (!std::isfinite(config.grenade_alignment.auto_walk_radius_units) ||
            config.grenade_alignment.auto_walk_radius_units < 0.0 ||
            config.grenade_alignment.auto_walk_radius_units > 2000.0) {
            error = "道具自动走位半径参数非法（允许范围 0 至 2000 单位）";
            return false;
        }
        if (!std::isfinite(config.grenade_alignment.max_error_px) ||
            config.grenade_alignment.max_error_px < 0.05 ||
            config.grenade_alignment.max_error_px > 5.0 ||
            !std::isfinite(config.grenade_alignment.comfort_error_px) ||
            config.grenade_alignment.comfort_error_px < 0.05 ||
            config.grenade_alignment.comfort_error_px > config.grenade_alignment.max_error_px) {
            error = "道具精对误差阈值非法（允许范围 0.05 至 5.0 像素，且 comfort_error_px <= max_error_px）";
            return false;
        }
        if (config.radar.enabled) {
            if (config.radar.cache_root.empty() || config.radar.cache_root.size() > 1024 ||
                config.radar.hud_fingerprint.empty() || config.radar.hud_fingerprint.size() > 256 ||
                !std::isfinite(config.radar.spawn_radius_units) ||
                config.radar.spawn_radius_units < 20 || config.radar.spawn_radius_units > 300 ||
                !std::isfinite(config.radar.spawn_margin_units) ||
                config.radar.spawn_margin_units < 0 || config.radar.spawn_margin_units > 200 ||
                !std::isfinite(config.radar.nearby_radius_units) ||
                config.radar.nearby_radius_units < 20 || config.radar.nearby_radius_units > 1000 ||
                config.radar.freezetime_delay_ms < 0 || config.radar.freezetime_delay_ms > 5000 ||
                config.radar.request_timeout_ms < 500 || config.radar.request_timeout_ms > 10000 ||
                config.radar.position_max_age_ms < 200 || config.radar.position_max_age_ms > 10000 ||
                !std::isfinite(config.radar.counts_per_degree) ||
                config.radar.counts_per_degree < 0 || config.radar.counts_per_degree > 1000 ||
                config.radar.coarse_max_steps < 1 || config.radar.coarse_max_steps > 24 ||
                !std::isfinite(config.radar.coarse_tolerance_deg) ||
                config.radar.coarse_tolerance_deg < 0.2 || config.radar.coarse_tolerance_deg > 10 ||
                config.radar.coarse_frame_timeout_ms < 50 || config.radar.coarse_frame_timeout_ms > 1000) {
                error = "雷达参数非法：检查缓存目录、半径、请求超时、粗转步数/容差/帧超时";
                return false;
            }
        }
        auto trigger_config = config.trigger;
        trigger_config.person_class_ids = config.aim.person_class_ids;
        trigger_config.head_class_ids = config.aim.head_class_ids;
        if (config.team_filter.enabled || valid_disjoint_team_factions(config.team_filter)) {
            trigger_config.ct_class_ids = config.team_filter.ct_class_ids;
            trigger_config.t_class_ids = config.team_filter.t_class_ids;
        }
        if (config.trigger.enabled && (!valid_trigger_config(trigger_config) ||
            config.mouse.backend != MouseBackend::KMBOX_NET || !config.gsi.enabled ||
            (config.trigger.require_stop && !config.auto_stop.enabled))) {
            error = "自动扳机参数、绑定键、后端、GSI或急停依赖非法";
            return false;
        }
        if (config.trigger.enabled && config.trigger.calibrated_speed_allow &&
            (!config.auto_stop.enabled || !config.auto_stop.experimental_hud_model ||
             !config.auto_stop.calibrated_speed_shadow)) {
            error = "P4-C 校准速度门禁需要启用HUD急停并开启速度影子";
            return false;
        }
        if (config.trigger.enabled && (config.trigger.fire_mode != TriggerFireMode::SINGLE ||
            config.trigger.fire_delay_ms != 0 || config.trigger.head_width_percent != 100.0f ||
            config.trigger.head_height_percent != 100.0f || config.trigger.body_width_percent != 100.0f ||
            config.trigger.body_height_percent != 100.0f)) {
            error = "生产自动扳机固定共享点射、无额外首发延迟和完整头身范围";
            return false;
        }
        if (config.auto_stop.enabled && config.auto_stop.cycle_enabled && (!config.trigger.enabled ||
            !config.trigger.fire_enabled || !config.trigger.require_stop || !config.trigger.allow_estimated_stop ||
            config.trigger.fire_mode != TriggerFireMode::SINGLE ||
            config.trigger.hold_virtual_key != config.auto_stop.activation_virtual_key ||
            !config.gsi.enabled)) {
            error = "移动点射循环需要急停与点射共用允许键、估计急停联动、GSI自动识别和共享武器资料";
            return false;
        }
        const auto& recoil = config.recoil;
        if (config.trigger.enabled && (config.weapon_timing_file.empty() || config.weapon_timing_file.size() > 1024)) {
            error = "武器点射资料路径非法"; return false;
        }
        if (config.trigger.enabled && (config.weapon_fire_intervals_file.empty() ||
            config.weapon_fire_intervals_file.size() > 1024)) {
            error = "武器发弹周期实测表路径非法"; return false;
        }
        if (config.auto_stop_cycle_file.size() > 1024) {
            error = "每武器急停循环时序资料路径非法"; return false;
        }
        if (!std::isfinite(recoil.crouch_scale) ||
            recoil.crouch_scale < kRecoilCrouchScaleMin ||
            recoil.crouch_scale > kRecoilCrouchScaleMax ||
            recoil.crouch_virtual_key < 1 || recoil.crouch_virtual_key > 254) {
            error = "压枪蹲姿缩放参数非法：crouch_scale 必须在 [0.50, 1.00] 且 crouch_virtual_key 在 [1, 254]";
            return false;
        }
        if (recoil.enabled && (recoil.budget_window_ms < 1 || recoil.budget_window_ms > 100 ||
            recoil.max_observation_age_ms < 1 || recoil.max_observation_age_ms > 500 || recoil.input_path != "kmbox_net" ||
            !std::isfinite(recoil.sensitivity) || recoil.sensitivity < 0 ||
            recoil.fire_mode != "automatic")) {
            error = "压枪参数非法：检查时间范围、kmbox_net输入路径、灵敏度和automatic模式"; return false;
        }
        if (recoil.enabled) {
            std::string missing;
            const auto require = [&missing](bool present, const char* label) {
                if (present) return;
                if (!missing.empty()) missing += "、";
                missing += label;
            };
            require(config.mouse.backend == MouseBackend::KMBOX_NET, "KMBOX NET后端");
            require(config.gsi.enabled, "启用GSI");
            require(recoil.sensitivity > 0, "游戏灵敏度");
            require(!recoil.profile_directory.empty(), "曲线目录");
            if (recoil.archive_enabled) {
                require(!recoil.archive_directory.empty() && recoil.archive_directory.size() <= 1024, "压枪归档目录");
            }
            if (!missing.empty()) {
                error = "压枪配置缺项：" + missing + "；校准配置见调试/弹道工具，连接见设置";
                return false;
            }
        }
        if (config.gsi.enabled && !weapon::valid_config(config.gsi)) {
            error = "GSI绑定地址、来源限制或接收参数非法"; return false;
        }
        const auto& team_filter = config.team_filter;
        if (team_filter.enabled && !valid_disjoint_team_factions(team_filter)) {
            error = "敌我筛选类别必须非负、无重复，CT与T不能重叠"; return false;
        }
        if (team_filter.enabled && (!config.gsi.enabled || team_filter.ct_class_ids.empty() || team_filter.t_class_ids.empty())) {
            error = "自动敌我筛选需要启用GSI并配置CT与T类别"; return false;
        }
        const bool physical_keyboard_invalid =
            config.mouse.allow_send_input &&
            (config.keyboard.aim_hold_virtual_keys.empty() ||
             config.keyboard.emergency_virtual_keys.empty());
        if (!valid_keyboard_config(config.keyboard) ||
            physical_keyboard_invalid ||
            config.runtime.profile_window < 64 ||
            config.runtime.profile_window > 4096 ||
            config.ui.width < kMinimumUiWidth ||
            config.ui.height < kMinimumUiHeight ||
            config.ui.movement_hud_x < -16384 ||
            config.ui.movement_hud_x > 16384 ||
            config.ui.movement_hud_y < -16384 ||
            config.ui.movement_hud_y > 16384 ||
            (config.ui.theme != UiTheme::LIGHT &&
             config.ui.theme != UiTheme::DARK)) {
            error = "Runtime、Keyboard 或 UI 配置非法";
            return false;
        }
        error.clear();
        return true;
    } catch (...) {
        set_error(error, "校验配置时发生未知异常");
        return false;
    }
}
