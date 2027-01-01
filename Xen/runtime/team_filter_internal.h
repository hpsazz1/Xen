#ifndef RUNTIME_TEAM_FILTER_INTERNAL_H
#define RUNTIME_TEAM_FILTER_INTERNAL_H

#include "runtime/weapon_context_internal.h"
#include "config/config.h"
#include <algorithm>
#include <span>
#include <vector>

namespace runtime::detail {
inline bool team_context_valid(const weapon::WeaponSnapshot& current, weapon::Clock::time_point now) noexcept {
    return current.team_epoch != 0 &&
        (current.game_phase == weapon::GamePhase::PREPARATION ||
         (current.game_phase == weapon::GamePhase::ACTIVE &&
          (current.team == weapon::Team::CT || current.team == weapon::Team::T))) &&
        weapon_session_trusted(current, now);
}

inline bool class_id_in(int class_id, std::span<const int> ids) noexcept {
    return std::find(ids.begin(), ids.end(), class_id) != ids.end();
}

inline float detection_iou(const Detection& a, const Detection& b) noexcept {
    const float ix1 = std::max(a.x1, b.x1);
    const float iy1 = std::max(a.y1, b.y1);
    const float ix2 = std::min(a.x2, b.x2);
    const float iy2 = std::min(a.y2, b.y2);
    const float iw = std::max(0.0f, ix2 - ix1);
    const float ih = std::max(0.0f, iy2 - iy1);
    const float inter = iw * ih;
    if (inter <= 0.0f) return 0.0f;
    const float area_a = std::max(0.0f, a.x2 - a.x1) * std::max(0.0f, a.y2 - a.y1);
    const float area_b = std::max(0.0f, b.x2 - b.x1) * std::max(0.0f, b.y2 - b.y1);
    const float denom = area_a + area_b - inter;
    return denom > 0.0f ? inter / denom : 0.0f;
}

// 只构造控制候选；调用方保留原始检测用于采集和预览，不将友军误当背景。
// 在过滤友军类别之前先执行跨阵营冲突守卫，防止同位置双阵营重框或友军身体
// 顶部的孤立异阵营头框/局部肩框穿透友军过滤导致误锁队友。
inline std::vector<Detection> enemy_detections(std::span<const Detection> original,
        const TeamFilterConfig& policy, weapon::Team team, weapon::GamePhase phase, bool valid,
        std::span<const int> person_class_ids = {}, std::span<const int> head_class_ids = {},
        bool radar_teammate_in_front_cone = false) {
    if (!policy.enabled) return {original.begin(), original.end()};
    std::vector<Detection> result;
    if (!valid) return result;
    if (phase == weapon::GamePhase::PREPARATION) return {original.begin(), original.end()};
    if (phase != weapon::GamePhase::ACTIVE || (team != weapon::Team::CT && team != weapon::Team::T)) return result;

    const auto& enemy_ids = team == weapon::Team::CT ? policy.t_class_ids : policy.ct_class_ids;
    const auto& friendly_ids = team == weapon::Team::CT ? policy.ct_class_ids : policy.t_class_ids;
    const bool has_part_schema = !person_class_ids.empty() || !head_class_ids.empty();

    std::vector<const Detection*> enemy_bodies;
    std::vector<const Detection*> enemy_heads;
    std::vector<const Detection*> enemy_other;
    std::vector<const Detection*> friendly_bodies;
    std::vector<const Detection*> friendly_heads;
    std::vector<const Detection*> friendly_other;
    enemy_bodies.reserve(original.size());
    enemy_heads.reserve(original.size());
    friendly_bodies.reserve(original.size());
    friendly_heads.reserve(original.size());

    for (const auto& box : original) {
        const bool is_enemy = class_id_in(box.class_id, enemy_ids);
        const bool is_friendly = !is_enemy && class_id_in(box.class_id, friendly_ids);
        if (!is_enemy && !is_friendly) continue;
        const bool is_head = has_part_schema && class_id_in(box.class_id, head_class_ids);
        const bool is_body = has_part_schema && !is_head && class_id_in(box.class_id, person_class_ids);
        if (is_enemy) {
            if (is_head) enemy_heads.push_back(&box);
            else if (is_body) enemy_bodies.push_back(&box);
            else enemy_other.push_back(&box);
        } else {
            if (is_head) friendly_heads.push_back(&box);
            else if (is_body) friendly_bodies.push_back(&box);
            else friendly_other.push_back(&box);
        }
    }

    constexpr float kSamePartConflictIou = 0.45f;
    // 规则 D（同框双阵营强重叠歧义守卫）：当敌方身体与友军身体高度重合（IoU >= 0.70）、
    // 友军置信度明确（>= 0.34，雷达视锥有队友时收紧至 >= 0.28；且 >= 敌方 0.65x / 0.55x）、
    // 敌方身体置信度未达高可信（< 0.72，雷达视锥有队友时 < 0.78）且无高可信敌方头框（>= 0.72）
    // 时，视为背光/暗角/特殊探员队友阵营误判，宁保守抑制以免误锁队友。
    constexpr float kAmbiguousSameBoxIou = 0.70f;
    const float ambiguous_friendly_min_confidence = radar_teammate_in_front_cone ? 0.28f : 0.34f;
    const float ambiguous_enemy_body_max_confidence = radar_teammate_in_front_cone ? 0.78f : 0.72f;
    const float ambiguous_friendly_enemy_ratio = radar_teammate_in_front_cone ? 0.55f : 0.65f;
    // 先执行规则 A（同部位高重合且友军头置信度 >= 敌方头）过滤，再供规则 D 判定高可信敌方头，
    // 防止已被友军头压制的误检敌头免疫 Rule D 导致重叠躯干穿透误锁队友。
    std::vector<const Detection*> rule_a_enemy_heads;
    rule_a_enemy_heads.reserve(enemy_heads.size());
    for (const Detection* eh : enemy_heads) {
        bool suppressed_by_rule_a = false;
        for (const Detection* fh : friendly_heads) {
            if (detection_iou(*eh, *fh) >= kSamePartConflictIou && fh->confidence >= eh->confidence) {
                suppressed_by_rule_a = true;
                break;
            }
        }
        if (!suppressed_by_rule_a) {
            rule_a_enemy_heads.push_back(eh);
        }
    }

    constexpr float kAmbiguousEnemyHeadHighConfidence = 0.72f;
    const auto has_high_conf_enemy_head = [&](const Detection& eb) noexcept {
        const float ebh = eb.y2 - eb.y1;
        if (!(ebh > 0.0f)) return false;
        for (const Detection* eh : rule_a_enemy_heads) {
            if (eh->confidence < kAmbiguousEnemyHeadHighConfidence) continue;
            const float ecx = (eh->x1 + eh->x2) * 0.5f;
            const float ecy = (eh->y1 + eh->y2) * 0.5f;
            if (ecx >= eb.x1 && ecx <= eb.x2 &&
                ecy >= eb.y1 - 0.10f * ebh && ecy <= eb.y1 + 0.35f * ebh) {
                return true;
            }
        }
        return false;
    };
    const auto is_ambiguous_same_box_body = [&](const Detection& eb, const Detection& fb) noexcept {
        return detection_iou(eb, fb) >= kAmbiguousSameBoxIou &&
            fb.confidence >= ambiguous_friendly_min_confidence &&
            fb.confidence >= eb.confidence * ambiguous_friendly_enemy_ratio &&
            eb.confidence < ambiguous_enemy_body_max_confidence &&
            !has_high_conf_enemy_head(eb);
    };
    std::vector<const Detection*> surviving_enemy_heads;
    surviving_enemy_heads.reserve(rule_a_enemy_heads.size());
    result.reserve(original.size());

    // 基于规则 A 存活敌方头框继续执行规则 B：
    // 规则 B：敌方头位于友军身体上部头区且无更高置信度的有效敌方身体包容（且该敌方身体未命中规则 D 歧义冲突）-> 抑制。
    for (const Detection* eh : rule_a_enemy_heads) {
        const float eh_h = eh->y2 - eh->y1;
        const float ecx = (eh->x1 + eh->x2) * 0.5f;
        const float ecy = (eh->y1 + eh->y2) * 0.5f;
        bool suppressed = false;
        for (const Detection* fb : friendly_bodies) {
            const float fbh = fb->y2 - fb->y1;
            if (!(fbh > 0.0f)) continue;
            const bool in_friendly_head_zone =
                ecx >= fb->x1 && ecx <= fb->x2 &&
                ecy >= fb->y1 - 0.10f * fbh && ecy <= fb->y1 + 0.35f * fbh &&
                eh_h <= 0.40f * fbh;
            if (!in_friendly_head_zone) continue;
            bool has_stronger_enemy_body = false;
            for (const Detection* eb : enemy_bodies) {
                const float ebh = eb->y2 - eb->y1;
                if (ebh >= 0.50f * fbh && eb->confidence > fb->confidence &&
                    !is_ambiguous_same_box_body(*eb, *fb) &&
                    ecx >= eb->x1 && ecx <= eb->x2 &&
                    ecy >= eb->y1 - 0.10f * ebh && ecy <= eb->y1 + 0.35f * ebh) {
                    has_stronger_enemy_body = true;
                    break;
                }
            }
            if (!has_stronger_enemy_body) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) {
            surviving_enemy_heads.push_back(eh);
        }
    }

    // 再判定敌方身体框：
    // 规则 A：同部位高重合（IoU >= 0.45）且友军身体置信度 >= 敌方身体置信度 -> 抑制；
    // 规则 D：同框双阵营强重叠歧义（IoU >= 0.70、友军 >= 0.34/0.28、敌方 < 0.72/0.78 且无 >= 0.72 敌方头）-> 抑制；
    // 规则 C：局部小敌方身体框（高度 <= 2.5 * 友军头高）包裹更高置信度的友军头且无存活敌方头 -> 抑制；
    // 规则 E：低中置信敌方身体框（< 0.72/0.78）上部头区存在明确友军头（>= 0.40 且 >= 敌方 0.60x）且无任何存活敌方头 -> 抑制
    //        （阻断深色皮肤队友身体被误判为敌方、但头部仍被识别为友军头的跨阵营误锁）。
    constexpr float kFriendlyHeadOverrideMinConfidence = 0.40f;
    std::vector<const Detection*> surviving_enemy_bodies;
    surviving_enemy_bodies.reserve(enemy_bodies.size());
    for (const Detection* eb : enemy_bodies) {
        const float ebh = eb->y2 - eb->y1;
        bool suppressed = false;
        for (const Detection* fb : friendly_bodies) {
            if ((detection_iou(*eb, *fb) >= kSamePartConflictIou && fb->confidence >= eb->confidence) ||
                is_ambiguous_same_box_body(*eb, *fb)) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed && ebh > 0.0f) {
            for (const Detection* fh : friendly_heads) {
                const float fh_h = fh->y2 - fh->y1;
                const float fcx = (fh->x1 + fh->x2) * 0.5f;
                const float fcy = (fh->y1 + fh->y2) * 0.5f;
                const bool in_shoulder_crop =
                    fh_h > 0.0f && ebh <= 2.5f * fh_h && fh->confidence >= eb->confidence &&
                    fcx >= eb->x1 && fcx <= eb->x2 &&
                    fcy >= eb->y1 - 0.10f * ebh && fcy <= eb->y1 + 0.65f * ebh;
                const bool in_ambiguous_head_zone =
                    fh_h > 0.0f && eb->confidence < ambiguous_enemy_body_max_confidence &&
                    fh->confidence >= kFriendlyHeadOverrideMinConfidence &&
                    fh->confidence >= eb->confidence * 0.60f &&
                    fcx >= eb->x1 && fcx <= eb->x2 &&
                    fcy >= eb->y1 - 0.10f * ebh && fcy <= eb->y1 + 0.35f * ebh;
                if (in_shoulder_crop || in_ambiguous_head_zone) {
                    bool has_surviving_enemy_head = false;
                    for (const Detection* sh : surviving_enemy_heads) {
                        const float scx = (sh->x1 + sh->x2) * 0.5f;
                        const float scy = (sh->y1 + sh->y2) * 0.5f;
                        if (scx >= eb->x1 && scx <= eb->x2 &&
                            scy >= eb->y1 - 0.10f * ebh && scy <= eb->y1 + 0.65f * ebh) {
                            has_surviving_enemy_head = true;
                            break;
                        }
                    }
                    if (!has_surviving_enemy_head) {
                        suppressed = true;
                        break;
                    }
                }
            }
        }
        if (!suppressed) {
            surviving_enemy_bodies.push_back(eb);
        }
    }

    // 兼容未传入身体/头类别表的调用：按原顺序保留未与更高分友军重框冲突的敌方候选。
    for (const auto& box : original) {
        if (!class_id_in(box.class_id, enemy_ids)) continue;
        if (has_part_schema && class_id_in(box.class_id, head_class_ids)) {
            if (std::find(surviving_enemy_heads.begin(), surviving_enemy_heads.end(), &box) != surviving_enemy_heads.end()) {
                result.push_back(box);
            }
        } else if (has_part_schema && class_id_in(box.class_id, person_class_ids)) {
            if (std::find(surviving_enemy_bodies.begin(), surviving_enemy_bodies.end(), &box) != surviving_enemy_bodies.end()) {
                result.push_back(box);
            }
        } else {
            bool suppressed = false;
            for (const Detection* fo : friendly_other) {
                if (detection_iou(box, *fo) >= kSamePartConflictIou && fo->confidence >= box.confidence) {
                    suppressed = true;
                    break;
                }
            }
            if (!suppressed) result.push_back(box);
        }
    }
    return result;
}
} // namespace runtime::detail
#endif
