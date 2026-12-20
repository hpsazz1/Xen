#include "radar/radar.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>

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
int plan_spawn_slot(std::string_view name, std::string_view team) noexcept {
    if ((team != "CT" && team != "T") || !name.starts_with(team)) return 0;
    name.remove_prefix(team.size());
    if (name.starts_with("-Spawn-")) {
        name.remove_prefix(7);
        if (name.starts_with("S")) name.remove_prefix(1);
    } else if (name.starts_with("来源")) {
        name.remove_prefix(std::string_view("来源").size());
    }
    if (name.empty() || name.front()<'1' || name.front()>'9') return 0;
    int slot = 0;
    const auto end = name.data()+name.size();
    const auto parsed = std::from_chars(name.data(),end,slot);
    if (parsed.ec != std::errc{} || slot > 99) return 0;
    auto rest = name.substr(static_cast<std::size_t>(parsed.ptr-name.data()));
    if (rest.starts_with("号")) rest.remove_prefix(std::string_view("号").size());
    return rest.empty() || rest.front()==' ' || rest.front()=='\t' ? slot : 0;
}
std::string normalize_team(std::string_view team) {
    if (team == "T" || team == "t" || team == "terrorist") return "T";
    if (team == "CT" || team == "ct" || team == "counter-terrorist") return "CT";
    return {};
}
}
