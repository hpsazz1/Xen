#include "config/config.h"
#include "config/hotkey_config_internal.h"
#include "weapon/weapon_catalog.h"
#include "weapon/weapon_movement.h"

#include "aim/aim_config_internal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <SimpleIni.h>

#ifdef ERROR
#undef ERROR
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t kMaxLogModuleOverrides = 64;
constexpr std::size_t kMaxLogModuleNameLength = 64;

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

// 仅用于构造一次完整配置；任一 setter 失败后不能发布缺项内容。
class ConfigIniWriter {
public:
    ConfigIniWriter() { ini_.SetUnicode(true); }

    void SetValue(const char* section, const char* key, const char* value) {
        if (result_ >= 0) result_ = ini_.SetValue(section, key, value);
    }

    void SetLongValue(const char* section, const char* key, long value) {
        if (result_ >= 0) result_ = ini_.SetLongValue(section, key, value);
    }

    void SetDoubleValue(const char* section, const char* key, double value) {
        if (result_ >= 0) result_ = ini_.SetDoubleValue(section, key, value);
    }

    void SetBoolValue(const char* section, const char* key, bool value) {
        if (result_ >= 0) result_ = ini_.SetBoolValue(section, key, value);
    }

    SI_Error Save(std::string& output, bool add_signature) const {
        return result_ < 0 ? result_ : ini_.Save(output, add_signature);
    }

private:
    CSimpleIniA ini_;
    SI_Error result_ = SI_OK;
};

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

void set_error(std::string& error, const std::string& value) noexcept {
    try {
        error = value;
    } catch (...) {
    }
}

class ScopedFileHandle {
public:
    ScopedFileHandle() = default;
    explicit ScopedFileHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedFileHandle() { close(); }

    ScopedFileHandle(const ScopedFileHandle&) = delete;
    ScopedFileHandle& operator=(const ScopedFileHandle&) = delete;

    ScopedFileHandle(ScopedFileHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}

