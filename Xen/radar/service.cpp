#include "radar/service.h"
#include "radar/detector.h"
#include "radar/radar.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

namespace radar {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
Json nearby_json(const std::vector<Nearby>& values) {
    Json result = Json::array();
    for (const auto& value : values)
        result.push_back({{"id",value.id},{"name",value.name},{"utility_type",value.utility_type},
            {"distance_units",value.distance_units},{"spawn_slot",value.spawn_slot},
            {"same_slot",value.same_slot},{"different_layer",value.different_layer},
            {"source",value.source},{"plan_id",value.plan_id},{"verified",value.verified}});
    return result;
}
// Windows 的 std::filesystem::rename 不覆盖已有目标；先尝试原子改名，
// 目标存在时再删除旧文件后改名。雷达缓存是可重建数据，允许这个极小窗口。
bool replace_file(const std::filesystem::path& source, const std::filesystem::path& target) {
    std::error_code code;
    std::filesystem::rename(source,target,code);
    if (!code) return true;
    std::filesystem::remove(target,code);
    code.clear();
    std::filesystem::rename(source,target,code);
    return !code;
}
}
const char* round_phase_name(RoundPhase phase) noexcept {
    switch (phase) {
    case RoundPhase::WARMUP: return "warmup";
    case RoundPhase::FREEZETIME: return "freezetime";
    case RoundPhase::LIVE: return "live";
    case RoundPhase::OVER: return "over";
    default: return "unknown";
    }
}
RoundPhase round_phase_from_name(const std::string& name) noexcept {
    if (name == "warmup") return RoundPhase::WARMUP;
    if (name == "freezetime") return RoundPhase::FREEZETIME;
    if (name == "live") return RoundPhase::LIVE;
    if (name == "over") return RoundPhase::OVER;
    return RoundPhase::UNKNOWN;
}
Service::Service(Config config) : config_(std::move(config)) {
    // OBS插件用request_id是否大于上次已抓请求来决定是否抓帧；Xen进程重启若从0
    // 重新编号，插件会长期忽略新请求，导致"雷达不可用或抓帧超时"。
    // 以steady_clock微秒作为同一系统启动内的单调起点，保证跨进程重启仍递增。
    request_sequence_ = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool Service::load(std::string& error) {
    error.clear();
    const std::filesystem::path root = std::filesystem::u8path(config_.cache_root);
    std::error_code code;
    std::filesystem::create_directories(root,code);
    std::string library_error;
    std::lock_guard lock(mutex_);
    calibrations_.clear();
    library_ = {};
    if (!load_library(root,library_,library_error)) {
        library_error_ = library_error;
        error = library_error;
    } else {
        library_error_.clear();
    }
    try {
        std::ifstream input(root / "calibrations.json",std::ios::binary);
        if (input) {
            Json document; input >> document;
            if (document.is_object() && document.contains("calibrations") &&
                document["calibrations"].is_object()) {
                for (const auto& [map,value] : document["calibrations"].items()) {
                    if (!value.is_object()) continue;
                    Calibration calibration;
                    calibration.valid = value.value("valid",true);
                    calibration.a = value.value("a",0.0);
                    calibration.b = value.value("b",0.0);
                    calibration.c = value.value("c",0.0);
                    calibration.d = value.value("d",0.0);
                    calibration.residual_px = value.value("residual_px",0.0);
                    calibration.hud_fingerprint = value.value("hud_fingerprint",std::string{});
                    if (!std::isfinite(calibration.a) || !std::isfinite(calibration.b) ||
                        !std::isfinite(calibration.c) || !std::isfinite(calibration.d) ||
                        std::abs(calibration.a) < 1e-9 || std::abs(calibration.c) < 1e-9)
                        calibration.valid = false;
                    if (calibration.valid && !calibration.hud_fingerprint.empty() &&
                        !config_.hud_fingerprint.empty() &&
                        calibration.hud_fingerprint != config_.hud_fingerprint) {
                        calibration.valid = false;
                        calibration.error = "标定指纹与当前分辨率/ROI/HUD/缩放不一致，请重新标定";
                    }
                    const auto key = normalize_map_name(map);
                    if (!key.empty()) calibrations_[key] = calibration;
                }
            }
        }
    } catch (const std::exception& exception) {
        error = std::string("雷达标定文件读取失败：") + exception.what();
    }
    return error.empty();
}
void Service::update_game(const std::string& map, const std::string& team, RoundPhase phase,
                          Clock::time_point now) {
    const auto normalized_map = normalize_map_name(map);
    const auto normalized_team = normalize_team(team);
    std::lock_guard lock(mutex_);
    if (phase == RoundPhase::FREEZETIME && phase_ != RoundPhase::FREEZETIME) {
        freezetime_since_ = now;
        spawn_request_issued_ = false;
    }
    if (phase != RoundPhase::FREEZETIME) spawn_request_issued_ = false;
    if (phase_ != phase || map_ != normalized_map || team_ != normalized_team) {
        map_ = normalized_map;
        team_ = normalized_team;
        phase_ = phase;
    }
}
bool Service::expired_locked(Clock::time_point now) const {
    return pending_ && now - pending_->created_at >
        std::chrono::milliseconds(std::max(100,config_.request_timeout_ms));
}
void Service::clear_pending_locked() { pending_.reset(); }
std::optional<Request> Service::active_request(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (expired_locked(now)) {
        clear_pending_locked();
        if (phase_ == RoundPhase::FREEZETIME) spawn_request_issued_ = true;
    }
    if (phase_ == RoundPhase::FREEZETIME && !spawn_request_issued_ && !pending_ &&
        now - freezetime_since_ >= std::chrono::milliseconds(std::max(0,config_.freezetime_delay_ms))) {
        spawn_request_issued_ = true;
        pending_ = Request{++request_sequence_,"spawn",now};
    }
    if (phase_ != RoundPhase::FREEZETIME && pending_ && pending_->reason == "spawn")
        clear_pending_locked();
    return pending_;
}
UploadReply Service::submit_frame(const std::vector<std::uint8_t>& jpeg, const FrameMetadata& metadata,
                                  Clock::time_point now) {
    UploadReply reply;
    if (!jpeg.empty()) {
        std::lock_guard lock(mutex_);
        last_frame_ = jpeg;
    }
    Position position;
    position.map = normalize_map_name(metadata.map);
    position.team = normalize_team(metadata.team);
    cv::Mat frame = jpeg.empty() ? cv::Mat{} : cv::imdecode(jpeg,cv::IMREAD_COLOR);
    if (frame.empty()) {
        position.reason = "雷达帧解码失败或为空";
        std::lock_guard lock(mutex_);
        if (metadata.request_id && pending_ && pending_->id == metadata.request_id) clear_pending_locked();
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    auto detection = detect_self(frame);
    std::lock_guard lock(mutex_);
    if (position.map.empty()) position.map = map_;
    if (position.team.empty()) position.team = team_;
    if (metadata.request_id && pending_ && pending_->id == metadata.request_id) clear_pending_locked();
    if (!detection.valid) {
        position.reason = detection.reason;
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    position.detected = true;
    position.radar_x = detection.circle_x;
    position.radar_y = detection.circle_y;
    position.yaw_screen_deg = detection.yaw_screen_deg;
    position.yaw_game_deg = wrap_degrees(90.0 - detection.yaw_screen_deg);
    position.raw_circle_x = detection.raw_circle_x;
    position.raw_circle_y = detection.raw_circle_y;
    position.anchor_corrected = detection.anchor_corrected;
    position.tip_x = detection.tip_x;
    position.tip_y = detection.tip_y;
    position.pair_distance = detection.pair_distance;
    position.circle_area = detection.circle_area;
    position.white_area = detection.white_area;
    position.circle_count = detection.circle_count;
    position.white_count = detection.white_count;
    position.pair_count = detection.pair_count;
    position.marker_b = detection.marker_b;
    position.marker_g = detection.marker_g;
    position.marker_r = detection.marker_r;
    const auto calibration = calibrations_.find(position.map);
    if (calibration == calibrations_.end() || !calibration->second.valid) {
        position.reason = calibration != calibrations_.end() && !calibration->second.error.empty()
            ? calibration->second.error : "该地图尚未标定雷达，请先在OBS菜单完成两点标定";
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    position.valid = true;
    position.world_x = radar_to_world_x(calibration->second,position.radar_x);
    position.world_y = radar_to_world_y(calibration->second,position.radar_y);
    const auto spawn = match_spawn(library_,position.map,position.team,position.world_x,
        position.world_y,config_.spawn_radius_units,config_.spawn_margin_units);
    position.spawn_slot = spawn.valid ? spawn.slot : 0;
    position.spawn_confidence = spawn.confidence;
    position.spawn_reason = spawn.reason;
    position.spawn_distance_units = spawn.distance_units;
    position.spawn_margin_units = spawn.margin_units;
    double current_z = std::numeric_limits<double>::quiet_NaN();
    if (spawn.valid) {
        const auto& slots = library_.spawns[position.map][position.team];
        const auto point = slots.find(spawn.slot);
        if (point != slots.end()) {
            current_z = point->second.z;
            position.has_candidate = true;
            position.candidate_x = point->second.x;
            position.candidate_y = point->second.y;
            position.candidate_z = point->second.z;
        }
    }
    position.nearby = find_nearby(library_,position.map,position.team,position.world_x,
        position.world_y,current_z,position.spawn_slot,config_.nearby_radius_units,5);
    reply.valid = true;
    reply.spawn_slot = position.spawn_slot;
    reply.confidence = position.spawn_confidence;
    latest_ = std::move(position);
    latest_received_ = now;
    latest_request_id_ = metadata.request_id;
    has_latest_ = true;
    condition_.notify_all();
    return reply;
}
std::optional<Position> Service::latest_locked(Clock::time_point now) const {
    if (!has_latest_) {
        Position empty;
        empty.reason = "尚无雷达位置";
        return empty;
    }
    auto result = latest_;
    result.age_ms = std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(now - latest_received_).count());
    if (result.valid && result.age_ms > config_.position_max_age_ms) {
        result.valid = false;
        result.reason = "雷达位置已过期，请重新抓帧";
    }
    return result;
}
std::optional<Position> Service::latest(Clock::time_point now) const {
    std::lock_guard lock(mutex_);
    return latest_locked(now);
}
std::string Service::position_json(Clock::time_point now) const {
    std::lock_guard lock(mutex_);
    const auto position = latest_locked(now);
    Json spawn_map = Json::array();
    if (position) {
        const auto calibration = calibrations_.find(position->map);
        const auto map_it = library_.spawns.find(position->map);
        if (calibration != calibrations_.end() && calibration->second.valid &&
            map_it != library_.spawns.end()) {
            const auto team_it = map_it->second.find(position->team);
            if (team_it != map_it->second.end()) {
                for (const auto& [slot,point] : team_it->second) {
                    const auto rx = world_to_radar_x(calibration->second,point.x);
                    const auto ry = world_to_radar_y(calibration->second,point.y);
                    if (std::isfinite(rx) && std::isfinite(ry))
                        spawn_map.push_back({{"slot",slot},{"x",rx},{"y",ry}});
                }
            }
        }
    }
    Json result{{"valid",position && position->valid},
        {"detected",position && position->detected},
        {"reason",position ? position->reason : std::string("尚无雷达位置")},
        {"map",position ? position->map : std::string{}},
        {"team",position ? position->team : std::string{}},
        {"x",position ? position->world_x : 0.0},{"y",position ? position->world_y : 0.0},
        {"radar_x",position ? position->radar_x : 0.0},
        {"radar_y",position ? position->radar_y : 0.0},
        {"yaw_screen",position ? position->yaw_screen_deg : 0.0},
        {"yaw_game",position ? position->yaw_game_deg : 0.0},
        {"raw_circle_x",position ? position->raw_circle_x : 0.0},
        {"raw_circle_y",position ? position->raw_circle_y : 0.0},
        {"anchor_corrected",position ? position->anchor_corrected : false},
        {"tip_x",position ? position->tip_x : 0.0},
        {"tip_y",position ? position->tip_y : 0.0},
        {"pair_distance",position ? position->pair_distance : 0.0},
        {"circle_area",position ? position->circle_area : 0},
        {"white_area",position ? position->white_area : 0},
        {"circle_count",position ? position->circle_count : 0},
        {"white_count",position ? position->white_count : 0},
        {"pair_count",position ? position->pair_count : 0},
        {"marker_b",position ? position->marker_b : 0},
        {"marker_g",position ? position->marker_g : 0},
        {"marker_r",position ? position->marker_r : 0},
        {"spawn_slot",position ? position->spawn_slot : 0},
        {"confidence",position ? position->spawn_confidence : std::string{}},
        {"spawn_reason",position ? position->spawn_reason : std::string{}},
        {"spawn_distance_units",position ? position->spawn_distance_units : 0.0},
        {"spawn_margin_units",position ? position->spawn_margin_units : 0.0},
        {"candidate",position && position->has_candidate ? Json{{"x",position->candidate_x},
            {"y",position->candidate_y},{"z",position->candidate_z}} : Json(nullptr)},
        {"spawn_map",std::move(spawn_map)},
        {"age_ms",position ? position->age_ms : 0},
        {"nearby",position ? nearby_json(position->nearby) : Json::array()}};
    return result.dump();
}
std::string Service::context_json(Clock::time_point now) {
    const auto request = active_request(now);
    std::lock_guard lock(mutex_);
    const auto position = latest_locked(now);
    Json request_json = Json(nullptr);
    if (request) request_json = {{"id",request->id},{"reason",request->reason},
        {"age_ms",std::chrono::duration_cast<std::chrono::milliseconds>(now - request->created_at).count()}};
    Json radar_json{{"available",position && position->valid},
        {"reason",position ? position->reason : std::string("尚无雷达位置")},
        {"age_ms",position ? position->age_ms : 0}};
    return Json{{"valid",!map_.empty()},{"map",map_},{"team",team_},
        {"round_phase",round_phase_name(phase_)},
        {"radar_request",request_json},{"radar",radar_json},
        {"enabled",config_.enabled}}.dump();
}
std::string Service::station_radar_json() const {
    try {
        const auto path = std::filesystem::u8path(config_.cache_root) / "station-radar.json";
        std::error_code error;
        if (!std::filesystem::exists(path,error) || error) return {};
        if (std::filesystem::file_size(path,error) > 8 * 1024 * 1024 || error) return {};
        std::ifstream input(path,std::ios::binary);
        if (!input) return {};
        return std::string(std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>());
    } catch (...) { return {}; }
}
bool Service::calibrate(const std::string& map, const std::string& team,
                        int first_slot, double first_rx, double first_ry,
                        int second_slot, double second_rx, double second_ry,
                        std::optional<std::pair<int,std::pair<double,double>>> third,
                        Calibration& result, std::string& error) {
    error.clear();
    const auto map_key = normalize_map_name(map);
    const auto team_key = normalize_team(team);
    if (map_key.empty() || team_key.empty()) {
        error = "标定需要有效的地图和阵营"; return false;
    }
    SpawnPoint first, second;
    if (!spawn_point(map_key,team_key,first_slot,first)) {
        error = "标定号位不在内置出生点表中"; return false;
    }
    if (!spawn_point(map_key,team_key,second_slot,second)) {
        error = "标定号位不在内置出生点表中"; return false;
    }
    const CalibrationPoint first_point{first_rx,first_ry,first.x,first.y};
    const CalibrationPoint second_point{second_rx,second_ry,second.x,second.y};
    std::optional<CalibrationPoint> third_point;
    if (third) {
        SpawnPoint point;
        if (!spawn_point(map_key,team_key,third->first,point)) {
            error = "第三验证号位不在出生点表中"; return false;
        }
        third_point = CalibrationPoint{third->second.first,third->second.second,point.x,point.y};
    }
    return calibrate_points(map_key,first_point,second_point,third_point,result,error);
}
bool Service::spawn_point(const std::string& map, const std::string& team, int slot,
                          SpawnPoint& point) const {
    const auto map_key = normalize_map_name(map);
    const auto team_key = normalize_team(team);
    std::lock_guard lock(mutex_);
    const auto map_it = library_.spawns.find(map_key);
    if (map_it == library_.spawns.end()) return false;
    const auto team_it = map_it->second.find(team_key);
    if (team_it == map_it->second.end()) return false;
    const auto slot_it = team_it->second.find(slot);
    if (slot_it == team_it->second.end()) return false;
    point = slot_it->second;
    return true;
}
bool Service::calibrate_points(const std::string& map, const CalibrationPoint& first,
                               const CalibrationPoint& second,
                               const std::optional<CalibrationPoint>& third,
                               Calibration& result, std::string& error) {
    error.clear();
    const auto map_key = normalize_map_name(map);
    if (map_key.empty()) { error = "标定需要有效的地图"; return false; }
    if (!std::isfinite(first.rx) || !std::isfinite(first.ry) ||
        !std::isfinite(second.rx) || !std::isfinite(second.ry) ||
        !std::isfinite(first.x) || !std::isfinite(first.y) ||
        !std::isfinite(second.x) || !std::isfinite(second.y)) {
        error = "标定坐标无效"; return false;
    }
    result = solve_two_point(first,second);
    if (!result.valid) { error = result.error; return false; }
    if (third) {
        if (!std::isfinite(third->rx) || !std::isfinite(third->ry) ||
            !std::isfinite(third->x) || !std::isfinite(third->y)) {
            error = "第三验证点坐标无效"; return false;
        }
        result.residual_px = residual_pixels(result,*third);
        if (result.residual_px > kMaximumResidualPixels) {
            error = "第三点残差超过2像素，请重新标定";
            result.valid = false;
            return false;
        }
    }
    result.valid = true;
    result.hud_fingerprint = config_.hud_fingerprint;
    std::lock_guard lock(mutex_);
    calibrations_[map_key] = result;
    save_calibrations_locked();
    return true;
}
void Service::save_calibrations_locked() const {
    try {
        Json document{{"schema_version",1},{"calibrations",Json::object()}};
        for (const auto& [map,calibration] : calibrations_) {
            if (!calibration.valid) continue;
            document["calibrations"][map] = {{"a",calibration.a},{"b",calibration.b},
                {"c",calibration.c},{"d",calibration.d},{"residual_px",calibration.residual_px},
                {"hud_fingerprint",calibration.hud_fingerprint},
                {"valid",true},{"verified",false},
                {"updated_at_unix_ms",std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()}};
        }
        const auto root = std::filesystem::u8path(config_.cache_root);
        std::error_code code;
        std::filesystem::create_directories(root,code);
        const auto temporary = root / "calibrations.json.tmp";
        const auto target = root / "calibrations.json";
        std::ofstream output(temporary,std::ios::binary | std::ios::trunc);
        output << document.dump(1);
        output.close();
        if (!output) return;
        if (!replace_file(temporary,target)) std::filesystem::remove(temporary,code);
    } catch (...) {}
}
std::optional<YawReading> Service::latest_yaw() {
    const auto now = Clock::now();
    std::lock_guard lock(mutex_);
    const auto position = latest_locked(now);
    if (!position || !position->valid) return std::nullopt;
    return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
        position->team,position->age_ms};
}
std::optional<Position> Service::latest_position() {
    return latest(Clock::now());
}
std::vector<std::uint8_t> Service::last_frame() const {
    std::lock_guard lock(mutex_);
    return last_frame_;
}
bool Service::set_spawn_verified(const std::string& map, const std::string& team, int slot,
                                 bool verified, std::string& error) {
    error.clear();
    const auto map_key = normalize_map_name(map);
    const auto team_key = normalize_team(team);
    if (map_key.empty() || team_key.empty() || slot <= 0) {
        error = "验证号位参数无效"; return false;
    }
    const auto short_map = map_key.starts_with("de_") ? map_key.substr(3) : map_key;
    std::lock_guard lock(mutex_);
    const auto path = std::filesystem::u8path(config_.cache_root) / "spawns.json";
    try {
        std::ifstream input(path,std::ios::binary);
        if (!input) { error = "出生点表不存在，无法写回验证结果"; return false; }
        Json document; input >> document;
        input.close();
        if (!document.is_object() || !document.contains("maps") || !document["maps"].is_object()) {
            error = "出生点表结构无效"; return false;
        }
        Json* maps = &document["maps"];
        std::string actual_map;
        if (maps->contains(map_key)) actual_map = map_key;
        else if (maps->contains(short_map)) actual_map = short_map;
        else { error = "出生点表没有该地图"; return false; }
        Json* teams = &(*maps)[actual_map];
        if (!teams->is_object()) { error = "出生点表地图结构无效"; return false; }
        std::string actual_team;
        for (const auto& candidate : {team_key, team_key == "T" ? std::string("t") : std::string("ct")}) {
            if (teams->contains(candidate)) { actual_team = candidate; break; }
        }
        if (actual_team.empty()) { error = "出生点表没有该阵营"; return false; }
        Json* slots = &(*teams)[actual_team];
        if (!slots->is_object()) { error = "出生点表阵营结构无效"; return false; }
        const auto slot_key = std::to_string(slot);
        if (!slots->contains(slot_key)) { error = "出生点表没有该号位"; return false; }
        auto& entry = (*slots)[slot_key];
        entry["verified"] = verified;
        entry["confidence"] = verified ? "high" : "low";
        entry["verified_by"] = "user";
        entry["verified_at_unix_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (!verified) entry["verification_failed"] = true;
        else entry.erase("verification_failed");
        const auto temporary = std::filesystem::u8path(config_.cache_root) / "spawns.json.tmp";
        {
            std::ofstream output(temporary,std::ios::binary | std::ios::trunc);
            output << document.dump(1) << '\n';
            output.close();
            if (!output) { error = "出生点表写回失败"; return false; }
        }
        std::error_code code;
        std::filesystem::rename(temporary,path,code);
        if (code) { error = "出生点表替换失败"; return false; }
        auto& memory = library_.spawns[map_key][team_key][slot];
        memory.verified = verified;
        memory.confidence = verified ? "high" : "low";
        if (has_latest_ && latest_.valid && latest_.map == map_key &&
            latest_.team == team_key && latest_.spawn_slot == slot)
            latest_.spawn_confidence = memory.confidence;
        return true;
    } catch (const std::exception& exception) {
        error = std::string("出生点表写回失败：") + exception.what();
        return false;
    }
}
bool Service::record_capture_note(const std::string& plan_id, std::string& error) {
    error.clear();
    if (plan_id.empty() || plan_id.size() > 256) { error = "采集记录缺少有效方案ID"; return false; }
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    const auto position = latest_locked(now);
    if (!position || !position->valid) {
        error = position ? position->reason : "尚无雷达位置";
        return false;
    }
    try {
        const auto root = std::filesystem::u8path(config_.cache_root);
        std::filesystem::create_directories(root);
        const auto path = root / "capture-notes.json";
        Json document = Json::array();
        if (std::filesystem::exists(path)) {
            std::ifstream input(path,std::ios::binary);
            if (input) {
                input >> document;
                if (!document.is_array()) document = Json::array();
            }
        }
        document.push_back({{"plan_id",plan_id},
            {"captured_at_unix_ms",std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()},
            {"map",position->map},{"team",position->team},
            {"x",position->world_x},{"y",position->world_y},
            {"radar_x",position->radar_x},{"radar_y",position->radar_y},
            {"yaw_screen",position->yaw_screen_deg},{"yaw_game",position->yaw_game_deg},
            {"spawn_slot",position->spawn_slot},
            {"spawn_distance_units",position->spawn_distance_units},
            {"confidence",position->spawn_confidence},
            {"age_ms",position->age_ms},{"hud_fingerprint",config_.hud_fingerprint}});
        if (document.size() > 1000) document.erase(document.begin(),document.begin() + (document.size() - 1000));
        const auto temporary = root / "capture-notes.json.tmp";
        std::ofstream output(temporary,std::ios::binary | std::ios::trunc);
        output << document.dump(1) << '\n';
        output.close();
        if (!output) { error = "采集记录写入失败"; return false; }
        if (!replace_file(temporary,path)) { error = "采集记录替换失败"; return false; }
        return true;
    } catch (const std::exception& exception) {
        error = std::string("采集记录失败：") + exception.what();
        return false;
    }
}
std::optional<YawReading> Service::request_yaw(std::chrono::milliseconds timeout) {
    const auto created = Clock::now();
    std::unique_lock lock(mutex_);
    const auto id = ++request_sequence_;
    pending_ = Request{id,"coarse",created};
    const auto deadline = created + std::max(std::chrono::milliseconds(1),timeout);
    while (Clock::now() < deadline) {
        // 菜单打开时 OBS 以 300ms 周期主动出帧，这些帧的 request_id 为 0；
        // 粗转只需要“请求之后的新鲜雷达帧”，不能再要求帧必须回显本次 id，
        // 否则画面明明在刷新也会被误判为抓帧超时。
        if (condition_.wait_until(lock,deadline,[&] {
                return has_latest_ && latest_received_ > created;
            })) break;
    }
    if (!has_latest_ || latest_received_ <= created) {
        // 粗转是低频请求，雷达 worker 可能刚好在请求窗口内没有新帧；只要
        // 最近一帧仍然很新，就允许用它做一次粗转，避免 300/600ms 的轮询
        // 相位差把整次找点判成“雷达不可用”。超过 750ms 仍按过期拒绝。
        if (pending_ && pending_->id == id) clear_pending_locked();
        const auto now = Clock::now();
        if (has_latest_ && now - latest_received_ <= std::chrono::milliseconds(750)) {
            const auto position = latest_locked(now);
            if (position && position->valid)
                return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
                    position->team,position->age_ms};
        }
        return std::nullopt;
    }
    if (pending_ && pending_->id == id) clear_pending_locked();
    const auto position = latest_locked(Clock::now());
    if (!position || !position->valid) return std::nullopt;
    return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
        position->team,position->age_ms};
}
}
