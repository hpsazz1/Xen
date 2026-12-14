#include "radar/radar.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace radar {
double wrap_degrees(double value) noexcept {
    if (!std::isfinite(value)) return 0;
    value = std::fmod(value, 360.0);
    if (value < 0) value += 360.0;
    return value;
}
std::string normalize_map_name(std::string_view map) {
    std::string value(map);
    std::transform(value.begin(),value.end(),value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (value.empty()) return value;
    static constexpr std::array<const char*,10> kMaps{
        {"ancient","anubis","cache","dust2","inferno","mirage","nuke","overpass","train","vertigo"}};
    for (const auto* known : kMaps)
        if (value == known) return std::string("de_") + known;
    if (value == "dust_2") return "de_dust2";
    return value;
}
std::string normalize_team(std::string_view team) {
    if (team == "T" || team == "t" || team == "terrorist") return "T";
    if (team == "CT" || team == "ct" || team == "counter-terrorist") return "CT";
    return {};
}
}
