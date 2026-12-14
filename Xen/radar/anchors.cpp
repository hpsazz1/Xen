#include "radar/anchors.h"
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
double number_or(const Json& object, const char* key, double fallback = 0) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number()) return fallback;
    const double value = it->get<double>();
    return std::isfinite(value) ? value : fallback;
}
int integer_or(const Json& object, const char* key, int fallback = 0) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return fallback;
    return it->get<int>();
}
std::string string_or(const Json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
Json read_document(const std::filesystem::path& path) {
    std::ifstream input(path,std::ios::binary);
    if (!input) throw std::runtime_error("文件不存在或不可读");
    Json document;
    input >> document;
    return document;
}
}
bool load_library(const std::filesystem::path& cache_root, Library& library, std::string& error) {
    library = {};
    error.clear();
    const auto anchors_path = cache_root / "anchors.json";
    const auto spawns_path = cache_root / "spawns.json";
    std::string anchors_error;
    try {
        const auto document = read_document(anchors_path);
        if (!document.is_object() || !document.contains("anchors") || !document["anchors"].is_array())
            throw std::runtime_error("anchors.json 结构无效");
        for (const auto& item : document["anchors"]) {
            if (!item.is_object()) continue;
            Anchor anchor;
            anchor.id = string_or(item,"id");
            anchor.source = string_or(item,"source");
            anchor.map = normalize_map_name(string_or(item,"map"));
            anchor.team = normalize_team(string_or(item,"team"));
            anchor.utility_type = string_or(item,"utility_type");
            anchor.verification = string_or(item,"verification");
            anchor.destination_name = string_or(item,"destination_name");
            anchor.plan_id = string_or(item,"plan_id");
            anchor.x = number_or(item,"x");
            anchor.y = number_or(item,"y");
            anchor.z = number_or(item,"z");
            anchor.has_angles = item.contains("yaw") && item["yaw"].is_number();
            anchor.yaw = number_or(item,"yaw");
            anchor.pitch = number_or(item,"pitch");
            anchor.spawn_slot = integer_or(item,"spawn_slot");
            const auto priority = item.find("spawn_priority");
            anchor.spawn_priority = priority == item.end() || priority->is_null() ? -1 :
                (priority->is_boolean() && priority->get<bool>() ? 1 : 0);
            anchor.verified = item.value("verified",false);
            anchor.valid = item.value("valid",false) && !anchor.map.empty() && !anchor.id.empty() &&
                std::isfinite(anchor.x) && std::isfinite(anchor.y);
            library.anchors.push_back(std::move(anchor));
        }
    } catch (const std::exception& exception) {
        anchors_error = std::string("雷达锚点索引读取失败：") + exception.what();
        library.anchors.clear();
    }
    try {
        const auto document = read_document(spawns_path);
        if (!document.is_object() || !document.contains("maps") || !document["maps"].is_object())
            throw std::runtime_error("spawns.json 结构无效");
        for (const auto& [raw_map,teams] : document["maps"].items()) {
            if (!teams.is_object()) continue;
            const auto map = normalize_map_name(raw_map);
            for (const auto& [raw_team,slots] : teams.items()) {
                const auto team = normalize_team(raw_team);
                if (team.empty() || !slots.is_object()) continue;
                for (const auto& [raw_slot,value] : slots.items()) {
                    if (!value.is_object()) continue;
                    int slot = 0;
                    try { slot = std::stoi(raw_slot); }
                    catch (...) { continue; }
                    if (slot <= 0) continue;
                    SpawnPoint point;
                    point.slot = slot;
                    point.x = number_or(value,"x");
                    point.y = number_or(value,"y");
                    point.z = number_or(value,"z");
                    point.samples = integer_or(value,"samples");
                    point.verified = value.value("verified",false);
                    point.confidence = string_or(value,"confidence");
                    if (point.confidence.empty()) point.confidence = point.verified ? "high" : "low";
                    if (!std::isfinite(point.x) || !std::isfinite(point.y)) continue;
                    library.spawns[map][team][slot] = point;
                }
            }
        }
    } catch (const std::exception& exception) {
        library.spawns.clear();
        error = std::string("雷达出生点表读取失败：") + exception.what();
        return false;
    }
    // 锚点缺失只影响附近推荐，不能连带丢弃出生点表。
    if (!anchors_error.empty()) error = anchors_error;
    return error.empty();
}
SpawnMatch match_spawn(const Library& library, const std::string& map, const std::string& team,
                       double x, double y, double radius_units, double margin_units) {
    SpawnMatch result;
    const auto map_key = normalize_map_name(map);
    const auto team_key = normalize_team(team);
    const auto map_it = library.spawns.find(map_key);
    if (map_it == library.spawns.end()) {
        result.reason = "该地图没有内置出生点表"; return result;
    }
    const auto team_it = map_it->second.find(team_key);
    if (team_key.empty() || team_it == map_it->second.end() || team_it->second.empty()) {
        result.reason = "该地图/阵营没有内置出生点表"; return result;
    }
    struct Candidate { const SpawnPoint* point; double distance; };
    std::vector<Candidate> candidates;
    for (const auto& [slot,point] : team_it->second)
        candidates.push_back({&point,std::hypot(point.x - x,point.y - y)});
    std::sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.point->slot < b.point->slot;
    });
    if (candidates.empty() || candidates.front().distance > radius_units) {
        result.reason = "距最近已知出生点超过" + std::to_string(static_cast<int>(radius_units)) + "单位";
        return result;
    }
    const double best = candidates.front().distance;
    const double second = candidates.size() > 1 ? candidates[1].distance :
        std::numeric_limits<double>::infinity();
    if (candidates.size() > 1 && second - best < margin_units) {
        result.reason = "相邻出生点间距不足，无法确定号位";
        result.distance_units = best;
        result.margin_units = second - best;
        return result;
    }
    result.valid = true;
    result.slot = candidates.front().point->slot;
    result.distance_units = best;
    result.margin_units = std::isfinite(second) ? second - best : second;
    result.confidence = candidates.front().point->confidence.empty()
        ? (candidates.front().point->verified ? "high" : "low") : candidates.front().point->confidence;
    if (!candidates.front().point->verified) result.reason = "出生点未人工验证，仅作低置信候选";
    return result;
}
std::vector<Nearby> find_nearby(const Library& library, const std::string& map,
                                const std::string& team, double x, double y, double z,
                                int spawn_slot, double radius_units, int limit) {
    std::vector<Nearby> result;
    const auto map_key = normalize_map_name(map);
    const auto team_key = normalize_team(team);
    if (map_key.empty() || team_key.empty() || limit <= 0) return result;
    for (const auto& anchor : library.anchors) {
        if (!anchor.valid || anchor.map != map_key || anchor.team != team_key) continue;
        const double distance = std::hypot(anchor.x - x,anchor.y - y);
        if (!std::isfinite(distance) || distance > radius_units) continue;
        Nearby item;
        item.id = anchor.id;
        item.name = anchor.destination_name.empty() ? anchor.id : anchor.destination_name;
        item.utility_type = anchor.utility_type;
        item.source = anchor.source;
        item.plan_id = anchor.plan_id;
        item.verified = anchor.verified;
        item.distance_units = distance;
        item.z = anchor.z;
        item.spawn_slot = anchor.spawn_slot;
        // by-map 的 spawn_slot 是 nades.ai 编号，不是游戏实际号位；只让现役方案
        // 参与同号位置顶，避免备用库把实际号位推荐压下去。
        item.same_slot = anchor.source == "plan" && spawn_slot > 0 &&
            anchor.spawn_slot == spawn_slot;
        // 2D 雷达不能证明上下层；只有拿到当前 z 时才提示“不同层”。
        item.different_layer = std::isfinite(z) && std::abs(anchor.z - z) > 200.0;
        result.push_back(std::move(item));
    }
    std::sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
        if (a.same_slot != b.same_slot) return a.same_slot;
        if ((a.source == "plan") != (b.source == "plan")) return a.source == "plan";
        if (a.distance_units != b.distance_units) return a.distance_units < b.distance_units;
        return a.id < b.id;
    });
    if (result.size() > static_cast<std::size_t>(limit)) result.resize(static_cast<std::size_t>(limit));
    return result;
}
}
