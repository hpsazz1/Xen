#include "radar/service_internal.h"
#include "radar/detector.h"

#include <algorithm>
#include <array>
#include <cmath>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace radar {
namespace service_detail {

const PlayerColor* player_color(std::string_view name) {
    for (const auto& color : kPlayerColors)
        if (name==color.name) return &color;
    return nullptr;
}

// 479px 面板上的 C4 为约 20×13 的同色横框。右上有深屏，左侧字样和屏幕下缘
// 仍在同一色相内。比较局部亮度比而非预定义玩家色，白色落包单独处理。
BombMarker bomb_near(const cv::Mat& frame, cv::Point origin, int range) {
    BombMarker best;
    const auto peak = [](const auto& p) -> double {return std::max({p[0],p[1],p[2]});};
    // JPEG 色度采样会让小块深屏的单通道峰值接近外框。用 BT.601 亮度比较内部明暗，
    // 颜色归属、外框一致性、白包和最低可见度仍使用原始通道。
    const auto luma = [](const auto& p) {return 0.114*p[0]+0.587*p[1]+0.299*p[2];};
    for (int y=std::max(8,origin.y-range); y<=std::min(frame.rows-9,origin.y+range); ++y) {
        for (int x=std::max(10,origin.x-range); x<=std::min(frame.cols-11,origin.x+range); ++x) {
            const auto at = [&](int dx, int dy) {return frame.at<cv::Vec3b>(y+dy,x+dx);};
            if (peak(at(4,-6))<102 || luma(at(4,-3))>luma(at(4,-6))*0.85) continue;
            cv::Vec3d tint;
            for (int dx : {-8,-4,0,4,8})
                tint += cv::Vec3d(at(dx,-6))+cv::Vec3d(at(dx,4));
            tint *= 0.1;
            const double high = peak(tint);
            if (high<110) continue;
            int rim = 0;
            for (int dx : {-8,-4,0,4,8})
                for (int dy : {-6,4})
                    if (cv::norm(cv::Vec3d(at(dx,dy))-tint)<53) ++rim;
            if (rim<9) continue;
            double screen=0, surround=0, letters=0, letter_rim=0;
            for (int dx=2;dx<=6;++dx) {
                for (int dy=-5;dy<=-2;++dy) screen+=luma(at(dx,dy));
                surround+=luma(at(dx,0))+luma(at(dx,-6));
                for (int dy=-3;dy<=0;++dy) letters+=luma(at(dx-10,dy));
                letter_rim+=luma(at(dx-10,-6))+luma(at(dx-10,4));
            }
            screen/=20; surround/=10; letters/=20; letter_rim/=10;
            const double brightness=luma(tint);
            const double score=(surround-screen)/brightness;
            // 右侧亮边可能来自相邻圆盘，左侧字形也必须比同侧边框暗。
            if (score<0.18 || score<=best.contrast || screen<0.23*brightness ||
                letters>std::min(brightness,letter_rim)*0.96 ||
                peak(at(9,-3))<high*0.75 || peak(at(0,-3))<high*0.72) continue;
            const bool neutral = high-std::min({tint[0],tint[1],tint[2]})<42;
            if (neutral && high<202) continue;
            best={{x,y},tint,score,neutral};
        }
    }
    return best;
}

// 当前 HUD 的圆盘直径约 20px。使用与局部锁色分割相同的色差尺度，跳过白尖和暗背景。
// 各号位独立计数，让相交区域同时计入两边，只有不重叠部分能拉开差距。
int spawn_color_support(const cv::Mat& frame, double x, double y, const cv::Vec3d& color) {
    constexpr int radius = 10;
    if (!(x >= radius && y >= radius && x < frame.cols-radius && y < frame.rows-radius)) return 0;
    int count = 0;
    for (int row = static_cast<int>(std::ceil(y-radius)); row <= y+radius; ++row) {
        const auto* pixels = frame.ptr<cv::Vec3b>(row);
        for (int col = static_cast<int>(std::ceil(x-radius)); col <= x+radius; ++col) {
            if ((row-y)*(row-y) + (col-x)*(col-x) > radius*radius) continue;
            const auto& p = pixels[col];
            const int high = std::max({p[0],p[1],p[2]});
            if (high <= 95 || high-std::min({p[0],p[1],p[2]}) <= 40) continue;
            const cv::Vec3d delta = cv::Vec3d(p) - color;
            if (delta.dot(delta) <= 62.0*62.0) ++count;
        }
    }
    return count;
}

DenseIdentity dense_identity(const cv::Mat& frame, const cv::Mat& background,
                             const std::vector<std::pair<int,cv::Point2d>>& points) {
    if (points.empty()) return {};
    std::array<SpawnEvidence,kPlayerColors.size()> supports{};
    for (const auto& [slot,p] : points) {
        for (std::size_t i=0; i<supports.size(); ++i)
            supports[i].observe(slot,spawn_color_support(frame,p.x,p.y,kPlayerColors[i].bgr));
    }
    // 只剩一个白尖也可能是重叠，检查盘面颜色数量而非白尖配对数量；
    // 密集出生点被队友覆盖约 70% 时仅露 24~45px 月牙弧，允许进入光锥联合判定。
    if (std::count_if(supports.begin(),supports.end(),[](const auto& s){ return s.best>=24; })<2)
        return {};
    DenseIdentity result;
    result.dense=true;
    int winner=0;
    double best=0,second=0;
    for (const auto& [slot,p] : points) {
        const double score=detail::spawn_cone_score(frame,background,p);
        if (score>best) {
            second=best;
            best=score;
            winner=slot;
            result.center=p;
        } else {
            second=std::max(second,score);
        }
    }
    if (best<17 || best-second<4) return result;
    result.cone_slot=winner;
    for (std::size_t i=0; i<supports.size(); ++i) {
        if (supports[i].slot!=winner) continue;
        // 密集出生点被队友半遮挡时仅露 24~79px 月牙弧；白色视野光锥已明确指向同一号位时，
        // 允许凭唯一月牙弧完成首局自身颜色学习，避免冻结期反复等待 7~13 秒才锁色。
        const bool crescent_corroborated = supports[i].best >= 24 &&
            supports[i].best - supports[i].second >= std::max(6, supports[i].best / 10);
        if (!supports[i].distinct() && !crescent_corroborated) continue;
        if (result.color) {
            result.color=nullptr; // 两种颜色均指向光锥顶点，等待独立证据。
            return result;
        }
        result.color=&kPlayerColors[i];
    }
    return result;
}

Json nearby_json(const std::vector<Nearby>& values) {
    Json result = Json::array();
    for (const auto& value : values)
        result.push_back({{"id",value.id},{"name",value.name},{"utility_type",value.utility_type},
            {"distance_units",value.distance_units},{"spawn_slot",value.spawn_slot},
            {"same_slot",value.same_slot},{"different_layer",value.different_layer},
            {"source",value.source},{"plan_id",value.plan_id},{"verified",value.verified}});
    return result;
}
Json position_fields_json(const Position& position) {
    Json result{{"valid",position.valid},
        {"detected",position.detected},
        {"reason",position.reason},
        {"map",position.map},
        {"team",position.team},
        {"x",position.world_x},{"y",position.world_y},
        {"radar_x",position.radar_x},
        {"radar_y",position.radar_y},
        {"yaw_screen",position.yaw_screen_deg},
        {"yaw_game",position.yaw_game_deg},
        {"raw_circle_x",position.raw_circle_x},
        {"raw_circle_y",position.raw_circle_y},
        {"anchor_corrected",position.anchor_corrected},
        {"tip_x",position.tip_x},
        {"tip_y",position.tip_y},
        {"pair_distance",position.pair_distance},
        {"circle_area",position.circle_area},
        {"white_area",position.white_area},
        {"circle_count",position.circle_count},
        {"white_count",position.white_count},
        {"pair_count",position.pair_count},
        {"marker_b",position.marker_b},
        {"marker_g",position.marker_g},
        {"marker_r",position.marker_r},
        {"candidate_players",position.candidate_players},
        {"teammate_count",static_cast<int>(position.teammates.size())},
        {"teammate_in_front_cone",position.teammate_in_front_cone},
        {"fov_cone_score",position.fov_cone_score},
        {"self_color_locked",position.self_color_locked},
        {"self_color_bgr",position.self_color_locked
            ? Json{position.self_color_b,position.self_color_g,position.self_color_r}
            : Json(nullptr)},
        {"refined",position.refined},
        {"fit_circle_x",position.fit_circle_x},
        {"fit_circle_y",position.fit_circle_y},
        {"fit_radius",position.fit_radius},
        {"fit_residual",position.fit_residual},
        {"fit_edges",position.fit_edges},
        {"fit_anchor_x",position.fit_anchor_x},
        {"fit_anchor_y",position.fit_anchor_y},
        {"fit_reference_x",position.fit_reference_x},
        {"fit_reference_y",position.fit_reference_y},
        {"fit_tip_valid",position.fit_tip_valid},
        {"fit_tip_x",position.fit_tip_x},
        {"fit_tip_y",position.fit_tip_y},
        {"fit_yaw_screen",position.fit_yaw_screen_deg},
        {"spawn_slot",position.spawn_slot},
        {"confidence",position.spawn_confidence},
        {"spawn_reason",position.spawn_reason},
        {"spawn_distance_units",position.spawn_distance_units},
        {"spawn_margin_units",position.spawn_margin_units},
        {"candidate",position.has_candidate ? Json{{"x",position.candidate_x},
            {"y",position.candidate_y},{"z",position.candidate_z}} : Json(nullptr)},
        {"age_ms",position.age_ms}};
    return result;
}
// Windows 的 std::filesystem::rename 不覆盖已有目标；优先使用 MoveFileExW
// 原子替换并落盘，失败后再降级为删除旧文件并改名。
bool replace_file(const std::filesystem::path& source, const std::filesystem::path& target) {
#ifdef _WIN32
    if (MoveFileExW(source.c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
#endif
    std::error_code code;
    std::filesystem::rename(source,target,code);
    if (!code) return true;
    std::filesystem::remove(target,code);
    code.clear();
    std::filesystem::rename(source,target,code);
    return !code;
}

} // namespace service_detail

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

} // namespace radar
