#ifndef AUTO_STOP_CYCLE_TIMING_CATALOG_H
#define AUTO_STOP_CYCLE_TIMING_CATALOG_H

#include "auto_stop/auto_stop.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace auto_stop_cycle {
struct WeaponEntry {
    std::string canonical_id;
    AutoStopCycleTiming a{};
    AutoStopCycleTiming d{};
    bool has_a = false;
    bool has_d = false;
    int shot_hold_ms = 0;
    int fire_interval_ms = 0;
};
struct Catalog {
    std::uint64_t revision = 1;
    std::vector<WeaponEntry> profiles;
};
inline const WeaponEntry* find(const Catalog& catalog, std::string_view canonical_id) noexcept {
    for (const auto& profile : catalog.profiles)
        if (profile.canonical_id == canonical_id) return &profile;
    return nullptr;
}
// 冷路径加载可选每武器时序 JSON；失败保留原对象并给出中文错误。
bool load(const std::filesystem::path& path, Catalog& output, std::string& error) noexcept;
}

#endif
