#include "config/config.h"
#include "config/config_internal.h"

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
#include <atomic>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace config::detail;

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
        XEN_WRITE_AIM_FLOAT(plant_source_pixels_per_count_y);
        XEN_WRITE_AIM_FLOAT(max_counts_per_frame);
        XEN_WRITE_AIM_FLOAT(output_slew_counts_per_second);
        XEN_WRITE_AIM_FLOAT(target_transition_ms);
        ini.SetBoolValue("aim", "recoil_y_assist_enabled",
                         config.aim.recoil_y_assist_enabled);
        XEN_WRITE_AIM_FLOAT(recoil_y_deadzone_pixels);
        XEN_WRITE_AIM_FLOAT(recoil_x_transfer_threshold_pixels);
        XEN_WRITE_AIM_FLOAT(recoil_x_transfer_max_counts_per_frame);
        ini.SetBoolValue("aim", "human_trajectory_enabled",
                         config.aim.human_trajectory_enabled);
        XEN_WRITE_AIM_FLOAT(human_tempo_scale);
        XEN_WRITE_AIM_FLOAT(human_arc_strength);
        XEN_WRITE_AIM_FLOAT(human_micro_jitter_scale);
        ini.SetBoolValue("aim", "pistol_three_stage_reaim_enabled",
                         config.aim.pistol_three_stage_reaim_enabled);
        ini.SetBoolValue("aim", "enable_delay_compensation",
                         config.aim.enable_delay_compensation);
        XEN_WRITE_AIM_FLOAT(control_delay_ms);
        XEN_WRITE_AIM_FLOAT(max_delay_compensation_ms);
        XEN_WRITE_AIM_FLOAT(max_delay_compensation_percent);
        ini.SetBoolValue("aim", "enable_prediction",
                         config.aim.enable_prediction);
        XEN_WRITE_AIM_FLOAT(max_prediction_lead_percent);
        XEN_WRITE_AIM_FLOAT(prediction_establishment_ms);
        XEN_WRITE_AIM_FLOAT(max_prediction_horizon_ms);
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
        ini.SetBoolValue("recoil", "humanize_enabled", config.recoil.humanize_enabled);
        ini.SetBoolValue("recoil", "crouch_scale_enabled", config.recoil.crouch_scale_enabled);
        ini.SetDoubleValue("recoil", "crouch_scale", config.recoil.crouch_scale);
        ini.SetLongValue("recoil", "crouch_virtual_key", config.recoil.crouch_virtual_key);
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
        ini.SetBoolValue("grenade_alignment", "auto_walk_enabled", config.grenade_alignment.auto_walk_enabled);
        ini.SetDoubleValue("grenade_alignment", "auto_walk_radius_units", config.grenade_alignment.auto_walk_radius_units);
        ini.SetBoolValue("grenade_alignment", "relax_spawn_station_check", config.grenade_alignment.relax_spawn_station_check);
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

bool load_or_create_app_config(const std::string& path,
                               AppConfig& config,
                               bool& created,
                               std::string& error) noexcept {
    created = false;
    if (load_app_config(path, config, error)) return true;

    try {
        std::error_code filesystem_error;
        const bool exists = std::filesystem::exists(
            config::detail::config_path_from_utf8(path), filesystem_error);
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

bool save_app_config(const std::string& path,
                     const AppConfig& config,
                     std::string& error) noexcept {
    return save_config_file(path, config, error, true) == ConfigWriteResult::Saved;
}
