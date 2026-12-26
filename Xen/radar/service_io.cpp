#include "radar/service_internal.h"
#include "log/log.h"
#include "radar/radar.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <stdexcept>

#include <opencv2/imgcodecs.hpp>

namespace radar {

using service_detail::Json;
using service_detail::position_fields_json;
using service_detail::replace_file;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaximumFrameExports = 5000;

bool Service::load(std::string& error) {
    error.clear();
    const std::filesystem::path root = std::filesystem::u8path(config_.cache_root);
    std::error_code code;
    std::filesystem::create_directories(root,code);
    std::string library_error;
    std::lock_guard lock(mutex_);
    calibrations_.clear();
    confirmed_spawn_.reset();
    freeze_spawn_ = {};
    library_ = {};
    if (!load_library(root,library_,library_error)) {
        library_error_ = library_error;
        error = library_error;
    } else {
        library_error_.clear();
    }
    std::string movement_error;
    if (!load_movement_anchors(root,movement_anchors_,movement_error) && !movement_error.empty()) {
        LOG_WARN("radar", "{}", movement_error);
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
    LOG_INFO("radar", "雷达服务加载完成 map_calibrations={} movement_anchors={} ok={}",
             calibrations_.size(), movement_anchors_.size(), error.empty());
    return error.empty();
}
void Service::load_cached_background_locked(const std::string& map_key) {
    if (map_key.empty() || config_.cache_root.empty()) return;
    try {
        const auto path = std::filesystem::u8path(config_.cache_root) / "backgrounds" / (map_key + ".png");
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) return;
        cv::Mat loaded = cv::imread(path.string(), cv::IMREAD_GRAYSCALE);
        if (!loaded.empty() && loaded.type() == CV_8U) {
            bg_map_ = map_key;
            bg_gray_ = std::move(loaded);
            bg_saved_to_disk_ = true;
        }
    } catch (...) {}
}
void Service::save_cached_background_file(const std::string& map_key, const cv::Mat& bg) const {
    if (map_key.empty() || config_.cache_root.empty() || bg.empty() || bg.type() != CV_8U) return;
    try {
        const auto dir = std::filesystem::u8path(config_.cache_root) / "backgrounds";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) return;
        const auto tmp = dir / (map_key + ".tmp.png");
        const auto target = dir / (map_key + ".png");
        if (cv::imwrite(tmp.string(), bg)) {
            if (!replace_file(tmp, target)) std::filesystem::remove(tmp, ec);
        }
    } catch (...) {}
}
bool Service::needs_background_sample_locked(const std::string& map_key, const cv::Size& size,
                                               Clock::time_point now) const {
    if (map_key.empty() || size.width <= 0 || size.height <= 0) return false;
    if (bg_map_ != map_key || bg_gray_.empty() || bg_gray_.size() != size) return true;
    // 冻结阶段玩家位置固定，重复图标和同向光锥不能替换已就绪的静态底图。
    if (phase_==RoundPhase::FREEZETIME) return false;
    const auto elapsed_ms = last_bg_sample_time_ == Clock::time_point{}
        ? std::int64_t{100000}
        : std::chrono::duration_cast<std::chrono::milliseconds>(now - last_bg_sample_time_).count();
    const std::int64_t min_interval_ms = bg_samples_.size() < 5 ? 350 :
        (bg_samples_.size() < 15 ? 1200 : 4000);
    return elapsed_ms >= min_interval_ms;
}
bool Service::prepare_background_samples_locked(const std::string& map_key, const cv::Mat& gray,
                                                Clock::time_point now,
                                                std::vector<cv::Mat>& samples_out,
                                                bool& should_save_out) {
    samples_out.clear();
    should_save_out = false;
    if (map_key.empty() || gray.empty() || gray.type() != CV_8U) return false;
    if (bg_map_ != map_key) {
        bg_samples_.clear();
        bg_gray_.release();
        bg_saved_to_disk_ = false;
        last_bg_sample_time_ = {};
        bg_map_ = map_key;
        load_cached_background_locked(map_key);
    }
    if (!bg_gray_.empty() && bg_gray_.size() != gray.size()) {
        bg_samples_.clear();
        bg_gray_.release();
        bg_saved_to_disk_ = false;
    }
    const auto elapsed_ms = last_bg_sample_time_ == Clock::time_point{}
        ? std::int64_t{100000}
        : std::chrono::duration_cast<std::chrono::milliseconds>(now - last_bg_sample_time_).count();
    const std::int64_t min_interval_ms = bg_samples_.size() < 5 ? 350 :
        (bg_samples_.size() < 15 ? 1200 : 4000);
    if (elapsed_ms < min_interval_ms) return false;

    if (!bg_samples_.empty()) {
        if (bg_samples_.back().size() != gray.size()) {
            bg_samples_.clear();
        } else {
            cv::Mat diff;
            cv::absdiff(gray, bg_samples_.back(), diff);
            const double changed = static_cast<double>(cv::countNonZero(diff > 10)) /
                static_cast<double>(std::max(1, gray.rows * gray.cols));
            // 画面几乎完全静止时避免把同一静止光锥重复塞入缓冲洗掉底图；仅在初始不足 3 帧超时才放行。
            if (changed < 0.004 && !(bg_samples_.size() < 3 && elapsed_ms >= 2500)) return false;
        }
    }
    bg_samples_.push_back(gray.clone());
    if (bg_samples_.size() > 15) bg_samples_.pop_front();
    last_bg_sample_time_ = now;
    if (bg_samples_.size() < 3) return false;

    samples_out.assign(bg_samples_.begin(), bg_samples_.end());
    should_save_out = !bg_saved_to_disk_ && samples_out.size() >= 9;
    return true;
}
cv::Mat Service::compute_p25_background(const std::vector<cv::Mat>& samples) {
    if (samples.empty()) return {};
    const cv::Size size = samples.front().size();
    const std::size_t n = samples.size();
    const std::size_t rank = n / 4;
    cv::Mat next_bg(size, CV_8U);
    std::vector<unsigned char> buf(n);
    for (int y = 0; y < size.height; ++y) {
        auto* dst = next_bg.ptr<unsigned char>(y);
        for (int x = 0; x < size.width; ++x) {
            for (std::size_t k = 0; k < n; ++k) buf[k] = samples[k].ptr<unsigned char>(y)[x];
            std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(rank), buf.end());
            dst[x] = buf[rank];
        }
    }
    return next_bg;
}
void Service::update_background_sample(const std::string& map_key, const cv::Mat& gray,
                                       Clock::time_point now) {
    if (map_key.empty() || gray.empty() || gray.type() != CV_8U) return;
    // 跳过黑屏、购买菜单或计分板遮挡帧（正常小地图非黑像素占比约 0.20..0.82），在锁外完成统计。
    const double nonblack = static_cast<double>(cv::countNonZero(gray > 20)) /
        static_cast<double>(std::max(1, gray.rows * gray.cols));
    if (nonblack < 0.15 || nonblack > 0.85) return;

    std::vector<cv::Mat> samples;
    bool should_save = false;
    {
        std::lock_guard lock(mutex_);
        if (!prepare_background_samples_locked(map_key, gray, now, samples, should_save)) return;
    }
    // 全图 P25 低分位底图计算与磁盘 PNG 落盘全部移出 mutex_ 锁外。
    cv::Mat next_bg = compute_p25_background(samples);
    if (next_bg.empty()) return;
    if (should_save) save_cached_background_file(map_key, next_bg);
    std::lock_guard lock(mutex_);
    if (bg_map_ == map_key) {
        bg_gray_ = std::move(next_bg);
        if (should_save) bg_saved_to_disk_ = true;
    }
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
    if (map_key==map_) {
        confirmed_spawn_.reset();
        freeze_spawn_ = {};
    }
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
bool Service::export_frame_snapshot(std::string& frame_path,std::string& metadata_path,
                                    std::string& error) const {
    error.clear();
    std::vector<std::uint8_t> frame;
    Position position;
    Clock::time_point received{};
    RoundPhase phase = RoundPhase::UNKNOWN;
    {
        std::lock_guard lock(mutex_);
        if (last_frame_.empty()) { error = "尚无雷达帧"; return false; }
        if (!has_latest_) { error = "尚无雷达位置"; return false; }
        frame = last_frame_;
        position = latest_;
        received = latest_received_;
        phase = phase_;
    }
    const auto now = Clock::now();
    position.age_ms = std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(now - received).count());
    const auto root = std::filesystem::u8path(config_.cache_root) / "frame-samples";
    std::error_code code;
    std::filesystem::create_directories(root,code);
    if (code) {
        error = "雷达帧样本目录创建失败：" + code.message();
        return false;
    }
    std::size_t samples = 0;
    for (std::filesystem::directory_iterator it(root,code), end;
         !code && it != end; it.increment(code)) {
        const auto& entry = *it;
        if (entry.is_regular_file(code) && !code &&
            entry.path().extension() == ".jpg") ++samples;
    }
    if (code) {
        error = "雷达帧样本目录读取失败：" + code.message();
        return false;
    }
    if (samples >= kMaximumFrameExports) {
        error = "雷达帧样本已达上限，请先清理 frame-samples"; return false;
    }
    static std::atomic<std::uint64_t> sequence{0};
    const auto unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto name = std::to_string(unix_ms) + "-" +
        std::to_string(sequence.fetch_add(1,std::memory_order_relaxed) + 1);
    const auto frame_file = root / (name + ".jpg");
    const auto metadata_file = root / (name + ".json");
    try {
        {
            std::ofstream output(frame_file,std::ios::binary | std::ios::trunc);
            output.write(reinterpret_cast<const char*>(frame.data()),
                static_cast<std::streamsize>(frame.size()));
            output.close();
            if (!output) throw std::runtime_error("雷达帧文件写入失败");
        }
        const Json metadata{{"schema_version",1},
            {"saved_at_unix_ms",unix_ms},
            {"frame_age_ms",position.age_ms},
            {"frame",frame_file.filename().string()},
            {"round_phase",round_phase_name(phase)},
            {"position",position_fields_json(position)}};
        const auto temporary = root / (name + ".json.tmp");
        {
            std::ofstream output(temporary,std::ios::binary | std::ios::trunc);
            output << metadata.dump(1) << '\n';
            output.close();
            if (!output) throw std::runtime_error("雷达帧元数据写入失败");
        }
        std::filesystem::rename(temporary,metadata_file,code);
        if (code) {
            std::filesystem::remove(temporary,code);
            throw std::runtime_error("雷达帧元数据替换失败");
        }
        frame_path = frame_file.string();
        metadata_path = metadata_file.string();
        return true;
    } catch (const std::exception& exception) {
        std::filesystem::remove(frame_file,code);
        std::filesystem::remove(root / (name + ".json.tmp"),code);
        error = std::string("雷达帧样本保存失败：") + exception.what();
        return false;
    }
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
        if (map_key==map_ && team_key==team_ && !verified) {
            confirmed_spawn_.reset();
            freeze_spawn_ = {};
        }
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

} // namespace radar
