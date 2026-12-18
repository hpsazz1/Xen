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
    while (!map.empty() && (map.front() == ' ' || map.front() == '\t' || map.front() == '\r' || map.front() == '\n'))
        map.remove_prefix(1);
    while (!map.empty() && (map.back() == ' ' || map.back() == '\t' || map.back() == '\r' || map.back() == '\n'))
        map.remove_suffix(1);
    if (const auto slash = map.find_last_of("/\\"); slash != std::string_view::npos)
        map.remove_prefix(slash + 1);
    std::string value(map);
    std::transform(value.begin(),value.end(),value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (value.ends_with(".bsp")) value.resize(value.size() - 4);
    if (value.empty()) return value;
    if (value == "de_ancient_night" || value == "ancient_night") return "de_ancient";
    if (value == "ar_shoots_night") return "ar_shoots";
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
