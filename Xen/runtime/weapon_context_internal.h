#ifndef RUNTIME_WEAPON_CONTEXT_INTERNAL_H
#define RUNTIME_WEAPON_CONTEXT_INTERNAL_H

#include "trigger/trigger.h"
#include "auto_stop/auto_stop.h"
#include "auto_stop/cycle_timing_catalog.h"
#include "weapon/weapon_catalog.h"
#include "weapon/weapon.h"
#include "weapon/weapon_timing.h"
#include <limits>
#include <string>

namespace runtime::detail {
// 与压枪门禁对齐：仅明确生命为 0 视为死亡，不因训练服/自定义服缺 player_playing/health 阻断控制。
inline bool weapon_session_trusted(const weapon::WeaponSnapshot& current, weapon::Clock::time_point now) noexcept {
    if (current.player_health && *current.player_health == 0) return false;
    return current.identity_match &&
        current.source_epoch != 0 && current.control_safety_epoch != 0 && current.received_at <= now &&
        current.valid_until > now &&
        (current.status == weapon::Status::NON_FIREARM || (!current.canonical_id.empty() &&
         ((current.status == weapon::Status::READY && current.valid) ||
          current.status == weapon::Status::RELOADING || current.status == weapon::Status::EMPTY)));
}
inline bool weapon_ready(const weapon::WeaponSnapshot& current, weapon::Clock::time_point now) noexcept {
    return weapon_session_trusted(current, now) && current.valid && current.status == weapon::Status::READY &&
        current.state == weapon::WeaponState::ACTIVE && current.ammo_clip && *current.ammo_clip > 0;
}

// 急停与扳机共用启动时冻结的实际资料；循环无可用点射资料时不得先接管键盘。
inline AutoStopWeaponContext auto_stop_weapon_context(const weapon::WeaponSnapshot& current,
        bool cycle, const weapon::TimingCatalog* catalog, weapon::Clock::time_point now,
        const auto_stop_cycle::Catalog* cycle_catalog = nullptr) noexcept {
    const auto id = weapon::normalize_weapon_id(current.canonical_id);
    const auto* timing = catalog ? weapon::find_timing(*catalog, id) : nullptr;
    const bool valid = weapon_ready(current, now) && (!cycle || (timing && timing->enabled));
    // 未知武器保持原有急停语义；只有明确的跑打类别才跳过急停。
    const bool stop_required = current.weapon_class == weapon::WeaponClass::UNKNOWN ||
        current.weapon_class == weapon::WeaponClass::RIFLE ||
        current.weapon_class == weapon::WeaponClass::PISTOL ||
        current.weapon_class == weapon::WeaponClass::SNIPER;
    AutoStopWeaponContext result{true, valid, current.source_epoch, id, current.control_safety_epoch,
        weapon_session_trusted(current, now), stop_required};
    if (cycle_catalog && valid) {
        if (const auto* entry = auto_stop_cycle::find(*cycle_catalog, id)) {
            result.cycle_timing_a = entry->a;
            result.cycle_timing_d = entry->d;
            result.cycle_timing_a_valid = entry->has_a;
            result.cycle_timing_d_valid = entry->has_d;
        }
    }
    return result;
}

// Runtime与生产GSI组合回归共用适配器，避免测试手写许可。
class TriggerWeaponContext final {
public:
    TriggerContext update(const weapon::WeaponSnapshot& weapon, const weapon::TimingCatalog& catalog,
              TriggerTime now, const weapon::FireIntervalCatalog* fire_intervals = nullptr,
              const auto_stop_cycle::Catalog* cycles = nullptr) {
        if (exhausted) return TriggerContext{generation, true, false};
        const std::string_view id = weapon.canonical_id;
        const bool valid = weapon_ready(weapon, now);
        // revision/timestamp 的正常心跳不改变会话；身份、连续性或有效性变化持续增代。
        if (generation == 0 || id != previous_weapon ||
            weapon.source_epoch != previous_epoch || valid != previous_valid ||
            weapon.control_safety_epoch != previous_trust) {
            if (generation == std::numeric_limits<std::uint64_t>::max()) {
                exhausted = true;
                return TriggerContext{generation, true, false};
            }
            previous_weapon = id;
            selected = weapon::find_timing(catalog, id);
            previous_epoch = weapon.source_epoch;
            previous_valid = valid;
            previous_trust = weapon.control_safety_epoch;
            ++generation;
        }
        TriggerContext result{generation, true, valid};
        result.trust_generation = weapon.control_safety_epoch;
        result.session_trusted = weapon_session_trusted(weapon, now);
        result.weapon_class = weapon.weapon_class;
        result.is_headshot_sniper = (id == "ssg08");
        result.is_bolt_sniper = (id == "awp" || id == "ssg08");
        result.timing_required = true;
        result.timing_catalog_revision = catalog.revision;
        result.timing_weapon_id = selected ? selected->canonical_id : std::string_view{};
        result.timing_valid = selected && selected->enabled;
        if (result.timing_valid) {
            result.shot_hold_ms = selected->shot_hold_ms;
            result.fire_interval_ms = selected->fire_interval_ms;
            const auto* overrides = cycles && valid ? auto_stop_cycle::find(*cycles, id) : nullptr;
            if (overrides && overrides->shot_hold_ms) result.shot_hold_ms = overrides->shot_hold_ms;
            if (overrides && overrides->fire_interval_ms) result.fire_interval_ms = overrides->fire_interval_ms;
            else if (fire_intervals) {
                const auto* measured = weapon::find_fire_interval(*fire_intervals, id);
                if (measured && measured->measured && measured->accurate_tap_interval_ms > 0 &&
                    measured->accurate_tap_interval_ms >= result.shot_hold_ms &&
                    measured->accurate_tap_interval_ms <= 2000)
                    result.fire_interval_ms = measured->accurate_tap_interval_ms;
            }
            if (result.fire_interval_ms < result.shot_hold_ms) result.timing_valid = false;
        }
        return result;
    }
private:
    const weapon::TimingProfile* selected = nullptr;
    std::string previous_weapon;
    std::uint64_t previous_epoch = 0, previous_trust = 0, generation = 0;
    bool previous_valid = false, exhausted = false;
};
} // namespace runtime::detail
#endif
