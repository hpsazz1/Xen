#ifndef WEAPON_MOVEMENT_H
#define WEAPON_MOVEMENT_H

#include "weapon/weapon_catalog.h"

#include <cmath>
#include <string_view>

namespace weapon {
// Reference values from CS2 buildid 27215354 scripts/weapons.vdata (m_flMaxSpeed[0])
// and setpos.gg's 34-weapon fire-accuracy table. The map's 34% line is a
// community/tracker convention, not a published Valve threshold.
struct MovementSpeedReference {
    std::string_view gsi_name;
    int max_player_speed_u_per_s = 0;
    // True only for the 34 entries in setpos.gg's shot-verdict table.
    bool fire_accuracy_reference = false;
};

inline constexpr int kMovementAccuracyPercent = 34;
inline constexpr MovementSpeedReference kMovementSpeedReferences[] = {
    {"weapon_ak47", 215, true},
    {"weapon_m4a1", 225, true},
    {"weapon_m4a1_silencer", 225, true},
    {"weapon_aug", 220, true},
    {"weapon_sg556", 210, true},
    {"weapon_famas", 220, true},
    {"weapon_galilar", 215, true},
    {"weapon_bizon", 240, true},
    {"weapon_mac10", 240, true},
    {"weapon_mp5sd", 235, true},
    {"weapon_mp7", 220, true},
    {"weapon_mp9", 240, true},
    {"weapon_p90", 230, true},
    {"weapon_ump45", 230, true},
    {"weapon_m249", 195, true},
    {"weapon_negev", 150, true},
    {"weapon_cz75a", 240, true},
    {"weapon_glock", 240, true},
    {"weapon_hkp2000", 240, true},
    {"weapon_usp_silencer", 240, true},
    {"weapon_p250", 240, true},
    {"weapon_fiveseven", 240, true},
    {"weapon_tec9", 240, true},
    {"weapon_elite", 240, true},
    {"weapon_deagle", 230, true},
    {"weapon_revolver", 180, true},
    {"weapon_awp", 200, true},
    {"weapon_ssg08", 230, true},
    {"weapon_scar20", 215, true},
    {"weapon_g3sg1", 215, true},
    {"weapon_nova", 220, true},
    {"weapon_mag7", 225, true},
    {"weapon_sawedoff", 210, true},
    {"weapon_xm1014", 215, true},
    // Non-firearms remain available for movement display; they do not receive
    // the setpos 34% shot-accuracy verdict.
    {"weapon_knife", 250, false},
    {"weapon_knife_t", 250, false},
    {"weapon_bayonet", 250, false},
    {"weapon_knife_butterfly", 250, false},
    {"weapon_knife_canis", 250, false},
    {"weapon_knife_cord", 250, false},
    {"weapon_knife_css", 250, false},
    {"weapon_knife_falchion", 250, false},
    {"weapon_knife_flip", 250, false},
    {"weapon_knife_gut", 250, false},
    {"weapon_knife_gypsy_jackknife", 250, false},
    {"weapon_knife_karambit", 250, false},
    {"weapon_knife_kukri", 250, false},
    {"weapon_knife_m9_bayonet", 250, false},
    {"weapon_knife_outdoor", 250, false},
    {"weapon_knife_push", 250, false},
    {"weapon_knife_skeleton", 250, false},
    {"weapon_knife_stiletto", 250, false},
    {"weapon_knife_survival_bowie", 250, false},
    {"weapon_knife_tactical", 250, false},
    {"weapon_knife_twinblade", 250, false},
    {"weapon_knife_ursus", 250, false},
    {"weapon_knife_widowmaker", 250, false},
    {"weapon_c4", 250, false},
    {"weapon_healthshot", 250, false},
    {"weapon_decoy", 245, false},
    {"weapon_flashbang", 245, false},
    {"weapon_hegrenade", 245, false},
    {"weapon_incgrenade", 245, false},
    {"weapon_molotov", 245, false},
    {"weapon_smokegrenade", 245, false},
    {"weapon_taser", 230, false},
};

inline constexpr const MovementSpeedReference* find_movement_speed_reference(
        std::string_view name) noexcept {
    for (const auto& row : kMovementSpeedReferences) {
        if (same_name(row.gsi_name, name)) return &row;
    }
    // Accept canonical and display names only through the shared identity table.
    const auto canonical = normalize_weapon_id(name);
    if (canonical.empty()) return nullptr;
    const auto gsi = gsi_name(canonical);
    for (const auto& row : kMovementSpeedReferences) {
        if (row.gsi_name == gsi) return &row;
    }
    return nullptr;
}

inline constexpr int max_player_speed(std::string_view name) noexcept {
    const auto* row = find_movement_speed_reference(name);
    return row ? row->max_player_speed_u_per_s : 0;
}

// Integer floor(max * 34 / 100) matches Math.floor(max * 0.34) for all
// reference entries and avoids binary-fraction boundary differences.
inline constexpr int accurate_speed(std::string_view name) noexcept {
    const auto* row = find_movement_speed_reference(name);
    if (!row || !row->fire_accuracy_reference) return 0;
    return row->max_player_speed_u_per_s * kMovementAccuracyPercent / 100;
}

enum class ShotSpeedVerdict { UNKNOWN, ACCURATE, MOVING };

inline ShotSpeedVerdict shot_speed_verdict(
        double horizontal_speed, std::string_view name) noexcept {
    const int threshold = accurate_speed(name);
    if (threshold <= 0 || !std::isfinite(horizontal_speed) ||
        horizontal_speed < 0.0) {
        return ShotSpeedVerdict::UNKNOWN;
    }
    return horizontal_speed <= static_cast<double>(threshold)
        ? ShotSpeedVerdict::ACCURATE : ShotSpeedVerdict::MOVING;
}

} // namespace weapon
#endif
