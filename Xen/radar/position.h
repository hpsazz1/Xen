#ifndef RADAR_POSITION_H
#define RADAR_POSITION_H

#include "radar/anchors.h"

#include <cstdint>
#include <string>
#include <vector>

namespace radar {
struct Position {
    bool valid = false;
    // 即使尚未标定，也保留检测到的雷达像素，供标定页取点。
    bool detected = false;
    std::string reason;
    std::string map, team;
    double radar_x = 0, radar_y = 0;
    double world_x = 0, world_y = 0;
    double yaw_screen_deg = 0, yaw_game_deg = 0;
    // 只读诊断：保留检测器原始色块/白尖/图标颜色，不参与站位门禁或控制输出。
    double raw_circle_x = 0, raw_circle_y = 0;
    bool anchor_corrected = false;
    double tip_x = 0, tip_y = 0;
    double pair_distance = 0;
    int circle_area = 0, white_area = 0;
    int circle_count = 0, white_count = 0, pair_count = 0;
    int marker_b = 0, marker_g = 0, marker_r = 0;
    int spawn_slot = 0;
    std::string spawn_confidence;
    std::string spawn_reason;
    double spawn_distance_units = 0;
    double spawn_margin_units = 0;
    bool has_candidate = false;
    double candidate_x = 0, candidate_y = 0, candidate_z = 0;
    std::int64_t age_ms = 0;
    std::vector<Nearby> nearby;
};
}

#endif
