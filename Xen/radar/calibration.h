#ifndef RADAR_CALIBRATION_H
#define RADAR_CALIBRATION_H

#include <string>

namespace radar {
// 雷达北朝上、固定缩放时，世界坐标与雷达像素是轴对齐线性关系：
// rx = a*x + b, ry = c*y + d。
struct CalibrationPoint {
    double rx = 0, ry = 0; // 雷达面板像素
    double x = 0, y = 0;   // 游戏世界坐标
};
struct Calibration {
    bool valid = false;
    double a = 0, b = 0, c = 0, d = 0;
    double residual_px = 0;
    // 分辨率/ROI/HUD/缩放指纹；变化后旧标定必须失效。
    std::string hud_fingerprint;
    std::string error;
};

inline constexpr double kMinimumAxisSeparation = 200.0;
inline constexpr double kMaximumScaleMismatch = 0.02;
inline constexpr double kMaximumResidualPixels = 2.0;

// 两点解算并做 a*c<0、|a|≈|c| 校验；退化或旋转/剪切直接返回 invalid。
Calibration solve_two_point(const CalibrationPoint& first, const CalibrationPoint& second);
// 用第三点计算残差；超过 2px 返回 false 并写入 error，不修改 a/b/c/d。
bool validate_third_point(const Calibration& calibration, const CalibrationPoint& third,
                          double maximum_residual_px = kMaximumResidualPixels);
double residual_pixels(const Calibration& calibration, const CalibrationPoint& point) noexcept;

double world_to_radar_x(const Calibration& calibration, double x) noexcept;
double world_to_radar_y(const Calibration& calibration, double y) noexcept;
double radar_to_world_x(const Calibration& calibration, double rx) noexcept;
double radar_to_world_y(const Calibration& calibration, double ry) noexcept;
}

#endif
