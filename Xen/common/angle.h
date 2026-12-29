#ifndef XEN_COMMON_ANGLE_H
#define XEN_COMMON_ANGLE_H

#include <cmath>

namespace xen::common::angle {

// 归一化至 [0, 360)
inline double wrap_degrees(double value) noexcept {
    if (!std::isfinite(value)) return 0.0;
    value = std::fmod(value, 360.0);
    if (value < 0.0) value += 360.0;
    if (value >= 360.0 || value < 0.0) value = 0.0;
    return value;
}

// 归一化至 [-180, 180)
inline double wrap_signed_degrees(double value) noexcept {
    if (!std::isfinite(value)) return 0.0;
    double wrapped = std::fmod(value + 180.0, 360.0);
    if (wrapped < 0.0) wrapped += 360.0;
    if (wrapped >= 360.0 || wrapped < 0.0) wrapped = 0.0;
    return wrapped - 180.0;
}

} // namespace xen::common::angle

#endif // XEN_COMMON_ANGLE_H
