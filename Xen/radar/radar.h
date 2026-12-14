#ifndef RADAR_RADAR_H
#define RADAR_RADAR_H

#include <cmath>
#include <string>
#include <string_view>

namespace radar {
inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kDegreesPerRadian = 180.0 / kPi;

// 归一化到 [0,360)。方向定义：0°=屏幕上方，顺时针为正。
double wrap_degrees(double value) noexcept;

// 游戏地图名统一为 de_*；by-map 使用 mirage/dust2 等短名。
std::string normalize_map_name(std::string_view map);
// 阵营统一为 T/CT；无法识别返回空串。
std::string normalize_team(std::string_view team);
}

#endif