    ScopedFileHandle& operator=(ScopedFileHandle&& other) noexcept {
        if (this == &other) return *this;
        close();
        handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return handle_ != INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

    bool close() noexcept {
        if (!valid()) return true;
        const HANDLE handle =
            std::exchange(handle_, INVALID_HANDLE_VALUE);
        return CloseHandle(handle) != FALSE;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class ScopedTemporaryPath {
public:
    explicit ScopedTemporaryPath(
            const std::filesystem::path& path) noexcept
        : path_(&path) {}

    ~ScopedTemporaryPath() {
        if (path_) DeleteFileW(path_->c_str());
    }

    ScopedTemporaryPath(const ScopedTemporaryPath&) = delete;
    ScopedTemporaryPath& operator=(const ScopedTemporaryPath&) = delete;

    void release() noexcept { path_ = nullptr; }

private:
    const std::filesystem::path* path_ = nullptr;
};

void set_file_error(std::string& error,
                    std::string_view operation,
                    const std::string& path,
                    DWORD win32_error) {
    set_error(error,
              std::string(operation) + ": " + path +
                  " (Win32=" + std::to_string(win32_error) + ")");
}

enum class ConfigWriteResult { Saved, AlreadyExists, Failed };

ConfigWriteResult save_config_file(const std::string& path,
                                   const AppConfig& config,
                                   std::string& error,
                                   bool replace_existing) noexcept;

ConfigWriteResult write_file_atomically(const std::string& path,
                                        const std::string& bytes,
                                        std::string& error,
                                        bool replace_existing) {
    const auto target_path = config_path_from_utf8(path);
    if (target_path.empty()) {
        set_error(error, "配置文件路径不能为空");
        return ConfigWriteResult::Failed;
    }

    // 临时文件名直接派生自目标路径，确保创建在同一目录和同一卷；
    // CREATE_NEW 让并发保存只会换一个候选名，不会复用残留文件。
    static std::atomic<unsigned long long> next_temporary_id{0};
    std::filesystem::path temporary_path;
    ScopedFileHandle temporary_file;
    DWORD create_error = ERROR_FILE_EXISTS;
    for (unsigned int attempt = 0; attempt < 128; ++attempt) {
        auto candidate = target_path;
        candidate +=
            ".tmp." + std::to_string(GetCurrentProcessId()) + "." +
            std::to_string(next_temporary_id.fetch_add(
                1, std::memory_order_relaxed));
        ScopedFileHandle candidate_file(CreateFileW(
            candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL, nullptr));
        if (candidate_file.valid()) {
            temporary_path = std::move(candidate);
            temporary_file = std::move(candidate_file);
            break;
        }

        create_error = GetLastError();
        if (create_error != ERROR_FILE_EXISTS &&
            create_error != ERROR_ALREADY_EXISTS) {
            set_file_error(
                error, "无法创建同目录配置临时文件", path, create_error);
            return ConfigWriteResult::Failed;
        }
    }
    if (!temporary_file.valid()) {
        set_file_error(
            error, "无法创建唯一配置临时文件", path, create_error);
        return ConfigWriteResult::Failed;
    }

    ScopedTemporaryPath cleanup(temporary_path);
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t remaining = bytes.size() - offset;
        const DWORD requested = static_cast<DWORD>((std::min)(
            remaining,
            static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written = 0;
        if (!WriteFile(temporary_file.get(), bytes.data() + offset,
                       requested, &written, nullptr) ||
            written == 0) {
            const DWORD write_error = GetLastError();
            temporary_file.close();
            set_file_error(
                error, "无法写入配置临时文件", path, write_error);
            return ConfigWriteResult::Failed;
        }
        offset += written;
    }

    if (!FlushFileBuffers(temporary_file.get())) {
        const DWORD flush_error = GetLastError();
        temporary_file.close();
        set_file_error(
            error, "无法刷新配置临时文件", path, flush_error);
        return ConfigWriteResult::Failed;
    }
    if (!temporary_file.close()) {
        const DWORD close_error = GetLastError();
        set_file_error(
            error, "无法关闭配置临时文件", path, close_error);
        return ConfigWriteResult::Failed;
    }

    // 同卷 MoveFileExW 是一次 rename；只有 rename 成功后旧目标才会
    // 被替换，失败路径仍由 cleanup 删除未发布的临时文件。
    if (!MoveFileExW(
            temporary_path.c_str(), target_path.c_str(),
            MOVEFILE_WRITE_THROUGH |
                (replace_existing ? MOVEFILE_REPLACE_EXISTING : 0))) {
        const DWORD replace_error = GetLastError();
        if (!replace_existing &&
            (replace_error == ERROR_FILE_EXISTS ||
             replace_error == ERROR_ALREADY_EXISTS)) {
            return ConfigWriteResult::AlreadyExists;
        }
        set_file_error(
            error, "无法原子替换配置文件", path, replace_error);
        return ConfigWriteResult::Failed;
    }

    cleanup.release();
    error.clear();
    return ConfigWriteResult::Saved;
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
        {"source_context", "port"}, {"source_context", "ttl_ms"},
        {"recoil", "budget_window_ms"}, {"recoil", "max_observation_age_ms"},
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
        {"aim", "max_counts_per_frame"},
        {"aim", "output_slew_counts_per_second"},
        {"aim", "control_delay_ms"},
        {"aim", "max_delay_compensation_ms"},
        {"aim", "max_delay_compensation_percent"},
        {"aim", "max_prediction_lead_percent"},
        {"aim", "predicted_gain"},
        {"trigger", "general_width_percent"},
        {"trigger", "range_percent"},
        {"trigger", "general_height_percent"},
        {"trigger", "min_confidence"}, {"recoil", "sensitivity"},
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
        {"source_context", "enabled"}, {"gsi", "enabled"},
        {"team_filter", "enabled"},
        {"recoil", "enabled"}, {"recoil", "mixed_aim"}, {"recoil", "archive_enabled"},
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

} // namespace

static bool valid_disjoint_team_factions(const TeamFilterConfig& team_filter) {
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

bool validate_app_config(const AppConfig& config,
                         std::string& error) noexcept {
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
             config.capture.udp_disconnect_timeout_ms > 60000);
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
        if (config::detail::hotkey_config_conflicts(config)) {
            error = "快捷键非法或与其他已启用功能冲突"; return false;
        }
        const int stable = config.auto_stop.ak47_stable_speed;
        if (stable != 0 && (stable <= 5 || stable > weapon::accurate_speed("ak47") ||
            !config.auto_stop.enabled || !config.auto_stop.experimental_hud_model ||
            !config.auto_stop.use_counterpulse_timing || !config.auto_stop.calibrated_speed_shadow ||
            (config.trigger.enabled && !config.trigger.require_stop))) {
            error = "AK-47 横移标定须在 6 至武器精度参考上限之间，依赖 HUD 急停和速度影子；启用扳机时还须等待急停，标定提前释放的请求会在开火前复核速度。设为 0 恢复旧制动。";
            return false;
        }
        if (config.auto_stop.corrected_cycle_timing) {
            if (!config.auto_stop.enabled || !config.auto_stop.cycle_enabled ||
                !config.auto_stop.use_counterpulse_timing) {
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
        if (config.source_context.enabled &&
            (config.source_context.ttl_ms < 20 || config.source_context.ttl_ms > 2000 ||
             config.source_context.host.empty() || config.source_context.port == 0 || config.source_context.process_name.empty())) {
            error = "源状态桥接参数不完整或有效期非法"; return false;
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

bool load_app_backend(const std::string& path, BackendType& backend,
                      std::string& error) noexcept {
    try {
        CSimpleIniA ini;
        ini.SetUnicode(true);
        const auto native_path = config_path_from_utf8(path);
        if (ini.LoadFile(native_path.c_str()) < 0) {
            error = "无法读取配置文件: " + path;
            return false;
        }
        const char* value = ini.GetValue("detector", "backend", nullptr);
        const auto candidate = value
            ? parse_backend(value, static_cast<BackendType>(-1))
            : AppConfig{}.detector.backend;
        if (candidate == static_cast<BackendType>(-1)) {
            error = "配置项 detector.backend 类型非法";
            return false;
        }
        backend = candidate;
        error.clear();
        return true;
    } catch (...) {
        set_error(error, "读取 Launcher 后端配置时发生未知异常");
        return false;
    }
}

bool load_app_config(const std::string& path,
                     AppConfig& config,
                     std::string& error) noexcept {
    try {
        CSimpleIniA ini;
        ini.SetUnicode(true);
        const auto native_path = config_path_from_utf8(path);
        const SI_Error result = ini.LoadFile(native_path.c_str());
        if (result < 0) {
            error = "无法读取配置文件: " + path;
            return false;
        }
        if (!validate_typed_config_values(ini, error)) return false;

        AppConfig candidate = config;
        // 身法缺节或缺键时恢复默认，避免旧配置意外沿用已开启状态。
        candidate.movement = {};
        auto& movement_config = candidate.movement;
        movement_config.enabled = ini.GetBoolValue("movement", "enabled", false);
        movement_config.wheel_down_positive = ini.GetBoolValue("movement", "wheel_down_positive", movement_config.wheel_down_positive);
        if (!ini.GetValue("movement", "spin_enabled", nullptr) &&
            !ini.GetValue("movement", "large_enabled", nullptr)) {
            const auto old_mode = lowercase_ascii(ini.GetValue("movement", "mode", "spin"));
            if (old_mode != "spin" && old_mode != "large_jump") {
                error = "配置项 movement.mode 非法"; return false;
            }
            movement_config.spin_enabled = old_mode == "spin";
            movement_config.large_enabled = old_mode == "large_jump";
            // 旧单项均使用下滚轮，迁移时保留原触发方向。
            if (ini.GetValue("movement", "mode", nullptr)) {
                if (old_mode == "large_jump") movement_config.large_trigger = movement::Trigger::WHEEL_DOWN;
                else movement_config.spin_trigger = movement::Trigger::WHEEL_DOWN;
            }
        } else {
            movement_config.spin_enabled = ini.GetBoolValue("movement", "spin_enabled", true);
            movement_config.large_enabled = ini.GetBoolValue("movement", "large_enabled", false);
        }
        movement_config.large_ctrl_enabled = ini.GetBoolValue("movement", "large_ctrl_enabled", movement_config.large_ctrl_enabled);
        const auto read_trigger = [&](const char* key, movement::Trigger& value) {
            const char* raw = ini.GetValue("movement", key, nullptr);
            if (!raw) return true;
            const auto text = lowercase_ascii(raw);
            if (text == "wheel_down") value = movement::Trigger::WHEEL_DOWN;
            else if (text == "wheel_up") value = movement::Trigger::WHEEL_UP;
            else if (text == "key") value = movement::Trigger::KEY;
            else { error = std::string("配置项 movement.") + key + " 非法"; return false; }
            return true;
        };
        if (!read_trigger("spin_trigger", movement_config.spin_trigger) ||
            !read_trigger("large_trigger", movement_config.large_trigger)) return false;
        const auto report_mode = lowercase_ascii(ini.GetValue("movement", "report_mode", "cumulative"));
        if (report_mode == "cumulative") movement_config.report_mode = movement::ReportMode::CUMULATIVE;
        else if (report_mode == "relative") movement_config.report_mode = movement::ReportMode::RELATIVE_DELTA;
        else { error = "配置项 movement.report_mode 非法"; return false; }
#define READ_MOVEMENT_INT(name) movement_config.name = static_cast<int>(ini.GetLongValue("movement", #name, movement_config.name))
#define READ_MOVEMENT_NUMBER(name) movement_config.name = ini.GetDoubleValue("movement", #name, movement_config.name)
        READ_MOVEMENT_INT(jump_delay_ms);
        READ_MOVEMENT_INT(trigger_guard_ms);
        READ_MOVEMENT_INT(spin_virtual_key);
        READ_MOVEMENT_INT(large_virtual_key);
        READ_MOVEMENT_INT(spin_duration_ms);
        READ_MOVEMENT_INT(large_duration_ms);
        READ_MOVEMENT_INT(large_ctrl_delay_ms);
        READ_MOVEMENT_INT(large_ctrl_hold_ms);
        READ_MOVEMENT_NUMBER(spin_angle_degrees);
        READ_MOVEMENT_NUMBER(large_angle_degrees);
        READ_MOVEMENT_NUMBER(sensitivity);
        READ_MOVEMENT_NUMBER(yaw_degrees_per_count);
#undef READ_MOVEMENT_INT
#undef READ_MOVEMENT_NUMBER
        // 旧配置无独立节时必须关闭，不能继承调用方已经开启的状态。
        candidate.auto_stop.enabled = ini.GetBoolValue("auto_stop", "enabled", false);
        candidate.auto_stop.cycle_enabled = ini.GetBoolValue("auto_stop", "cycle_enabled", false);
        // 缺键迁移到生产默认；保留显式H40选择，不继承调用方残留策略。
        candidate.auto_stop.experimental_hud_model = ini.GetBoolValue(
            "auto_stop", "experimental_hud_model", AppConfig{}.auto_stop.experimental_hud_model);
        candidate.auto_stop.calibrated_speed_shadow = ini.GetBoolValue(
            "auto_stop", "calibrated_speed_shadow", AppConfig{}.auto_stop.calibrated_speed_shadow);
        // 旧开关已弃用；上方仍严格校验旧键，所有合法配置统一迁移到正式时序。
        candidate.auto_stop.use_counterpulse_timing = true;
        candidate.auto_stop.ak47_stable_speed = static_cast<int>(
            ini.GetLongValue("auto_stop", "ak47_stable_speed", 0));
        candidate.auto_stop.corrected_cycle_timing = ini.GetBoolValue(
            "auto_stop", "corrected_cycle_timing", AppConfig{}.auto_stop.corrected_cycle_timing);
        candidate.auto_stop.cycle_use_direction_a = ini.GetBoolValue(
            "auto_stop", "cycle_use_direction_a", false);
        candidate.auto_stop.cycle_use_direction_d = ini.GetBoolValue(
            "auto_stop", "cycle_use_direction_d", false);
        const auto read_cycle_timing = [&](const std::string& prefix, AutoStopCycleTiming& timing) {
            const auto read = [&](const char* suffix) {
                const auto key = prefix + suffix;
                if (ini.GetValue("auto_stop", key.c_str(), nullptr))
                    return static_cast<int>(ini.GetLongValue("auto_stop", key.c_str(), 0));
                // 兼容早期候选重复写入的 cycle_ 前缀。
                if (std::string_view(suffix) == "move_ms" || std::string_view(suffix) == "counter_ms" ||
                    std::string_view(suffix) == "delay_ms")
                    return static_cast<int>(ini.GetLongValue("auto_stop", (prefix + "cycle_" + suffix).c_str(), 0));
                return 0;
            };
            timing.first_move_ms = read("first_move_ms");
            timing.first_counter_ms = read("first_counter_ms");
            timing.first_delay_ms = read("first_delay_ms");
            timing.cycle_move_ms = read("move_ms");
            timing.cycle_counter_ms = read("counter_ms");
            timing.recovery_wait_ms = read("recovery_wait_ms");
            timing.cycle_delay_ms = read("delay_ms");
        };
        read_cycle_timing("cycle_", candidate.auto_stop.cycle_timing);
        read_cycle_timing("cycle_a_", candidate.auto_stop.cycle_timing_a);
        read_cycle_timing("cycle_d_", candidate.auto_stop.cycle_timing_d);
        candidate.auto_stop.counter_hold_ms = static_cast<int>(ini.GetLongValue("auto_stop", "counter_hold_ms", 40));
        candidate.auto_stop.shot_after_release_ms = static_cast<int>(ini.GetLongValue("auto_stop", "shot_after_release_ms", 18));
        candidate.auto_stop.activation_virtual_key = static_cast<int>(
            ini.GetLongValue("auto_stop", "activation_virtual_key", 0));
        const char* release_keys = ini.GetValue("auto_stop", "release_virtual_keys", nullptr);
        candidate.auto_stop.release_virtual_keys = release_keys
            ? parse_int_list(release_keys, {}) : AutoStopConfig{}.release_virtual_keys;
        candidate.recoil = {}; candidate.gsi = {};
        candidate.team_filter = {};
        candidate.team_filter.enabled = ini.GetBoolValue("team_filter", "enabled", false);
        if (const auto* ids = ini.GetValue("team_filter", "ct_class_ids"))
            candidate.team_filter.ct_class_ids = parse_int_list(ids, {});
        if (const auto* ids = ini.GetValue("team_filter", "t_class_ids"))
            candidate.team_filter.t_class_ids = parse_int_list(ids, {});
        candidate.weapon_timing_file = ini.GetValue("weapon_timing", "file", "cache/recoil/weapon-timing.json");
        candidate.weapon_fire_intervals_file = ini.GetValue("weapon_timing", "fire_intervals_file",
            AppConfig{}.weapon_fire_intervals_file.c_str());
        candidate.auto_stop_cycle_file = ini.GetValue("auto_stop", "cycle_profiles_file", "");
        candidate.grenade_alignment = {};
        candidate.grenade_alignment.hf_consensus =
            ini.GetBoolValue("grenade_alignment", "hf_consensus", true);
        candidate.grenade_alignment.max_error_px =
            ini.GetDoubleValue("grenade_alignment", "max_error_px", candidate.grenade_alignment.max_error_px);
        candidate.grenade_alignment.comfort_error_px =
            ini.GetDoubleValue("grenade_alignment", "comfort_error_px", candidate.grenade_alignment.comfort_error_px);
        candidate.radar = {};
        candidate.radar.enabled = ini.GetBoolValue("radar", "enabled", false);
        candidate.radar.cache_root = ini.GetValue("radar", "cache_root", "cache/radar");
        candidate.radar.hud_fingerprint = ini.GetValue("radar", "hud_fingerprint",
            candidate.radar.hud_fingerprint.c_str());
        candidate.radar.spawn_radius_units =
            ini.GetDoubleValue("radar", "spawn_radius_units", candidate.radar.spawn_radius_units);
        candidate.radar.spawn_margin_units =
            ini.GetDoubleValue("radar", "spawn_margin_units", candidate.radar.spawn_margin_units);
        candidate.radar.nearby_radius_units =
            ini.GetDoubleValue("radar", "nearby_radius_units", candidate.radar.nearby_radius_units);
        candidate.radar.freezetime_delay_ms =
            static_cast<int>(ini.GetLongValue("radar", "freezetime_delay_ms", candidate.radar.freezetime_delay_ms));
        candidate.radar.request_timeout_ms =
            static_cast<int>(ini.GetLongValue("radar", "request_timeout_ms", candidate.radar.request_timeout_ms));
        candidate.radar.position_max_age_ms =
            static_cast<int>(ini.GetLongValue("radar", "position_max_age_ms", candidate.radar.position_max_age_ms));
        candidate.radar.counts_per_degree =
            ini.GetDoubleValue("radar", "counts_per_degree", candidate.radar.counts_per_degree);
        candidate.radar.coarse_max_steps =
            static_cast<int>(ini.GetLongValue("radar", "coarse_max_steps", candidate.radar.coarse_max_steps));
        candidate.radar.coarse_tolerance_deg =
            ini.GetDoubleValue("radar", "coarse_tolerance_deg", candidate.radar.coarse_tolerance_deg);
        candidate.radar.coarse_frame_timeout_ms =
            static_cast<int>(ini.GetLongValue("radar", "coarse_frame_timeout_ms", candidate.radar.coarse_frame_timeout_ms));
        candidate.gsi.request_timeout_ms = static_cast<int>(ini.GetLongValue("gsi", "request_timeout_ms", 1000));
        candidate.recoil.max_observation_age_ms = static_cast<int>(ini.GetLongValue("recoil", "max_observation_age_ms", 50));
        candidate.recoil.input_path = "kmbox_net";
        // 额外许可仅供独立校准链使用，普通配置不继承旧键值。
        candidate.recoil.hold_virtual_key = 0;
        candidate.recoil.budget_window_ms = static_cast<decltype(candidate.recoil.budget_window_ms)>(ini.GetLongValue("recoil", "budget_window_ms", candidate.recoil.budget_window_ms));
        candidate.gsi.ttl_ms = static_cast<decltype(candidate.gsi.ttl_ms)>(ini.GetLongValue("gsi", "ttl_ms", candidate.gsi.ttl_ms));
        candidate.recoil.enabled = static_cast<decltype(candidate.recoil.enabled)>(ini.GetBoolValue("recoil", "enabled", candidate.recoil.enabled));
        candidate.recoil.mixed_aim = static_cast<decltype(candidate.recoil.mixed_aim)>(ini.GetBoolValue("recoil", "mixed_aim", candidate.recoil.mixed_aim));
        candidate.recoil.archive_enabled = ini.GetBoolValue("recoil", "archive_enabled", candidate.recoil.archive_enabled);
        candidate.recoil.archive_directory = ini.GetValue("recoil", "archive_directory", candidate.recoil.archive_directory.c_str());
        candidate.gsi.enabled = static_cast<decltype(candidate.gsi.enabled)>(ini.GetBoolValue("gsi", "enabled", candidate.gsi.enabled));
        candidate.recoil.profile_directory = ini.GetValue("recoil", "profile_directory", candidate.recoil.profile_directory.c_str());
        candidate.recoil.game_build = ini.GetValue("recoil", "game_build", candidate.recoil.game_build.c_str());
        candidate.recoil.conditions = ini.GetValue("recoil", "conditions", candidate.recoil.conditions.c_str());
        candidate.recoil.fire_mode = ini.GetValue("recoil", "fire_mode", candidate.recoil.fire_mode.c_str());
        candidate.gsi.bind_address = ini.GetValue("gsi", "bind_address", candidate.gsi.bind_address.c_str());
        candidate.gsi.allowed_peer_ipv4 = ini.GetValue("gsi", "allowed_peer_ipv4", candidate.gsi.allowed_peer_ipv4.c_str());
        const auto gsi_port = ini.GetLongValue("gsi", "port", 5013);
        if (gsi_port < 1 || gsi_port > 65535) { error = "GSI端口非法"; return false; }
        candidate.gsi.port = static_cast<std::uint16_t>(gsi_port);
        candidate.recoil.sensitivity = ini.GetDoubleValue("recoil", "sensitivity", 0);
        candidate.source_context = {};
        candidate.source_context.enabled = ini.GetBoolValue("source_context", "enabled", false);
        candidate.source_context.host = ini.GetValue("source_context", "host", "");
        const auto context_port = ini.GetLongValue("source_context", "port", 0);
        if (context_port < 0 || context_port > 65535) { error = "源状态端口非法"; return false; }
        candidate.source_context.port = static_cast<std::uint16_t>(context_port);
        candidate.source_context.process_name = ini.GetValue("source_context", "process_name", "");
        candidate.source_context.ttl_ms = static_cast<int>(ini.GetLongValue("source_context", "ttl_ms", 200));
        // 旧首发延迟、独立节奏与头身缩放不再覆盖统一生产契约。
        candidate.trigger = AppConfig{}.trigger;
        candidate.trigger.range_percent = static_cast<float>(ini.GetDoubleValue("trigger", "range_percent", candidate.trigger.range_percent));
        candidate.trigger.general_class_ids = parse_int_list(ini.GetValue("trigger", "general_class_ids"), {});
        candidate.trigger.enabled = ini.GetBoolValue("trigger", "enabled", false);
        candidate.trigger.fire_enabled = ini.GetBoolValue("trigger", "fire_enabled", true);
        candidate.trigger.random_timing_enabled = ini.GetBoolValue("trigger", "random_timing_enabled", false);
        candidate.trigger.require_stop = ini.GetBoolValue("trigger", "require_stop", false);
        candidate.trigger.allow_estimated_stop = ini.GetBoolValue("trigger", "allow_estimated_stop", false);
        candidate.trigger.calibrated_speed_allow = ini.GetBoolValue(
            "trigger", "calibrated_speed_allow", false);
        // 生产没有严格停稳观察来源；旧联动配置统一使用移动急停完成策略。
        if (candidate.trigger.require_stop) candidate.trigger.allow_estimated_stop = true;
        candidate.trigger.hold_virtual_key = static_cast<int>(ini.GetLongValue("trigger", "hold_virtual_key", candidate.trigger.hold_virtual_key));
        candidate.trigger.max_observation_age_ms = static_cast<int>(ini.GetLongValue("trigger", "max_observation_age_ms", candidate.trigger.max_observation_age_ms));
        candidate.trigger.general_width_percent = static_cast<float>(ini.GetDoubleValue("trigger", "general_width_percent", candidate.trigger.general_width_percent));
        candidate.trigger.general_height_percent = static_cast<float>(ini.GetDoubleValue("trigger", "general_height_percent", candidate.trigger.general_height_percent));
        candidate.trigger.min_confidence = static_cast<float>(ini.GetDoubleValue("trigger", "min_confidence", candidate.trigger.min_confidence));
        const char* configured_log_level = ini.GetValue(
            "log", "global_level", nullptr);
        if (!parse_log_level(configured_log_level,
                             candidate.log.global_level)) {
            error = "Log global_level 配置非法";
            return false;
        }
        candidate.log.enable_console = ini.GetBoolValue(
            "log", "enable_console", candidate.log.enable_console);
        candidate.log.enable_file = ini.GetBoolValue(
            "log", "enable_file", candidate.log.enable_file);
        candidate.log.enable_debug_file = ini.GetBoolValue(
            "log", "enable_debug_file", candidate.log.enable_debug_file);
        candidate.log.enable_ringbuf = ini.GetBoolValue(
            "log", "enable_ringbuf", candidate.log.enable_ringbuf);
        candidate.log.ringbuf_capacity = static_cast<int>(ini.GetLongValue(
            "log", "ringbuf_capacity", candidate.log.ringbuf_capacity));
        candidate.log.log_dir = ini.GetValue(
            "log", "log_dir", candidate.log.log_dir.c_str());
        candidate.log.file_max_size_mb = static_cast<int>(ini.GetLongValue(
            "log", "file_max_size_mb", candidate.log.file_max_size_mb));
        candidate.log.file_max_count = static_cast<int>(ini.GetLongValue(
            "log", "file_max_count", candidate.log.file_max_count));
        CSimpleIniA::TNamesDepend log_module_keys;
        if (ini.GetAllKeys("log_modules", log_module_keys)) {
            candidate.log.module_levels.clear();
            for (const auto& key : log_module_keys) {
                const std::string module = lowercase_ascii(
                    key.pItem ? key.pItem : "");
                LogLevel module_level = LogLevel::INFO;
                const char* configured_level = key.pItem
                    ? ini.GetValue("log_modules", key.pItem, nullptr)
                    : nullptr;
                if (!valid_log_module_name(module) || !configured_level ||
                    !parse_log_level(configured_level, module_level) ||
                    !candidate.log.module_levels.emplace(
                        module, module_level).second) {
                    error = "Log 模块等级配置非法: " + module;
                    return false;
                }
            }
        }

        candidate.detector.model_path =
            ini.GetValue("detector", "model_path",
                         candidate.detector.model_path.c_str());
        candidate.detector.backend = parse_backend(
            ini.GetValue("detector", "backend"),
            candidate.detector.backend);
        candidate.detector.device_id = static_cast<int>(ini.GetLongValue(
            "detector", "device_id", candidate.detector.device_id));
        candidate.detector.openvino_device = parse_openvino_device(
            ini.GetValue("detector", "openvino_device"),
            candidate.detector.openvino_device);
        candidate.detector.input_width = static_cast<int>(ini.GetLongValue(
            "detector", "input_width", candidate.detector.input_width));
        candidate.detector.input_height = static_cast<int>(ini.GetLongValue(
            "detector", "input_height", candidate.detector.input_height));
        candidate.detector.conf_threshold = static_cast<float>(ini.GetDoubleValue(
            "detector", "conf_threshold", candidate.detector.conf_threshold));
        candidate.detector.nms_threshold = static_cast<float>(ini.GetDoubleValue(
            "detector", "nms_threshold", candidate.detector.nms_threshold));
        candidate.detector.top_k = static_cast<int>(ini.GetLongValue(
            "detector", "top_k", candidate.detector.top_k));
        candidate.detector.output_format = parse_output_format(
            ini.GetValue("detector", "output_format"),
            candidate.detector.output_format);
        candidate.detector.enable_fp16 = ini.GetBoolValue(
            "detector", "enable_fp16", candidate.detector.enable_fp16);
        candidate.detector.enable_trt_cuda_graph = ini.GetBoolValue(
            "detector", "enable_trt_cuda_graph",
            candidate.detector.enable_trt_cuda_graph);
        candidate.detector.enable_gpu_preprocess = ini.GetBoolValue(
            "detector", "enable_gpu_preprocess",
            candidate.detector.enable_gpu_preprocess);
        candidate.detector.trt_cache_path = ini.GetValue(
            "detector", "trt_cache_path",
            candidate.detector.trt_cache_path.c_str());

        candidate.capture.backend = parse_capture_backend(
            ini.GetValue("capture", "backend"),
            candidate.capture.backend);
        candidate.capture.adapter_index = static_cast<int>(ini.GetLongValue(
            "capture", "adapter_index", candidate.capture.adapter_index));
        candidate.capture.output_index = static_cast<int>(ini.GetLongValue(
            "capture", "output_index", candidate.capture.output_index));
        candidate.capture.enable_d3d11_cuda_interop = ini.GetBoolValue(
            "capture", "enable_d3d11_cuda_interop",
            candidate.capture.enable_d3d11_cuda_interop);
        candidate.capture.enable_d3d11_directml_interop =
            ini.GetBoolValue(
                "capture", "enable_d3d11_directml_interop",
                candidate.capture.enable_d3d11_directml_interop);
        candidate.capture.udp_url = ini.GetValue(
            "capture", "udp_url", candidate.capture.udp_url.c_str());
        candidate.capture.udp_read_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "udp_read_timeout_ms",
                             candidate.capture.udp_read_timeout_ms));
        candidate.capture.udp_disconnect_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "udp_disconnect_timeout_ms",
                             candidate.capture.udp_disconnect_timeout_ms));
        candidate.capture.udp_frame_layout = parse_network_frame_layout(
            ini.GetValue("capture", "udp_frame_layout"),
            candidate.capture.udp_frame_layout);
        candidate.capture.udp_source_width = static_cast<int>(
            ini.GetLongValue("capture", "udp_source_width",
                             candidate.capture.udp_source_width));
        candidate.capture.udp_source_height = static_cast<int>(
            ini.GetLongValue("capture", "udp_source_height",
                             candidate.capture.udp_source_height));
        candidate.capture.ndi_source_name = ini.GetValue(
            "capture", "ndi_source_name",
            candidate.capture.ndi_source_name.c_str());
        candidate.capture.ndi_source_address = ini.GetValue(
            "capture", "ndi_source_address",
            candidate.capture.ndi_source_address.c_str());
        candidate.capture.ndi_discovery_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_discovery_timeout_ms",
                             candidate.capture.ndi_discovery_timeout_ms));
        candidate.capture.ndi_receive_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_receive_timeout_ms",
                             candidate.capture.ndi_receive_timeout_ms));
        candidate.capture.ndi_disconnect_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_disconnect_timeout_ms",
                             candidate.capture.ndi_disconnect_timeout_ms));
        candidate.capture.ndi_clock_sync_url = ini.GetValue(
            "capture", "ndi_clock_sync_url",
            candidate.capture.ndi_clock_sync_url.c_str());
        candidate.capture.ndi_clock_sync_interval_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_clock_sync_interval_ms",
                             candidate.capture.ndi_clock_sync_interval_ms));
        candidate.capture.ndi_clock_sync_timeout_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_clock_sync_timeout_ms",
                             candidate.capture.ndi_clock_sync_timeout_ms));
        candidate.capture.ndi_clock_mapping_max_age_ms = static_cast<int>(
            ini.GetLongValue("capture", "ndi_clock_mapping_max_age_ms",
                             candidate.capture.ndi_clock_mapping_max_age_ms));
        candidate.capture.ndi_frame_layout = parse_network_frame_layout(
            ini.GetValue("capture", "ndi_frame_layout"),
            candidate.capture.ndi_frame_layout);
        candidate.capture.ndi_source_width = static_cast<int>(
            ini.GetLongValue("capture", "ndi_source_width",
                             candidate.capture.ndi_source_width));
        candidate.capture.ndi_source_height = static_cast<int>(
            ini.GetLongValue("capture", "ndi_source_height",
                             candidate.capture.ndi_source_height));
        candidate.capture.ndi_require_frame_metadata = ini.GetBoolValue(
            "capture", "ndi_require_frame_metadata",
            candidate.capture.ndi_require_frame_metadata);
        candidate.capture.roi_width = static_cast<int>(ini.GetLongValue(
            "capture", "roi_width", candidate.capture.roi_width));
        candidate.capture.roi_height = static_cast<int>(ini.GetLongValue(
            "capture", "roi_height", candidate.capture.roi_height));
        candidate.capture.center_roi = ini.GetBoolValue(
            "capture", "center_roi", candidate.capture.center_roi);
        candidate.capture.roi_x = static_cast<int>(ini.GetLongValue(
            "capture", "roi_x", candidate.capture.roi_x));
        candidate.capture.roi_y = static_cast<int>(ini.GetLongValue(
            "capture", "roi_y", candidate.capture.roi_y));
        candidate.capture.acquire_timeout_ms = static_cast<int>(ini.GetLongValue(
            "capture", "acquire_timeout_ms",
            candidate.capture.acquire_timeout_ms));

        candidate.aim.person_class_ids = parse_int_list(
            ini.GetValue("aim", "person_class_ids"),
            candidate.aim.person_class_ids);
        candidate.aim.head_class_ids = parse_int_list(
            ini.GetValue("aim", "head_class_ids"),
            candidate.aim.head_class_ids);
