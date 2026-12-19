#ifndef RADAR_MOVEMENT_ANCHORS_H
#define RADAR_MOVEMENT_ANCHORS_H

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace radar {

struct MovementAnchor {
    std::string id;
    std::string group;
    std::string name;
    std::string map;
    std::string plan_file;
    std::string required_weapon = "knife";
    double x = 0, y = 0, z = 0;
    double yaw = 0;
    double radar_x = 0, radar_y = 0;
    double pos_tolerance_u = 3.5;
    double yaw_tolerance_deg = 1.0;
    double recommend_radius_u = 220.0;
    double walk_radius_u = 160.0;
    // "stationary"=停稳起跑，"flying"=不停顿 Pure-Pursuit 行进间满速切入起跳门控点，
    // "corner_snap"=先水平预转锁准朝向，再按 snap_mask 顶死实体墙角 snap_ms ms 后零误差起跑。
    std::string entry_mode = "stationary";
    double gate_x = 0.0, gate_y = 0.0;
    double lead_ms = 24.0;
    double min_runway_u = 72.0;
    int snap_mask = 0;
    int snap_ms = 350;
    bool allow_auto_walk = true;
    bool enabled = true;
    bool verified = false;
    bool valid = false;
};

struct MovementAnchorMatch {
    MovementAnchor anchor;
    double distance_units = 0;
};

// 从 cache_root/movement-anchors.json 读取身法锚点表；文件不存在时清空列表并返回 true。
bool load_movement_anchors(const std::filesystem::path& cache_root,
                           std::vector<MovementAnchor>& anchors,
                           std::string& error);

// 在当前地图与坐标下返回全部命中 recommend_radius_u 的有效身法候选（同 group 仅保留最近者，按 id 稳定排序），
// 供同区域多身法点位按 ']' 键循环切换。
std::vector<MovementAnchorMatch> select_movement_anchors(
    const std::vector<MovementAnchor>& anchors,
    const std::string& map,
    double x,
    double y);

// 在当前地图与坐标下挑选最近的有效身法锚点（需满足 distance <= recommend_radius_u）。
// 同组含远/近多锚点时自动优先最近者，玩家走过远起点即可直接衔接近起点。
std::optional<MovementAnchorMatch> select_movement_anchor(
    const std::vector<MovementAnchor>& anchors,
    const std::string& map,
    double x,
    double y);

} // namespace radar

#endif
