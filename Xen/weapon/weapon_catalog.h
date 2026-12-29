#ifndef WEAPON_CATALOG_H
#define WEAPON_CATALOG_H

#include <string_view>

namespace weapon {
// 武器大类只用于瞄准部位策略；未知名称不猜类别。
enum class WeaponClass {
    UNKNOWN,
    PISTOL,
    SNIPER,
    RIFLE,
    SMG,
    HEAVY,
    SHOTGUN,
    OTHER,
};
inline constexpr const char* weapon_class_name(WeaponClass value) noexcept {
    switch (value) {
    case WeaponClass::PISTOL: return "pistol";
    case WeaponClass::SNIPER: return "sniper";
    case WeaponClass::RIFLE: return "rifle";
    case WeaponClass::SMG: return "smg";
    case WeaponClass::HEAVY: return "heavy";
    case WeaponClass::SHOTGUN: return "shotgun";
    case WeaponClass::OTHER: return "other";
    default: return "unknown";
    }
}
inline constexpr WeaponClass weapon_class_of(std::string_view name) noexcept {
    if (name == "cz75" || name == "glock" || name == "p2000" ||
        name == "usp_s" || name == "p250" || name == "fiveseven" ||
        name == "tec9" || name == "dual_berettas" || name == "deagle" ||
        name == "revolver") return WeaponClass::PISTOL;
    if (name == "awp" || name == "ssg08" || name == "scar20" ||
        name == "g3sg1") return WeaponClass::SNIPER;
    if (name == "ak47" || name == "m4a4" || name == "m4a1_s" ||
        name == "aug" || name == "sg553" || name == "famas" ||
        name == "galil") return WeaponClass::RIFLE;
    if (name == "bizon" || name == "mac10" || name == "mp5sd" ||
        name == "mp7" || name == "mp9" || name == "p90" ||
        name == "ump45") return WeaponClass::SMG;
    if (name == "m249" || name == "negev") return WeaponClass::HEAVY;
    if (name == "nova" || name == "mag7" || name == "sawedoff" ||
        name == "xm1014") return WeaponClass::SHOTGUN;
    return WeaponClass::UNKNOWN;
}

// 名称目录与 GSI 接收器、点射参数及弹道校准解耦，供所有消费者使用同一身份。
struct NameProfile {
    std::string_view canonical_id;
    std::string_view gsi_name;
    std::string_view display_name;
};
inline constexpr NameProfile kWeaponNames[] = {
#define XEN_WEAPON(id, gsi, display) {id, gsi, display},
#include "../../assets/weapon_catalog.inc"
#undef XEN_WEAPON
};
inline constexpr const NameProfile* find_gsi_name(std::string_view raw) noexcept {
    for (const auto& row : kWeaponNames) if (row.gsi_name == raw) return &row;
    return nullptr;
}
inline constexpr bool same_name(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}
// 仅接受明确的目录名称；尤其不猜裸 m4a1，旧曲线 ID 与 GSI 中此词含义不同。
inline constexpr std::string_view normalize_weapon_id(std::string_view name) noexcept {
    for (const auto& row : kWeaponNames)
        if (same_name(row.canonical_id, name) || same_name(row.display_name, name) || same_name(row.gsi_name, name))
            return row.canonical_id;
    return {};
}
// 对外持久化使用目录中的真实 GSI 名称，不按内部短名拼接 weapon_。
inline constexpr std::string_view gsi_name(std::string_view name) noexcept {
    const auto canonical = normalize_weapon_id(name);
    for (const auto& row : kWeaponNames) if (row.canonical_id == canonical) return row.gsi_name;
    return {};
}
inline constexpr std::string_view display_name(std::string_view id) noexcept {
    const auto canonical = normalize_weapon_id(id);
    for (const auto& row : kWeaponNames) if (row.canonical_id == canonical) return row.display_name;
    return id.empty() ? std::string_view("未知") : id;
}
// CS2 全部官方匕首 GSI 协议原名（含默认刀与全部皮肤刀型），禁止使用宽松前缀匹配未知协议字段。
inline constexpr std::string_view kKnownKnifeGsiNames[] = {
    "weapon_knife",
    "weapon_knife_t",
    "weapon_bayonet",
    "weapon_knife_m9_bayonet",
    "weapon_knife_karambit",
    "weapon_knife_butterfly",
    "weapon_knife_flip",
    "weapon_knife_gut",
    "weapon_knife_tactical",
    "weapon_knife_falchion",
    "weapon_knife_survival_bowie",
    "weapon_knife_push",
    "weapon_knife_ursus",
    "weapon_knife_gypsy_jackknife",
    "weapon_knife_stiletto",
    "weapon_knife_widowmaker",
    "weapon_knife_css",
    "weapon_knife_cord",
    "weapon_knife_canis",
    "weapon_knife_outdoor",
    "weapon_knife_skeleton",
    "weapon_knife_kukri",
    "weapon_knife_twinblade",
};
inline constexpr bool is_known_knife_gsi_name(std::string_view raw_name) noexcept {
    for (const auto item : kKnownKnifeGsiNames) {
        if (item == raw_name) return true;
    }
    return false;
}
} // namespace weapon
#endif
