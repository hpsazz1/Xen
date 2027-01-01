#ifndef RADAR_POSITION_H
#define RADAR_POSITION_H

#include "radar/anchors.h"
#include "radar/radar.h"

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
    // 正式雷达位置：朝向无关的亚像素玩家锚点（fit_anchor），经重标定 calibration 换算世界坐标。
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
    int candidate_players = 0;
    double fov_cone_score = 0;
    bool self_color_locked = false;
    int self_color_b = 0, self_color_g = 0, self_color_r = 0;
    // 只读诊断：亚像素拟合圆中心、半径、残差、边缘点数、去几何偏移后的
    // 玩家锚点，以及由白尖两侧直线交点得到的只读亚像素白尖/yaw。
    bool refined = false;
    double fit_circle_x = 0, fit_circle_y = 0;
    double fit_radius = 0, fit_residual = 0;
    int fit_edges = 0;
    double fit_anchor_x = 0, fit_anchor_y = 0;
    double fit_reference_x = 0, fit_reference_y = 0;
    bool fit_tip_valid = false;
    double fit_tip_x = 0, fit_tip_y = 0;
    double fit_yaw_screen_deg = 0;
    int spawn_slot = 0;
    std::string spawn_confidence;
    std::string spawn_reason;
    double spawn_distance_units = 0;
    double spawn_margin_units = 0;
    bool has_candidate = false;
    double candidate_x = 0, candidate_y = 0, candidate_z = 0;
    std::int64_t age_ms = 0;
    // 每次 submit_frame 单调递增，用于身法闭环确认已收到松键后的全新雷达帧。
    std::uint64_t frame_seq = 0;
    std::vector<Nearby> nearby;
    std::vector<TeammateMarker> teammates;
    bool teammate_in_front_cone = false;
};
}

#endif
