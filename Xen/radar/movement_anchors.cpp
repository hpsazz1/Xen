#include "radar/movement_anchors.h"
#include "radar/radar.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace radar {
namespace {
using Json = nlohmann::json;

double num_or(const Json& obj, const char* key, double fallback) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    return std::isfinite(v) ? v : fallback;
}

std::string str_or(const Json& obj, const char* key, const char* fallback = "") {
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

bool safe_plan_filename(const std::string& name) {
    if (name.empty() || name.size() > 256) return false;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find("..") != std::string::npos) return false;
    return name.ends_with(".json");
}
} // namespace

bool load_movement_anchors(const std::filesystem::path& cache_root,
                           std::vector<MovementAnchor>& anchors,
                           std::string& error) {
    anchors.clear();
    error.clear();
    const auto path = cache_root / "movement-anchors.json";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return true;
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("movement-anchors.json 不可读");
        Json doc;
        input >> doc;
        if (!doc.is_object() || !doc.contains("anchors") || !doc["anchors"].is_array())
            throw std::runtime_error("movement-anchors.json 缺少 anchors 数组");
        for (const auto& item : doc["anchors"]) {
            if (!item.is_object()) continue;
            MovementAnchor a;
            a.id = str_or(item, "id");
            a.group = str_or(item, "group");
            a.name = str_or(item, "name");
            a.map = normalize_map_name(str_or(item, "map"));
            a.plan_file = str_or(item, "plan_file");
            a.required_weapon = str_or(item, "required_weapon", "knife");
            a.x = num_or(item, "x", std::numeric_limits<double>::quiet_NaN());
            a.y = num_or(item, "y", std::numeric_limits<double>::quiet_NaN());
            a.z = num_or(item, "z", 0.0);
            a.yaw = num_or(item, "yaw", std::numeric_limits<double>::quiet_NaN());
            a.radar_x = num_or(item, "radar_x", 0.0);
            a.radar_y = num_or(item, "radar_y", 0.0);
            a.pos_tolerance_u = std::clamp(num_or(item, "pos_tolerance_u", 3.5), 1.0, 20.0);
            a.yaw_tolerance_deg = std::clamp(num_or(item, "yaw_tolerance_deg", 1.0), 0.2, 10.0);
            a.recommend_radius_u = std::clamp(num_or(item, "recommend_radius_u", 220.0), 20.0, 600.0);
            a.walk_radius_u = std::clamp(num_or(item, "walk_radius_u", 160.0), 10.0, 400.0);
            a.entry_mode = str_or(item, "entry_mode", "stationary");
            if (a.entry_mode != "flying" && a.entry_mode != "corner_snap")
                a.entry_mode = "stationary";
            a.gate_x = num_or(item, "gate_x", a.x);
            a.gate_y = num_or(item, "gate_y", a.y);
            a.lead_ms = std::clamp(num_or(item, "lead_ms", 24.0), 0.0, 120.0);
            a.min_runway_u = std::clamp(num_or(item, "min_runway_u", 72.0), 30.0, 200.0);
            a.snap_mask = std::clamp(static_cast<int>(std::lround(num_or(item, "snap_mask", 0.0))), 0, 15);
            a.snap_ms = std::clamp(static_cast<int>(std::lround(num_or(item, "snap_ms", 350.0))), 80, 1200);
            a.allow_auto_walk = item.value("allow_auto_walk", true);
            a.enabled = item.value("enabled", true);
            a.verified = item.value("verified", false);
            a.valid = a.enabled && !a.id.empty() && !a.map.empty() && safe_plan_filename(a.plan_file) &&
                std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.yaw) &&
                std::isfinite(a.gate_x) && std::isfinite(a.gate_y);
            if (a.name.empty()) a.name = a.id;
            if (a.valid) anchors.push_back(std::move(a));
        }
        return true;
    } catch (const std::exception& ex) {
        anchors.clear();
        error = std::string("身法雷达锚点读取失败：") + ex.what();
        return false;
    }
}

std::vector<MovementAnchorMatch> select_movement_anchors(
    const std::vector<MovementAnchor>& anchors,
    const std::string& map,
    double x,
    double y) {
    std::vector<MovementAnchorMatch> out;
    if (!std::isfinite(x) || !std::isfinite(y)) return out;
    const auto map_key = normalize_map_name(map);
    if (map_key.empty()) return out;
    for (const auto& anchor : anchors) {
        if (!anchor.valid || anchor.map != map_key) continue;
        const double dist = std::hypot(anchor.x - x, anchor.y - y);
        if (!std::isfinite(dist) || dist > anchor.recommend_radius_u) continue;
        if (!anchor.group.empty()) {
            bool merged = false;
            for (auto& existing : out) {
                if (existing.anchor.group == anchor.group) {
                    if (dist < existing.distance_units ||
                        (dist == existing.distance_units && anchor.id < existing.anchor.id)) {
                        existing = MovementAnchorMatch{anchor, dist};
                    }
                    merged = true;
                    break;
                }
            }
            if (merged) continue;
        }
        out.push_back(MovementAnchorMatch{anchor, dist});
    }
    std::sort(out.begin(), out.end(), [](const MovementAnchorMatch& a, const MovementAnchorMatch& b) {
        if (a.anchor.id != b.anchor.id) return a.anchor.id < b.anchor.id;
        return a.distance_units < b.distance_units;
    });
    return out;
}

std::optional<MovementAnchorMatch> select_movement_anchor(
    const std::vector<MovementAnchor>& anchors,
    const std::string& map,
    double x,
    double y) {
    const auto candidates = select_movement_anchors(anchors, map, x, y);
    if (candidates.empty()) return std::nullopt;
    const auto best = std::min_element(candidates.begin(), candidates.end(),
        [](const MovementAnchorMatch& a, const MovementAnchorMatch& b) {
            if (a.distance_units != b.distance_units) return a.distance_units < b.distance_units;
            return a.anchor.id < b.anchor.id;
        });
    return *best;
}

} // namespace radar
