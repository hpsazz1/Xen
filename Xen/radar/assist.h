#ifndef RADAR_ASSIST_H
#define RADAR_ASSIST_H

#include "radar/position.h"

#include <chrono>
#include <optional>
#include <string>

namespace radar {
// 出生表中的固定站位，与当前帧的坐标、朝向和测量质量无关。
struct ConfirmedSpawn {
    std::string map, team;
    int slot = 0;
    double x = 0, y = 0;
    std::uint64_t generation = 0;
    // 同阵营最近相邻点间距的一半，仅校验库中方案与编号的静态归属。
    double binding_radius = 0;
};
struct YawReading {
    double yaw_screen_deg = 0;
    double yaw_game_deg = 0;
    std::string map, team;
    std::int64_t age_ms = 0;
};

// debug_session 只依赖这个只读接口：应用层负责抓帧，雷达模块负责返回 yaw。
// 没有雷达、没有标定或帧超时都必须返回空，由调用方跳过并记录 evidence。
class Assist {
public:
    virtual ~Assist() = default;
    virtual std::optional<YawReading> latest_yaw() = 0;
    // 新建一次 coarse 抓帧请求并等待新位置；超时返回空。
    virtual std::optional<YawReading> request_yaw(std::chrono::milliseconds timeout) = 0;
    // 当前位置只用于对齐/推荐前的站位校验；雷达不可用或无位置时返回空。
    virtual std::optional<Position> latest_position() { return std::nullopt; }
    virtual std::optional<ConfirmedSpawn> confirmed_spawn() { return std::nullopt; }
    virtual bool requires_spawn_confirmation() { return false; }
    virtual bool in_freezetime() const noexcept { return false; }
};
}

#endif
