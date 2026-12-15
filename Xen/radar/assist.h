#ifndef RADAR_ASSIST_H
#define RADAR_ASSIST_H

#include "radar/position.h"

#include <chrono>
#include <optional>
#include <string>

namespace radar {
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
};
}

#endif