#define XEN_READ_AIM_FLOAT(name) \
        candidate.aim.name = static_cast<float>(ini.GetDoubleValue( \
            "aim", #name, candidate.aim.name))
#define XEN_READ_AIM_INT(name) \
        candidate.aim.name = static_cast<int>(ini.GetLongValue( \
            "aim", #name, candidate.aim.name))
        XEN_READ_AIM_FLOAT(high_confidence);
        XEN_READ_AIM_FLOAT(low_confidence);
        XEN_READ_AIM_INT(min_confirmed_hits);
        XEN_READ_AIM_INT(max_lost_frames);
        XEN_READ_AIM_FLOAT(min_iou);
        XEN_READ_AIM_FLOAT(max_center_distance);
        XEN_READ_AIM_FLOAT(switch_margin);
        XEN_READ_AIM_INT(switch_confirm_frames);
        XEN_READ_AIM_INT(switch_cooldown_frames);
        XEN_READ_AIM_FLOAT(acquisition_range_percent);
        XEN_READ_AIM_FLOAT(body_aim_height_ratio);
        XEN_READ_AIM_FLOAT(body_aim_range_percent);
        XEN_READ_AIM_FLOAT(deadzone_pixels);
        // 旧配置缺键时恢复兼容默认值，不继承上次加载的软化区设置。
        candidate.aim.soft_zone_radius_percent = static_cast<float>(ini.GetDoubleValue(
            "aim", "soft_zone_radius_percent", AimConfig{}.soft_zone_radius_percent));
        candidate.aim.soft_zone_min_strength = static_cast<float>(ini.GetDoubleValue(
            "aim", "soft_zone_min_strength", AimConfig{}.soft_zone_min_strength));
        XEN_READ_AIM_FLOAT(smoothing);
        XEN_READ_AIM_FLOAT(counts_per_pixel_x);
        XEN_READ_AIM_FLOAT(counts_per_pixel_y);
        XEN_READ_AIM_FLOAT(max_counts_per_frame);
        // 旧配置缺键时保持关闭，不继承上次加载的斜坡设置。
        candidate.aim.output_slew_counts_per_second = static_cast<float>(ini.GetDoubleValue(
            "aim", "output_slew_counts_per_second",
            AimConfig{}.output_slew_counts_per_second));
        candidate.aim.enable_delay_compensation = ini.GetBoolValue(
            "aim", "enable_delay_compensation",
            candidate.aim.enable_delay_compensation);
        XEN_READ_AIM_FLOAT(control_delay_ms);
        XEN_READ_AIM_FLOAT(max_delay_compensation_ms);
        XEN_READ_AIM_FLOAT(max_delay_compensation_percent);
        candidate.aim.enable_prediction = ini.GetBoolValue(
            "aim", "enable_prediction",
            candidate.aim.enable_prediction);
        XEN_READ_AIM_FLOAT(max_prediction_lead_percent);
        XEN_READ_AIM_FLOAT(predicted_gain);
#undef XEN_READ_AIM_FLOAT
#undef XEN_READ_AIM_INT

        candidate.mouse.backend = parse_mouse_backend(
            ini.GetValue("mouse", "backend"), candidate.mouse.backend);
        candidate.mouse.allow_send_input = ini.GetBoolValue(
            "mouse", "allow_send_input",
            candidate.mouse.allow_send_input);
        candidate.mouse.kmbox_ip = ini.GetValue(
            "mouse", "kmbox_ip", candidate.mouse.kmbox_ip.c_str());
        candidate.mouse.kmbox_port = static_cast<int>(ini.GetLongValue(
            "mouse", "kmbox_port", candidate.mouse.kmbox_port));
        candidate.mouse.kmbox_uuid = ini.GetValue(
            "mouse", "kmbox_uuid", candidate.mouse.kmbox_uuid.c_str());
        candidate.mouse.kmbox_connect_timeout_ms = static_cast<int>(
            ini.GetLongValue(
                "mouse", "kmbox_connect_timeout_ms",
                candidate.mouse.kmbox_connect_timeout_ms));
        candidate.mouse.kmbox_command_timeout_ms = static_cast<int>(
            ini.GetLongValue(
                "mouse", "kmbox_command_timeout_ms",
                candidate.mouse.kmbox_command_timeout_ms));
        candidate.mouse.makcu_port = ini.GetValue(
            "mouse", "makcu_port", candidate.mouse.makcu_port.c_str());
        candidate.mouse.makcu_baud_rate = static_cast<int>(ini.GetLongValue(
            "mouse", "makcu_baud_rate", candidate.mouse.makcu_baud_rate));
        candidate.mouse.makcu_connect_timeout_ms = static_cast<int>(
            ini.GetLongValue(
                "mouse", "makcu_connect_timeout_ms",
                candidate.mouse.makcu_connect_timeout_ms));
        candidate.mouse.makcu_command_timeout_ms = static_cast<int>(
            ini.GetLongValue(
                "mouse", "makcu_command_timeout_ms",
                candidate.mouse.makcu_command_timeout_ms));
        const auto load_virtual_keys = [&](const char* plural_key,
                                           const char* legacy_key,
                                           const std::vector<int>& fallback) {
            const char* plural_value = ini.GetValue("keyboard", plural_key);
            if (plural_value) {
                // 复数字段显式允许空值，以便用户清空后禁用对应功能。
                if (*plural_value == '\0') return std::vector<int>{};
                return parse_int_list(plural_value, fallback);
            }
            const char* legacy_value = ini.GetValue("keyboard", legacy_key);
            if (!legacy_value) return fallback;
            const long legacy = ini.GetLongValue(
                "keyboard", legacy_key, -1);
            return legacy >= 1 && legacy <= 0xFF
                ? std::vector<int>{static_cast<int>(legacy)}
                : fallback;
        };
        candidate.keyboard.debug_test_enabled = ini.GetBoolValue("keyboard", "debug_test_enabled", false);
        candidate.keyboard.debug_test_virtual_keys = load_virtual_keys("debug_test_virtual_keys", "debug_test_virtual_key", {});
        candidate.keyboard.grenade_assist_enabled = ini.GetBoolValue("keyboard", "grenade_assist_enabled", false);
        // 历史菜单绑定不再参与解析和按键占用，避免升级后右键重新弹出旧清单。
        candidate.keyboard.grenade_menu_virtual_keys.clear();
        candidate.keyboard.grenade_align_virtual_keys = load_virtual_keys(
            "grenade_align_virtual_keys", "grenade_align_virtual_keys", {0x26});
        candidate.keyboard.grenade_throw_virtual_keys = load_virtual_keys(
            "grenade_throw_virtual_keys", "grenade_throw_virtual_keys", {0x28});
        candidate.keyboard.grenade_cancel_virtual_keys = load_virtual_keys(
            "grenade_cancel_virtual_keys", "grenade_cancel_virtual_keys", {0x25,0x64});
        candidate.keyboard.movement_assist_enabled = ini.GetBoolValue("keyboard", "movement_assist_enabled", false);
        candidate.keyboard.movement_assist_virtual_keys = load_virtual_keys(
            "movement_assist_virtual_keys", "movement_assist_virtual_keys", {0x45});
        candidate.keyboard.aim_hold_virtual_keys = load_virtual_keys(
            "aim_hold_virtual_keys", "aim_hold_virtual_key",
            candidate.keyboard.aim_hold_virtual_keys);
        candidate.keyboard.emergency_virtual_keys = load_virtual_keys(
            "emergency_virtual_keys", "emergency_virtual_key",
            candidate.keyboard.emergency_virtual_keys);
        candidate.keyboard.runtime_toggle_virtual_keys = load_virtual_keys(
            "runtime_toggle_virtual_keys", "runtime_toggle_virtual_key",
            candidate.keyboard.runtime_toggle_virtual_keys);
        candidate.keyboard.anomaly_mark_virtual_keys = load_virtual_keys(
            "anomaly_mark_virtual_keys", "anomaly_mark_virtual_key", {0x78});
        // 旧配置若已占用F9，保留原功能；异常标记仍可通过界面按钮使用。
        if (!ini.GetValue("keyboard", "anomaly_mark_virtual_keys") &&
            !ini.GetValue("keyboard", "anomaly_mark_virtual_key")) {
            const auto used = [](const std::vector<int>& keys) {
                return std::find(keys.begin(), keys.end(), 0x78) != keys.end();
            };
            if (used(candidate.keyboard.aim_hold_virtual_keys) || used(candidate.keyboard.emergency_virtual_keys) ||
                used(candidate.keyboard.runtime_toggle_virtual_keys) || used(candidate.keyboard.debug_test_virtual_keys) ||
                used(candidate.auto_stop.release_virtual_keys) || candidate.auto_stop.activation_virtual_key == 0x78 ||
                candidate.trigger.hold_virtual_key == 0x78 || candidate.movement.spin_virtual_key == 0x78 ||
                candidate.movement.large_virtual_key == 0x78) candidate.keyboard.anomaly_mark_virtual_keys.clear();
        }
        candidate.runtime.profile_window = static_cast<int>(ini.GetLongValue(
            "runtime", "profile_window", candidate.runtime.profile_window));
        candidate.runtime.diagnostics_enabled = ini.GetBoolValue(
            "runtime", "diagnostics_enabled", false);
        candidate.runtime.enable_performance_probes = ini.GetBoolValue(
            "runtime", "enable_performance_probes", false);
        candidate.ui.width = static_cast<int>(ini.GetLongValue(
            "ui", "width", candidate.ui.width));
        candidate.ui.height = static_cast<int>(ini.GetLongValue(
            "ui", "height", candidate.ui.height));
        candidate.ui.enable_vsync = ini.GetBoolValue(
            "ui", "enable_vsync", candidate.ui.enable_vsync);
        candidate.ui.open_detached_preview_on_start = ini.GetBoolValue(
            "ui", "open_detached_preview_on_start",
            candidate.ui.open_detached_preview_on_start);
        candidate.ui.movement_hud_enabled = ini.GetBoolValue(
            "ui", "movement_hud_enabled",
            candidate.ui.movement_hud_enabled);
        candidate.ui.movement_hud_x = static_cast<int>(ini.GetLongValue(
            "ui", "movement_hud_x", candidate.ui.movement_hud_x));
        candidate.ui.movement_hud_y = static_cast<int>(ini.GetLongValue(
            "ui", "movement_hud_y", candidate.ui.movement_hud_y));
        candidate.ui.theme = parse_ui_theme(
            ini.GetValue("ui", "theme"), candidate.ui.theme);

        if (!validate_app_config(candidate, error)) return false;
        config = std::move(candidate);
        return true;
    } catch (...) {
        set_error(error, "读取配置时发生未知异常");
        return false;
    }
}

bool load_or_create_app_config(const std::string& path,
                               AppConfig& config,
                               bool& created,
                               std::string& error) noexcept {
    created = false;
    if (load_app_config(path, config, error)) return true;

    try {
        std::error_code filesystem_error;
        const bool exists = std::filesystem::exists(
            config_path_from_utf8(path), filesystem_error);
        if (filesystem_error || exists) return false;
    } catch (const std::exception&) {
        // 路径转换失败不能被当成文件缺失，否则可能覆盖另一个代码页路径。
        error = "配置文件路径不是有效的 UTF-8";
        return false;
    }

    // 此时 config 仍是调用方传入的代码默认值。只为真正缺失的文件生成完整配置，
    // 避免把拼写错误或被截断的现有配置静默恢复为默认值。
    const auto result = save_config_file(path, config, error, false);
    if (result == ConfigWriteResult::AlreadyExists) {
        // 另一进程已创建配置；加载其完整文件，不能用本进程默认值覆盖。
        return load_app_config(path, config, error);
    }
    if (result != ConfigWriteResult::Saved) return false;
    created = true;
    return true;
}

namespace {

ConfigWriteResult save_config_file(const std::string& path,
                                   const AppConfig& config,
                                   std::string& error,
                                   bool replace_existing) noexcept {
    try {
        if (!validate_app_config(config, error)) return ConfigWriteResult::Failed;
        ConfigIniWriter ini;
        ini.SetBoolValue("movement", "enabled", config.movement.enabled);
        ini.SetBoolValue("movement", "wheel_down_positive", config.movement.wheel_down_positive);
        ini.SetBoolValue("movement", "spin_enabled", config.movement.spin_enabled);
        ini.SetBoolValue("movement", "large_enabled", config.movement.large_enabled);
        ini.SetBoolValue("movement", "large_ctrl_enabled", config.movement.large_ctrl_enabled);
        const auto trigger_name = [](movement::Trigger value) {
            switch (value) {
                case movement::Trigger::WHEEL_DOWN: return "wheel_down";
                case movement::Trigger::WHEEL_UP: return "wheel_up";
                case movement::Trigger::KEY: return "key";
            }
            return "unknown";
        };
        ini.SetValue("movement", "spin_trigger", trigger_name(config.movement.spin_trigger));
        ini.SetValue("movement", "large_trigger", trigger_name(config.movement.large_trigger));
        ini.SetValue("movement", "report_mode", config.movement.report_mode == movement::ReportMode::CUMULATIVE ? "cumulative" : "relative");
#define WRITE_MOVEMENT_INT(name) ini.SetLongValue("movement", #name, config.movement.name)
#define WRITE_MOVEMENT_NUMBER(name) ini.SetDoubleValue("movement", #name, config.movement.name)
        WRITE_MOVEMENT_INT(jump_delay_ms);
        WRITE_MOVEMENT_INT(trigger_guard_ms);
        WRITE_MOVEMENT_INT(spin_virtual_key);
        WRITE_MOVEMENT_INT(large_virtual_key);
        WRITE_MOVEMENT_INT(spin_duration_ms);
        WRITE_MOVEMENT_INT(large_duration_ms);
        WRITE_MOVEMENT_INT(large_ctrl_delay_ms);
        WRITE_MOVEMENT_INT(large_ctrl_hold_ms);
        WRITE_MOVEMENT_NUMBER(spin_angle_degrees);
        WRITE_MOVEMENT_NUMBER(large_angle_degrees);
        WRITE_MOVEMENT_NUMBER(sensitivity);
        WRITE_MOVEMENT_NUMBER(yaw_degrees_per_count);
#undef WRITE_MOVEMENT_INT
#undef WRITE_MOVEMENT_NUMBER
        ini.SetValue("detector", "model_path", config.detector.model_path.c_str());
        ini.SetValue("detector", "backend", backend_name(config.detector.backend));
        ini.SetLongValue("detector", "device_id", config.detector.device_id);
        ini.SetValue(
            "detector", "openvino_device",
            openvino_device_name(config.detector.openvino_device));
        ini.SetLongValue("detector", "input_width", config.detector.input_width);
        ini.SetLongValue("detector", "input_height", config.detector.input_height);
        ini.SetDoubleValue("detector", "conf_threshold", config.detector.conf_threshold);
        ini.SetDoubleValue("detector", "nms_threshold", config.detector.nms_threshold);
        ini.SetLongValue("detector", "top_k", config.detector.top_k);
        ini.SetValue("detector", "output_format",
                     output_format_name(config.detector.output_format));
        ini.SetBoolValue("detector", "enable_fp16", config.detector.enable_fp16);
        ini.SetBoolValue("detector", "enable_trt_cuda_graph",
                         config.detector.enable_trt_cuda_graph);
        ini.SetBoolValue("detector", "enable_gpu_preprocess",
                         config.detector.enable_gpu_preprocess);
        ini.SetValue("detector", "trt_cache_path",
                     config.detector.trt_cache_path.c_str());

        ini.SetValue("capture", "backend",
                     capture_backend_name(config.capture.backend));
        ini.SetLongValue("capture", "adapter_index", config.capture.adapter_index);
        ini.SetLongValue("capture", "output_index", config.capture.output_index);
        ini.SetBoolValue("capture", "enable_d3d11_cuda_interop",
                         config.capture.enable_d3d11_cuda_interop);
        ini.SetBoolValue("capture", "enable_d3d11_directml_interop",
                         config.capture.enable_d3d11_directml_interop);
        ini.SetValue("capture", "udp_url", config.capture.udp_url.c_str());
        ini.SetLongValue("capture", "udp_read_timeout_ms",
                         config.capture.udp_read_timeout_ms);
        ini.SetLongValue("capture", "udp_disconnect_timeout_ms",
                         config.capture.udp_disconnect_timeout_ms);
        ini.SetValue("capture", "udp_frame_layout",
                     network_frame_layout_name(config.capture.udp_frame_layout));
        ini.SetLongValue("capture", "udp_source_width",
                         config.capture.udp_source_width);
        ini.SetLongValue("capture", "udp_source_height",
                         config.capture.udp_source_height);
        ini.SetValue("capture", "ndi_source_name",
                     config.capture.ndi_source_name.c_str());
        ini.SetValue("capture", "ndi_source_address",
                     config.capture.ndi_source_address.c_str());
        ini.SetLongValue("capture", "ndi_discovery_timeout_ms",
                         config.capture.ndi_discovery_timeout_ms);
        ini.SetLongValue("capture", "ndi_receive_timeout_ms",
                         config.capture.ndi_receive_timeout_ms);
        ini.SetLongValue("capture", "ndi_disconnect_timeout_ms",
                         config.capture.ndi_disconnect_timeout_ms);
        ini.SetValue("capture", "ndi_clock_sync_url",
                     config.capture.ndi_clock_sync_url.c_str());
        ini.SetLongValue("capture", "ndi_clock_sync_interval_ms",
                         config.capture.ndi_clock_sync_interval_ms);
        ini.SetLongValue("capture", "ndi_clock_sync_timeout_ms",
                         config.capture.ndi_clock_sync_timeout_ms);
        ini.SetLongValue("capture", "ndi_clock_mapping_max_age_ms",
                         config.capture.ndi_clock_mapping_max_age_ms);
        ini.SetValue("capture", "ndi_frame_layout",
                     network_frame_layout_name(config.capture.ndi_frame_layout));
        ini.SetLongValue("capture", "ndi_source_width",
                         config.capture.ndi_source_width);
        ini.SetLongValue("capture", "ndi_source_height",
                         config.capture.ndi_source_height);
        ini.SetBoolValue("capture", "ndi_require_frame_metadata",
                         config.capture.ndi_require_frame_metadata);
        ini.SetLongValue("capture", "roi_width", config.capture.roi_width);
        ini.SetLongValue("capture", "roi_height", config.capture.roi_height);
        ini.SetBoolValue("capture", "center_roi", config.capture.center_roi);
        ini.SetLongValue("capture", "roi_x", config.capture.roi_x);
        ini.SetLongValue("capture", "roi_y", config.capture.roi_y);
        ini.SetLongValue("capture", "acquire_timeout_ms",
                         config.capture.acquire_timeout_ms);

        ini.SetValue("aim", "person_class_ids",
                     format_int_list(config.aim.person_class_ids).c_str());
        ini.SetValue("aim", "head_class_ids",
                     format_int_list(config.aim.head_class_ids).c_str());
#define XEN_WRITE_AIM_FLOAT(name) \
        ini.SetDoubleValue("aim", #name, config.aim.name)
#define XEN_WRITE_AIM_INT(name) \
        ini.SetLongValue("aim", #name, config.aim.name)
        XEN_WRITE_AIM_FLOAT(high_confidence);
        XEN_WRITE_AIM_FLOAT(low_confidence);
        XEN_WRITE_AIM_INT(min_confirmed_hits);
        XEN_WRITE_AIM_INT(max_lost_frames);
        XEN_WRITE_AIM_FLOAT(min_iou);
        XEN_WRITE_AIM_FLOAT(max_center_distance);
        XEN_WRITE_AIM_FLOAT(switch_margin);
        XEN_WRITE_AIM_INT(switch_confirm_frames);
        XEN_WRITE_AIM_INT(switch_cooldown_frames);
        XEN_WRITE_AIM_FLOAT(acquisition_range_percent);
        XEN_WRITE_AIM_FLOAT(body_aim_height_ratio);
        XEN_WRITE_AIM_FLOAT(body_aim_range_percent);
        XEN_WRITE_AIM_FLOAT(deadzone_pixels);
        XEN_WRITE_AIM_FLOAT(soft_zone_radius_percent);
        XEN_WRITE_AIM_FLOAT(soft_zone_min_strength);
        XEN_WRITE_AIM_FLOAT(smoothing);
        XEN_WRITE_AIM_FLOAT(counts_per_pixel_x);
        XEN_WRITE_AIM_FLOAT(counts_per_pixel_y);
        XEN_WRITE_AIM_FLOAT(max_counts_per_frame);
        XEN_WRITE_AIM_FLOAT(output_slew_counts_per_second);
        ini.SetBoolValue("aim", "enable_delay_compensation",
                         config.aim.enable_delay_compensation);
        XEN_WRITE_AIM_FLOAT(control_delay_ms);
        XEN_WRITE_AIM_FLOAT(max_delay_compensation_ms);
        XEN_WRITE_AIM_FLOAT(max_delay_compensation_percent);
        ini.SetBoolValue("aim", "enable_prediction",
                         config.aim.enable_prediction);
        XEN_WRITE_AIM_FLOAT(max_prediction_lead_percent);
        XEN_WRITE_AIM_FLOAT(predicted_gain);
#undef XEN_WRITE_AIM_FLOAT
#undef XEN_WRITE_AIM_INT

        ini.SetValue("mouse", "backend",
                     mouse_backend_name(config.mouse.backend));
        ini.SetBoolValue("mouse", "allow_send_input",
                         config.mouse.allow_send_input);
        ini.SetValue("mouse", "kmbox_ip", config.mouse.kmbox_ip.c_str());
        ini.SetLongValue("mouse", "kmbox_port", config.mouse.kmbox_port);
        ini.SetValue("mouse", "kmbox_uuid",
                     config.mouse.kmbox_uuid.c_str());
        ini.SetLongValue("mouse", "kmbox_connect_timeout_ms",
                         config.mouse.kmbox_connect_timeout_ms);
        ini.SetLongValue("mouse", "kmbox_command_timeout_ms",
                         config.mouse.kmbox_command_timeout_ms);
        ini.SetValue("mouse", "makcu_port",
                     config.mouse.makcu_port.c_str());
        ini.SetLongValue("mouse", "makcu_baud_rate",
                         config.mouse.makcu_baud_rate);
        ini.SetLongValue("mouse", "makcu_connect_timeout_ms",
                         config.mouse.makcu_connect_timeout_ms);
        ini.SetLongValue("mouse", "makcu_command_timeout_ms",
                         config.mouse.makcu_command_timeout_ms);
        ini.SetLongValue("recoil", "max_observation_age_ms", config.recoil.max_observation_age_ms);
        ini.SetLongValue("recoil", "budget_window_ms", config.recoil.budget_window_ms);
        ini.SetLongValue("gsi", "ttl_ms", config.gsi.ttl_ms);
        ini.SetBoolValue("recoil", "enabled", config.recoil.enabled);
        ini.SetBoolValue("recoil", "mixed_aim", config.recoil.mixed_aim);
        ini.SetBoolValue("recoil", "archive_enabled", config.recoil.archive_enabled);
        ini.SetValue("recoil", "archive_directory", config.recoil.archive_directory.c_str());
        ini.SetBoolValue("gsi", "enabled", config.gsi.enabled);
        ini.SetBoolValue("team_filter", "enabled", config.team_filter.enabled);
        ini.SetValue("team_filter", "ct_class_ids", format_int_list(config.team_filter.ct_class_ids).c_str());
        ini.SetValue("team_filter", "t_class_ids", format_int_list(config.team_filter.t_class_ids).c_str());
        ini.SetValue("recoil", "profile_directory", config.recoil.profile_directory.c_str());
        ini.SetValue("recoil", "game_build", config.recoil.game_build.c_str());
        ini.SetValue("recoil", "conditions", config.recoil.conditions.c_str());
        ini.SetValue("recoil", "fire_mode", config.recoil.fire_mode.c_str());
        ini.SetValue("gsi", "bind_address", config.gsi.bind_address.c_str());
        ini.SetValue("gsi", "allowed_peer_ipv4", config.gsi.allowed_peer_ipv4.c_str());
        ini.SetLongValue("gsi", "request_timeout_ms", config.gsi.request_timeout_ms);
        ini.SetLongValue("gsi", "port", config.gsi.port);
        ini.SetDoubleValue("recoil", "sensitivity", config.recoil.sensitivity);
        ini.SetBoolValue("source_context", "enabled", config.source_context.enabled);
        ini.SetValue("source_context", "host", config.source_context.host.c_str());
        ini.SetLongValue("source_context", "port", config.source_context.port);
        ini.SetValue("source_context", "process_name", config.source_context.process_name.c_str());
        ini.SetLongValue("source_context", "ttl_ms", config.source_context.ttl_ms);
        ini.SetValue("trigger", "general_class_ids", format_int_list(config.trigger.general_class_ids).c_str());
        ini.SetBoolValue("trigger", "enabled", config.trigger.enabled);
        ini.SetDoubleValue("trigger", "range_percent", config.trigger.range_percent);
        ini.SetBoolValue("trigger", "fire_enabled", config.trigger.fire_enabled);
        ini.SetBoolValue("trigger", "random_timing_enabled", config.trigger.random_timing_enabled);
        ini.SetBoolValue("trigger", "require_stop", config.trigger.require_stop);
        ini.SetBoolValue("trigger", "allow_estimated_stop", config.trigger.allow_estimated_stop);
        ini.SetBoolValue("trigger", "calibrated_speed_allow", config.trigger.calibrated_speed_allow);
        ini.SetValue("weapon_timing", "file", config.weapon_timing_file.c_str());
        ini.SetValue("weapon_timing", "fire_intervals_file", config.weapon_fire_intervals_file.c_str());
        ini.SetBoolValue("grenade_alignment", "hf_consensus", config.grenade_alignment.hf_consensus);
        ini.SetDoubleValue("grenade_alignment", "max_error_px", config.grenade_alignment.max_error_px);
        ini.SetDoubleValue("grenade_alignment", "comfort_error_px", config.grenade_alignment.comfort_error_px);
        ini.SetBoolValue("radar", "enabled", config.radar.enabled);
        ini.SetValue("radar", "cache_root", config.radar.cache_root.c_str());
        ini.SetValue("radar", "hud_fingerprint", config.radar.hud_fingerprint.c_str());
        ini.SetDoubleValue("radar", "spawn_radius_units", config.radar.spawn_radius_units);
        ini.SetDoubleValue("radar", "spawn_margin_units", config.radar.spawn_margin_units);
        ini.SetDoubleValue("radar", "nearby_radius_units", config.radar.nearby_radius_units);
        ini.SetLongValue("radar", "freezetime_delay_ms", config.radar.freezetime_delay_ms);
        ini.SetLongValue("radar", "request_timeout_ms", config.radar.request_timeout_ms);
        ini.SetLongValue("radar", "position_max_age_ms", config.radar.position_max_age_ms);
        ini.SetDoubleValue("radar", "counts_per_degree", config.radar.counts_per_degree);
        ini.SetLongValue("radar", "coarse_max_steps", config.radar.coarse_max_steps);
        ini.SetDoubleValue("radar", "coarse_tolerance_deg", config.radar.coarse_tolerance_deg);
        ini.SetLongValue("radar", "coarse_frame_timeout_ms", config.radar.coarse_frame_timeout_ms);
        ini.SetLongValue("trigger", "hold_virtual_key", config.trigger.hold_virtual_key);
        ini.SetLongValue("trigger", "max_observation_age_ms", config.trigger.max_observation_age_ms);
        ini.SetDoubleValue("trigger", "general_width_percent", config.trigger.general_width_percent);
        ini.SetDoubleValue("trigger", "general_height_percent", config.trigger.general_height_percent);
        ini.SetDoubleValue("trigger", "min_confidence", config.trigger.min_confidence);
        ini.SetBoolValue("auto_stop", "enabled", config.auto_stop.enabled);
        ini.SetBoolValue("auto_stop", "cycle_enabled", config.auto_stop.cycle_enabled);
        ini.SetBoolValue("auto_stop", "experimental_hud_model", config.auto_stop.experimental_hud_model);
        ini.SetBoolValue("auto_stop", "calibrated_speed_shadow", config.auto_stop.calibrated_speed_shadow);
        ini.SetLongValue("auto_stop", "ak47_stable_speed", config.auto_stop.ak47_stable_speed);
        ini.SetBoolValue("auto_stop", "corrected_cycle_timing", config.auto_stop.corrected_cycle_timing);
        ini.SetBoolValue("auto_stop", "cycle_use_direction_a", config.auto_stop.cycle_use_direction_a);
        ini.SetBoolValue("auto_stop", "cycle_use_direction_d", config.auto_stop.cycle_use_direction_d);
        const auto save_cycle_timing = [&](const std::string& prefix, const AutoStopCycleTiming& timing) {
            const auto set = [&](const char* suffix, int value) {
                ini.SetLongValue("auto_stop", (prefix + suffix).c_str(), value);
            };
            set("first_move_ms", timing.first_move_ms);
            set("first_counter_ms", timing.first_counter_ms);
            set("first_delay_ms", timing.first_delay_ms);
            set("move_ms", timing.cycle_move_ms);
            set("counter_ms", timing.cycle_counter_ms);
            set("recovery_wait_ms", timing.recovery_wait_ms);
            set("delay_ms", timing.cycle_delay_ms);
        };
        save_cycle_timing("cycle_", config.auto_stop.cycle_timing);
        save_cycle_timing("cycle_a_", config.auto_stop.cycle_timing_a);
        save_cycle_timing("cycle_d_", config.auto_stop.cycle_timing_d);
        ini.SetValue("auto_stop", "cycle_profiles_file", config.auto_stop_cycle_file.c_str());
        ini.SetLongValue("auto_stop", "counter_hold_ms", config.auto_stop.counter_hold_ms);
        ini.SetLongValue("auto_stop", "shot_after_release_ms", config.auto_stop.shot_after_release_ms);
        ini.SetLongValue("auto_stop", "activation_virtual_key",
                         config.auto_stop.activation_virtual_key);
        ini.SetValue("auto_stop", "release_virtual_keys",
                     format_int_list(config.auto_stop.release_virtual_keys).c_str());
        ini.SetBoolValue("keyboard", "debug_test_enabled", config.keyboard.debug_test_enabled);
        ini.SetValue("keyboard", "debug_test_virtual_keys", format_int_list(config.keyboard.debug_test_virtual_keys).c_str());
        ini.SetValue("keyboard", "anomaly_mark_virtual_keys", format_int_list(config.keyboard.anomaly_mark_virtual_keys).c_str());
        ini.SetBoolValue("keyboard", "grenade_assist_enabled", config.keyboard.grenade_assist_enabled);
        ini.SetValue("keyboard", "grenade_align_virtual_keys", format_int_list(config.keyboard.grenade_align_virtual_keys).c_str());
        ini.SetValue("keyboard", "grenade_throw_virtual_keys", format_int_list(config.keyboard.grenade_throw_virtual_keys).c_str());
        ini.SetValue("keyboard", "grenade_cancel_virtual_keys", format_int_list(config.keyboard.grenade_cancel_virtual_keys).c_str());
        ini.SetBoolValue("keyboard", "movement_assist_enabled", config.keyboard.movement_assist_enabled);
        ini.SetValue("keyboard", "movement_assist_virtual_keys", format_int_list(config.keyboard.movement_assist_virtual_keys).c_str());
        ini.SetValue(
            "keyboard", "aim_hold_virtual_keys",
            format_int_list(config.keyboard.aim_hold_virtual_keys).c_str());
        ini.SetValue(
            "keyboard", "emergency_virtual_keys",
            format_int_list(config.keyboard.emergency_virtual_keys).c_str());
        ini.SetValue(
            "keyboard", "runtime_toggle_virtual_keys",
            format_int_list(config.keyboard.runtime_toggle_virtual_keys).c_str());
        ini.SetValue("log", "global_level",
                     log_level_name(config.log.global_level));
        ini.SetBoolValue("log", "enable_console",
                         config.log.enable_console);
        ini.SetBoolValue("log", "enable_file", config.log.enable_file);
        ini.SetBoolValue("log", "enable_debug_file",
                         config.log.enable_debug_file);
        ini.SetBoolValue("log", "enable_ringbuf",
                         config.log.enable_ringbuf);
        ini.SetLongValue("log", "ringbuf_capacity",
                         config.log.ringbuf_capacity);
        ini.SetValue("log", "log_dir", config.log.log_dir.c_str());
        ini.SetLongValue("log", "file_max_size_mb",
                         config.log.file_max_size_mb);
        ini.SetLongValue("log", "file_max_count",
                         config.log.file_max_count);
        std::vector<std::pair<std::string, LogLevel>> module_levels(
            config.log.module_levels.begin(),
            config.log.module_levels.end());
        std::sort(
            module_levels.begin(), module_levels.end(),
            [](const auto& left, const auto& right) {
                return left.first < right.first;
            });
        for (const auto& [module, level] : module_levels) {
            ini.SetValue(
                "log_modules", module.c_str(), log_level_name(level));
        }
        ini.SetLongValue("runtime", "profile_window",
                         config.runtime.profile_window);
        ini.SetBoolValue("runtime", "diagnostics_enabled",
                         config.runtime.diagnostics_enabled);
        if (config.runtime.enable_performance_probes) {
            ini.SetBoolValue("runtime", "enable_performance_probes", true);
        }
        ini.SetLongValue("ui", "width", config.ui.width);
        ini.SetLongValue("ui", "height", config.ui.height);
        ini.SetBoolValue("ui", "enable_vsync", config.ui.enable_vsync);
        ini.SetBoolValue(
            "ui", "open_detached_preview_on_start",
            config.ui.open_detached_preview_on_start);
        ini.SetBoolValue("ui", "movement_hud_enabled",
            config.ui.movement_hud_enabled);
        ini.SetLongValue("ui", "movement_hud_x", config.ui.movement_hud_x);
        ini.SetLongValue("ui", "movement_hud_y", config.ui.movement_hud_y);
        ini.SetValue("ui", "theme", ui_theme_name(config.ui.theme));

        std::string serialized;
        if (ini.Save(serialized, true) < 0) {
            error = "无法序列化配置文件: " + path;
            return ConfigWriteResult::Failed;
        }
        return write_file_atomically(path, serialized, error, replace_existing);
    } catch (...) {
        set_error(error, "写入配置时发生未知异常");
        return ConfigWriteResult::Failed;
    }
}

} // namespace

bool save_app_config(const std::string& path,
                     const AppConfig& config,
                     std::string& error) noexcept {
    return save_config_file(path, config, error, true) == ConfigWriteResult::Saved;
}
