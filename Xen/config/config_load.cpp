#include "config/config_internal.h"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

bool load_app_backend(const std::string& path, BackendType& backend,
                      std::string& error) noexcept {
    using namespace config::detail;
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
    using namespace config::detail;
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
        candidate.grenade_alignment.auto_walk_enabled =
            ini.GetBoolValue("grenade_alignment", "auto_walk_enabled", candidate.grenade_alignment.auto_walk_enabled);
        candidate.grenade_alignment.auto_walk_radius_units =
            ini.GetDoubleValue("grenade_alignment", "auto_walk_radius_units", candidate.grenade_alignment.auto_walk_radius_units);
        candidate.grenade_alignment.relax_spawn_station_check =
            ini.GetBoolValue("grenade_alignment", "relax_spawn_station_check", candidate.grenade_alignment.relax_spawn_station_check);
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
        candidate.recoil.humanize_enabled = ini.GetBoolValue("recoil", "humanize_enabled", candidate.recoil.humanize_enabled);
        candidate.recoil.crouch_scale_enabled = ini.GetBoolValue("recoil", "crouch_scale_enabled", candidate.recoil.crouch_scale_enabled);
        candidate.recoil.crouch_scale = ini.GetDoubleValue("recoil", "crouch_scale", candidate.recoil.crouch_scale);
        candidate.recoil.crouch_virtual_key = static_cast<int>(ini.GetLongValue("recoil", "crouch_virtual_key", candidate.recoil.crouch_virtual_key));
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
        candidate.aim.plant_source_pixels_per_count_y = static_cast<float>(ini.GetDoubleValue(
            "aim", "plant_source_pixels_per_count_y",
            AimConfig{}.plant_source_pixels_per_count_y));
        XEN_READ_AIM_FLOAT(max_counts_per_frame);
        // 旧配置缺键时保持关闭，不继承上次加载的斜坡设置。
        candidate.aim.output_slew_counts_per_second = static_cast<float>(ini.GetDoubleValue(
            "aim", "output_slew_counts_per_second",
            AimConfig{}.output_slew_counts_per_second));
        candidate.aim.target_transition_ms = static_cast<float>(ini.GetDoubleValue(
            "aim", "target_transition_ms",
            AimConfig{}.target_transition_ms));
        candidate.aim.recoil_y_assist_enabled = ini.GetBoolValue(
            "aim", "recoil_y_assist_enabled",
            AimConfig{}.recoil_y_assist_enabled);
        candidate.aim.recoil_y_deadzone_pixels = static_cast<float>(ini.GetDoubleValue(
            "aim", "recoil_y_deadzone_pixels",
            AimConfig{}.recoil_y_deadzone_pixels));
        candidate.aim.recoil_x_transfer_threshold_pixels = static_cast<float>(ini.GetDoubleValue(
            "aim", "recoil_x_transfer_threshold_pixels",
            AimConfig{}.recoil_x_transfer_threshold_pixels));
        candidate.aim.recoil_x_transfer_max_counts_per_frame = static_cast<float>(ini.GetDoubleValue(
            "aim", "recoil_x_transfer_max_counts_per_frame",
            AimConfig{}.recoil_x_transfer_max_counts_per_frame));
        candidate.aim.human_trajectory_enabled = ini.GetBoolValue(
            "aim", "human_trajectory_enabled",
            candidate.aim.human_trajectory_enabled);
        XEN_READ_AIM_FLOAT(human_tempo_scale);
        XEN_READ_AIM_FLOAT(human_arc_strength);
        XEN_READ_AIM_FLOAT(human_micro_jitter_scale);
        candidate.aim.pistol_three_stage_reaim_enabled = ini.GetBoolValue(
            "aim", "pistol_three_stage_reaim_enabled",
            candidate.aim.pistol_three_stage_reaim_enabled);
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
        candidate.aim.prediction_establishment_ms = static_cast<float>(ini.GetDoubleValue(
            "aim", "prediction_establishment_ms",
            AimConfig{}.prediction_establishment_ms));
        candidate.aim.max_prediction_horizon_ms = static_cast<float>(ini.GetDoubleValue(
            "aim", "max_prediction_horizon_ms",
            AimConfig{}.max_prediction_horizon_ms));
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
