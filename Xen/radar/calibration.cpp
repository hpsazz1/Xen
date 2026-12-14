#include "radar/calibration.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace radar {
Calibration solve_two_point(const CalibrationPoint& first, const CalibrationPoint& second) {
    Calibration result;
    const double dx = second.x - first.x, dy = second.y - first.y;
    if (!std::isfinite(dx) || !std::isfinite(dy) || std::abs(dx) < kMinimumAxisSeparation ||
        std::abs(dy) < kMinimumAxisSeparation) {
        result.error = "两点世界坐标间距不足200单位，请换两个相距更远的号位";
        return result;
    }
    result.a = (second.rx - first.rx) / dx;
    result.b = first.rx - result.a * first.x;
    result.c = (second.ry - first.ry) / dy;
    result.d = first.ry - result.c * first.y;
    if (!std::isfinite(result.a) || !std::isfinite(result.b) || !std::isfinite(result.c) ||
        !std::isfinite(result.d) || std::abs(result.a) < 1e-6 || std::abs(result.c) < 1e-6) {
        result.error = "标定解算结果无效"; return result;
    }
    if (result.a * result.c >= 0) {
        result.error = "标定不满足北朝上轴对齐：a*c 必须小于0（雷达可能旋转或标定点错）";
        return result;
    }
    const double mean_scale = (std::abs(result.a) + std::abs(result.c)) * 0.5;
    if (mean_scale <= 0 || std::abs(std::abs(result.a) - std::abs(result.c)) / mean_scale >
        kMaximumScaleMismatch) {
        result.error = "标定两轴比例不一致超过2%，雷达可能存在缩放/剪切或HUD已变化";
        return result;
    }
    result.valid = true;
    return result;
}
double residual_pixels(const Calibration& calibration, const CalibrationPoint& point) noexcept {
    if (!calibration.valid) return std::numeric_limits<double>::infinity();
    const double expected_x = world_to_radar_x(calibration,point.x);
    const double expected_y = world_to_radar_y(calibration,point.y);
    return std::max(std::abs(expected_x - point.rx),std::abs(expected_y - point.ry));
}
bool validate_third_point(const Calibration& calibration, const CalibrationPoint& third,
                          double maximum_residual_px) {
    if (!calibration.valid) return false;
    const double residual = residual_pixels(calibration,third);
    if (!std::isfinite(residual) || residual > maximum_residual_px) return false;
    return true;
}
double world_to_radar_x(const Calibration& calibration, double x) noexcept {
    return calibration.a * x + calibration.b;
}
double world_to_radar_y(const Calibration& calibration, double y) noexcept {
    return calibration.c * y + calibration.d;
}
double radar_to_world_x(const Calibration& calibration, double rx) noexcept {
    return (rx - calibration.b) / calibration.a;
}
double radar_to_world_y(const Calibration& calibration, double ry) noexcept {
    return (ry - calibration.d) / calibration.c;
}
}
