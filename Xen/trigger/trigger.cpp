#include "trigger/trigger.h"
#include "detector/head_geometry_guard_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
using Ms = std::chrono::milliseconds;
int jittered_interval(std::mt19937& engine, int minimum, int maximum) noexcept {
    const int base = std::uniform_int_distribution<int>(minimum, maximum)(engine);
    // 在合法交集内抽取±15ms扰动，不把越界样本裁剪堆积到端点。
    const int jitter = std::uniform_int_distribution<int>(
        std::max(-15, minimum-base), std::min(15, maximum-base))(engine);
    return base+jitter;
}
bool has(const std::vector<int>& ids, int id) noexcept {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}
bool percent(float value) noexcept { return std::isfinite(value) && value >= 1.0f && value <= 100.0f; }
TriggerRegion role(const TriggerConfig& config, int id) noexcept {
    if (has(config.head_class_ids, id)) return TriggerRegion::HEAD;
    if (has(config.person_class_ids, id)) return TriggerRegion::BODY;
    if (has(config.general_class_ids, id)) return TriggerRegion::GENERAL;
    return TriggerRegion::NONE;
}
TriggerRegion preferred_region(weapon::WeaponClass value) noexcept {
    switch (value) {
    case weapon::WeaponClass::PISTOL:
    case weapon::WeaponClass::RIFLE:
    case weapon::WeaponClass::SMG:
    case weapon::WeaponClass::HEAVY:
    case weapon::WeaponClass::SHOTGUN:
        return TriggerRegion::HEAD;
    case weapon::WeaponClass::SNIPER:
        return TriggerRegion::BODY;
    default:
        return TriggerRegion::NONE;
    }
}
bool valid_box(const Detection& box, const TriggerObservation& observation, float confidence) noexcept {
    return std::isfinite(box.x1) && std::isfinite(box.y1) && std::isfinite(box.x2) && std::isfinite(box.y2) &&
        std::isfinite(box.confidence) && box.confidence >= confidence && box.confidence <= 1.0f &&
        box.x1 >= 0.0f && box.y1 >= 0.0f && box.x2 <= observation.roi_width && box.y2 <= observation.roi_height &&
        box.x2 > box.x1 && box.y2 > box.y1;
}
bool contains(const Detection& body, const Detection& head) noexcept {
    return body.x1 <= head.x1 && body.y1 <= head.y1 && body.x2 >= head.x2 && body.y2 >= head.y2;
}
float iou(const Detection& a, const Detection& b) noexcept {
    const double intersection = std::max(0.0, static_cast<double>(std::min(a.x2, b.x2) - std::max(a.x1, b.x1))) *
        std::max(0.0, static_cast<double>(std::min(a.y2, b.y2) - std::max(a.y1, b.y1)));
    const double area = static_cast<double>(a.x2 - a.x1) * (a.y2 - a.y1) +
        static_cast<double>(b.x2 - b.x1) * (b.y2 - b.y1) - intersection;
    return area > 0.0 ? static_cast<float>(intersection / area) : 0.0f;
}
// 只有唯一双向包含时才把头域身份锚定到人体；几何候选仍分别计算。
std::size_t anchor_index(const TriggerConfig& config, const TriggerObservation& observation, std::size_t index) noexcept {
    if (role(config, observation.detections[index].class_id) != TriggerRegion::HEAD) return index;
    std::size_t match = index;
    unsigned count = 0;
    for (std::size_t i = 0; i < observation.detections.size(); ++i) {
        const auto& box = observation.detections[i];
        if (role(config, box.class_id) == TriggerRegion::BODY && valid_box(box, observation, config.min_confidence) &&
            contains(box, observation.detections[index])) { match = i; ++count; }
    }
    if (count != 1) return index;
    count = 0;
    for (const auto& box : observation.detections) {
        if (role(config, box.class_id) == TriggerRegion::HEAD && valid_box(box, observation, config.min_confidence) &&
            contains(observation.detections[match], box)) ++count;
    }
    return count == 1 ? match : index;
}
}

bool valid_trigger_config(const TriggerConfig& c) noexcept {
    if (c.hold_virtual_key < 0 || c.hold_virtual_key > 255 || c.hold_virtual_key == 1 ||
        !percent(c.range_percent) || !percent(c.head_width_percent) || !percent(c.head_height_percent) ||
        !percent(c.body_width_percent) || !percent(c.body_height_percent) ||
        !percent(c.general_width_percent) || !percent(c.general_height_percent) ||
        !std::isfinite(c.min_confidence) || c.min_confidence < 0.0f || c.min_confidence > 1.0f ||
        c.fire_delay_ms < 0 || c.fire_delay_ms > 1000 || c.shot_interval_ms < 1 || c.shot_interval_ms > 2000 ||
        c.press_duration_ms < 1 || c.press_duration_ms > 500 || c.max_hold_ms < 1 || c.max_hold_ms > 1000 ||
        c.max_observation_age_ms < 1 || c.max_observation_age_ms > 5000 ||
        !std::isfinite(c.sniper_body_aim_height_ratio) ||
        c.sniper_body_aim_height_ratio < 0.0f || c.sniper_body_aim_height_ratio > 1.0f ||
        !std::isfinite(c.lead_gate_ms) || c.lead_gate_ms < 0.0f || c.lead_gate_ms > 20.0f ||
        (c.fire_mode != TriggerFireMode::SINGLE && c.fire_mode != TriggerFireMode::AUTOMATIC) ||
        (c.fire_mode == TriggerFireMode::SINGLE && c.shot_interval_ms < c.press_duration_ms)) return false;
    for (const auto* ids : {&c.person_class_ids, &c.head_class_ids, &c.general_class_ids,
            &c.ct_class_ids, &c.t_class_ids}) {
        for (std::size_t i = 0; i < ids->size(); ++i) {
            if ((*ids)[i] < 0 || std::find(ids->begin(), ids->begin() + i, (*ids)[i]) != ids->begin() + i) return false;
        }
    }
    for (int id : c.person_class_ids) if (has(c.head_class_ids, id) || has(c.general_class_ids, id)) return false;
    for (int id : c.head_class_ids) if (has(c.general_class_ids, id)) return false;
    for (int id : c.ct_class_ids) if (has(c.t_class_ids, id)) return false;
    return true;
}

const char* TriggerReasonName(TriggerReason reason) noexcept {
    switch (reason) {
#define TRIGGER_REASON(value) case TriggerReason::value: return #value
        TRIGGER_REASON(NONE); TRIGGER_REASON(DISABLED); TRIGGER_REASON(INVALID_CONFIG); TRIGGER_REASON(WAIT_RELEASE);
        TRIGGER_REASON(PERMISSION); TRIGGER_REASON(INVALID_OBSERVATION); TRIGGER_REASON(TIMING_UNAVAILABLE);
        TRIGGER_REASON(STALE); TRIGGER_REASON(NO_CANDIDATE); TRIGGER_REASON(TARGET_CHANGED); TRIGGER_REASON(DELAY);
        TRIGGER_REASON(COOLDOWN); TRIGGER_REASON(WAIT_NEW_FRAME); TRIGGER_REASON(STOP_UNVERIFIED);
        TRIGGER_REASON(STOP_EXPIRED); TRIGGER_REASON(COMMAND_PENDING); TRIGGER_REASON(RELEASED);
        TRIGGER_REASON(UNKNOWN_RECEIPT); TRIGGER_REASON(CANCELED); TRIGGER_REASON(COUNTER_EXHAUSTED);
        TRIGGER_REASON(CONTEXT_CHANGED); TRIGGER_REASON(CONTEXT_UNAVAILABLE);
        TRIGGER_REASON(FIRE_DISABLED); TRIGGER_REASON(SPEED_GATE);
#undef TRIGGER_REASON
    }
    return "UNKNOWN";
}

bool TriggerController::configure(const TriggerConfig& config) noexcept {
    if (!valid_trigger_config(config) || state_.button_may_be_down || pending_ != TriggerButtonAction::NONE ||
        state_.stop_request_id != 0 || state_.faulted) return false;
    try {
        config_ = config;
        if (config.random_timing_enabled) timing_random_.seed(std::random_device{}());
    } catch (...) { config_valid_ = false; return false; }
    config_valid_ = true;
    candidate_valid_ = false;
    anchor_track_id_ = 0;
    release_seen_ = false;
    observation_failure_ = TriggerReason::NONE;
    state_.sampled_fire_delay_ms = config.fire_delay_ms;
    state_.sampled_release_interval_ms = 0;
    state_.filtered_giant_head_count = 0;
    state_.speed_gate_required = config.calibrated_speed_allow;
    state_.speed_gate_observed_allow = !config.calibrated_speed_allow;
    state_.phase = config.enabled ? TriggerPhase::WAITING : TriggerPhase::DISABLED;
    state_.reason = config.enabled ? TriggerReason::WAIT_RELEASE : TriggerReason::DISABLED;
    return true;
}

TriggerDecision TriggerController::result(TriggerTime now) const noexcept {
    TriggerDecision decision;
    decision.snapshot = state_;
    auto deadline = [&](TriggerTime value) {
        if (value > now && (decision.next_deadline == TriggerTime{} || value < decision.next_deadline)) decision.next_deadline = value;
    };
    if (candidate_valid_) {
        deadline(observation_expires_);
        deadline(qualified_at_ + Ms(state_.sampled_fire_delay_ms));
    }
    if (state_.phase == TriggerPhase::HELD) deadline(held_until_);
    deadline(cooldown_until_);
    if (state_.stop_request_id) { deadline(stop_expires_); deadline(stop_release_deadline_); }
    if (last_physical_left_down_at_ != TriggerTime{} &&
        (state_.context.weapon_class == weapon::WeaponClass::RIFLE ||
         state_.context.weapon_class == weapon::WeaponClass::SMG ||
         state_.context.weapon_class == weapon::WeaponClass::HEAVY)) {
        deadline(last_physical_left_down_at_ + Ms(240));
    }
    return decision;
}

TriggerDecision TriggerController::release(TriggerReason reason, TriggerTime now) noexcept {
    candidate_valid_ = false;
    anchor_track_id_ = 0;
    stop_wait_started_ = {};
    state_.stop_wait_started_at = {};
    state_.stop_wait_ms = -1;
    state_.region = TriggerRegion::NONE;
    state_.estimated_stop_request_id = 0;
    state_.stop_not_needed = false;
    state_.reason = reason;
    TriggerDecision decision;
    if (state_.button_may_be_down && pending_ != TriggerButtonAction::UP) {
        if (next_command_id_ == std::numeric_limits<std::uint64_t>::max()) {
            state_.faulted = true;
            state_.reason = TriggerReason::COUNTER_EXHAUSTED;
        } else {
            pending_ = TriggerButtonAction::UP;
            pending_at_ = now;
            state_.command_id = ++next_command_id_;
            decision.button_action = TriggerButtonAction::UP;
            decision.command_id = state_.command_id;
        }
    }
    if (state_.stop_request_id) {
        decision.stop_action = TriggerStopAction::CANCEL;
        decision.stop_request_id = state_.stop_request_id;
        state_.stop_request_id = 0;
    }
    state_.phase = state_.faulted ? TriggerPhase::FAULT : pending_ == TriggerButtonAction::UP ? TriggerPhase::UP_PENDING :
        config_.enabled ? TriggerPhase::WAITING : TriggerPhase::DISABLED;
    decision.snapshot = state_;
    return decision;
}

TriggerDecision TriggerController::cancel(TriggerReason reason, TriggerTime now) noexcept {
    release_seen_ = false;
    released_before_context_ = false;
    last_now_ = std::max(last_now_, now);
    return release(reason, now);
}

std::optional<TriggerDecision> TriggerController::check_context(const TriggerPermit& permit, TriggerTime now) noexcept {
    const auto previous = state_.context;
    state_.context = permit.context;
    const bool timing_required = config_.fire_mode == TriggerFireMode::SINGLE && permit.context.timing_required;
    const bool timing_changed = config_.fire_mode == TriggerFireMode::SINGLE &&
        (previous.timing_required != permit.context.timing_required ||
        (timing_required && (previous.generation != permit.context.generation ||
            previous.timing_valid != permit.context.timing_valid || previous.shot_hold_ms != permit.context.shot_hold_ms ||
            previous.fire_interval_ms != permit.context.fire_interval_ms)));
    const bool trust_changed = previous.trust_generation != permit.context.trust_generation ||
        previous.source_context_epoch != permit.context.source_context_epoch ||
        previous.session_trusted != permit.context.session_trusted;
    const bool team_changed = previous.team_filter_required != permit.context.team_filter_required ||
        (permit.context.team_filter_required && (previous.team_filter_valid != permit.context.team_filter_valid ||
            previous.team_epoch != permit.context.team_epoch));
    const bool weapon_changed = trust_changed || timing_changed || previous.required != permit.context.required ||
        (permit.context.required && (previous.generation != permit.context.generation || previous.valid != permit.context.valid));
    const bool changed = weapon_changed || team_changed;
    const bool available = (!permit.context.team_filter_required ||
        (permit.context.team_filter_valid && permit.context.team_epoch != 0)) &&
        (!permit.context.required || (permit.context.valid && permit.context.generation != 0)) &&
        (!timing_required || (permit.context.timing_valid && permit.context.generation != 0 &&
            permit.context.shot_hold_ms >= 1 && permit.context.shot_hold_ms <= 500 &&
            permit.context.fire_interval_ms >= permit.context.shot_hold_ms && permit.context.fire_interval_ms <= 2000));
    if (!changed && available) return std::nullopt;
    // 正常武器变更仍退出旧候选/旧按钮事务，只保留已观察过的健康持键许可。
    const bool team_only = !weapon_changed && (team_changed || permit.context.team_filter_required) &&
        (!permit.context.required || permit.context.valid) && (!timing_required || permit.context.timing_valid);
    const bool ordinary = team_only || (previous.required && permit.context.required && previous.session_trusted &&
        permit.context.session_trusted && previous.trust_generation != 0 && !trust_changed);
    const auto reason = available ? TriggerReason::CONTEXT_CHANGED : TriggerReason::CONTEXT_UNAVAILABLE;
    const bool healthy_permit = permit.enabled && permit.healthy && permit.focused && permit.armed && !permit.physical_left_down;
    const bool prior_released = released_before_context_;
    auto decision = ordinary ? release(reason, now) : cancel(reason, now);
    if (!available) {
        // 失效前或失效期间已观察到健康未按键时保留边沿起点，避免 GSI 短暂超时末尾提前按下允许键
        // 在恢复后死锁在 WAIT_RELEASE；若进入失效前就一直按住且期间未曾松开，则恢复后仍须真实松键。
        released_before_context_ = healthy_permit && (!permit.held || prior_released);
    } else if (healthy_permit && !permit.held) {
        release_seen_ = true;
        released_before_context_ = true;
    } else if (healthy_permit && !ordinary && prior_released) {
        // 失效前/失效期已观察到健康未按键，恢复当帧才首次按下允许键：视为合法新边沿，避免死锁 WAIT_RELEASE。
        release_seen_ = true;
        released_before_context_ = false;
    } else {
        released_before_context_ = false;
    }
    return decision;
}

bool TriggerController::select_candidate(const TriggerObservation& observation, TriggerTime now) noexcept {
    std::size_t selected = observation.detections.size();
    float best_margin = -1.0f, best_confidence = -1.0f;
    const bool is_sniper = state_.context.weapon_class == weapon::WeaponClass::SNIPER;
    const bool is_headshot_sniper = is_sniper &&
        (state_.context.is_headshot_sniper || state_.context.timing_weapon_id == "ssg08");
    const bool is_bolt_sniper = is_sniper &&
        (state_.context.is_bolt_sniper ||
         state_.context.timing_weapon_id == "awp" ||
         state_.context.timing_weapon_id == "ssg08");
    const bool sniper_scope_blocked = is_bolt_sniper && !observation.sniper_scope_ready;
    const TriggerRegion preferred = is_headshot_sniper
        ? TriggerRegion::HEAD
        : preferred_region(state_.context.weapon_class);
    std::size_t preferred_selected = observation.detections.size();
    float preferred_margin = -1.0f, preferred_confidence = -1.0f;
    const bool has_aim_track = observation.aim_track_id != 0 &&
        !observation.aim_target_predicted &&
        std::isfinite(observation.aim_target_x1) && std::isfinite(observation.aim_target_y1) &&
        std::isfinite(observation.aim_target_x2) && std::isfinite(observation.aim_target_y2) &&
        observation.aim_target_x2 > observation.aim_target_x1 &&
        observation.aim_target_y2 > observation.aim_target_y1;
    const Detection aim_box{
        observation.aim_target_x1, observation.aim_target_y1,
        observation.aim_target_x2, observation.aim_target_y2, 1.0f, 0};
    const auto matched_aim_track_id = [&](const Detection& box) noexcept -> std::uint64_t {
        if (!has_aim_track) return 0;
        if (iou(box, aim_box) > 0.35f) return observation.aim_track_id;
        const float cx = 0.5f * (box.x1 + box.x2);
        const float cy = 0.5f * (box.y1 + box.y2);
        if (cx >= aim_box.x1 && cx <= aim_box.x2 && cy >= aim_box.y1 && cy <= aim_box.y2) {
            return observation.aim_track_id;
        }
        return 0;
    };
    const bool lead_gate_ready = has_aim_track &&
        config_.lead_gate_ms > 0.0f &&
        observation.aim_target_confirmed &&
        std::isfinite(observation.aim_velocity_x) &&
        std::isfinite(observation.aim_velocity_y);
    const auto phantom_head_at = [&](std::size_t index) noexcept {
        return detector::detail::is_giant_phantom_head(
            observation.detections[index], index, observation.detections,
            config_.person_class_ids, config_.head_class_ids,
            config_.ct_class_ids, config_.t_class_ids,
            observation.roi_width, observation.roi_height, config_.min_confidence);
    };
    const auto phantom_body_at = [&](std::size_t index) noexcept {
        return detector::detail::is_giant_phantom_body(
            observation.detections[index], index, observation.detections,
            config_.person_class_ids, config_.head_class_ids,
            config_.ct_class_ids, config_.t_class_ids,
            observation.roi_width, observation.roi_height, config_.min_confidence);
    };
    for (std::size_t i = 0; !sniper_scope_blocked && i < observation.detections.size(); ++i) {
        const auto& box = observation.detections[i];
        if (!valid_box(box, observation, config_.min_confidence)) continue;
        const auto region = role(config_, box.class_id);
        if (region == TriggerRegion::NONE) continue;
        if (is_headshot_sniper && region != TriggerRegion::HEAD) continue;
        if ((region == TriggerRegion::HEAD && phantom_head_at(i)) ||
            (region == TriggerRegion::BODY && phantom_body_at(i))) {
            ++state_.filtered_giant_head_count;
            continue;
        }
        const float width = region == TriggerRegion::HEAD ? config_.head_width_percent :
            region == TriggerRegion::BODY ? config_.body_width_percent : config_.general_width_percent;
        const float height = region == TriggerRegion::HEAD ? config_.head_height_percent :
            region == TriggerRegion::BODY ? config_.body_height_percent : config_.general_height_percent;
        // 重狙/连狙“身体”收紧为上半身脊柱中轴核心（中心 36% 宽、纵向 [0.08, 0.46]），严禁框外侧空墙提前开枪；
        // 若显式设置了窄比例（body_height_percent < 99%，如单测），沿用 sniper_body_aim_height_ratio。
        const bool sniper_upper_chest_core =
            region == TriggerRegion::BODY &&
            is_sniper &&
            config_.body_height_percent >= 99.0f;
        const double box_w = static_cast<double>(box.x2) - box.x1;
        const double box_h = static_cast<double>(box.y2) - box.y1;
        const double body_center_y =
            region == TriggerRegion::BODY && is_sniper
                ? (sniper_upper_chest_core
                    ? static_cast<double>(box.y1) + box_h * 0.27
                    : static_cast<double>(box.y1) +
                          box_h * static_cast<double>(config_.sniper_body_aim_height_ratio))
                : (static_cast<double>(box.y1) + box.y2) / 2.0;
        const double box_center_x = (static_cast<double>(box.x1) + box.x2) / 2.0;
        const double scale = config_.range_percent / 100.0;
        const double half_w = sniper_upper_chest_core
            ? box_w * 0.18 * scale
            : box_w * width * scale / 200.0;
        const double half_h = sniper_upper_chest_core
            ? box_h * 0.19 * scale
            : box_h * height * scale / 200.0;
        const double dx = (observation.center_x - box_center_x) / half_w;
        const double dy = (observation.center_y - body_center_y) / half_h;
        // 围绕检测框中心等比缩小；100%沿用完整矩形，不扩大到框外。
        const double distance = std::max(std::abs(dx), std::abs(dy));
        float margin = -1.0f;
        if (distance <= 1.0) {
            margin = static_cast<float>(1.0 - distance);
        } else if (lead_gate_ready) {
            const std::size_t cand_anchor = anchor_index(config_, observation, i);
            if (matched_aim_track_id(observation.detections[cand_anchor]) != 0 ||
                matched_aim_track_id(box) != 0) {
                const double dt = std::min(static_cast<double>(config_.lead_gate_ms), 20.0) / 1000.0;
                const double box_w = static_cast<double>(box.x2) - box.x1;
                const double box_h = static_cast<double>(box.y2) - box.y1;
                const double shift_x = std::clamp(
                    static_cast<double>(observation.aim_velocity_x) * dt,
                    -box_w * 0.35, box_w * 0.35);
                const double shift_y = std::clamp(
                    static_cast<double>(observation.aim_velocity_y) * dt,
                    -box_h * 0.35, box_h * 0.35);
                const double toward_dot =
                    shift_x * (static_cast<double>(observation.center_x) - box_center_x) +
                    shift_y * (static_cast<double>(observation.center_y) - body_center_y);
                if (toward_dot > 0.0) {
                    const double lead_dx = (observation.center_x - (box_center_x + shift_x)) / half_w;
                    const double lead_dy = (observation.center_y - (body_center_y + shift_y)) / half_h;
                    const double lead_distance = std::max(std::abs(lead_dx), std::abs(lead_dy));
                    if (lead_distance <= 1.0) {
                        margin = static_cast<float>(std::max(0.0, 1.0 - lead_distance) * 0.5);
                    }
                }
            }
        }
        if (margin < 0.0f) continue;
        if (is_bolt_sniper && observation.aim_lock_active && has_aim_track &&
            std::isfinite(observation.aim_point_x) && std::isfinite(observation.aim_point_y)) {
            const std::size_t cand_anchor = anchor_index(config_, observation, i);
            if (matched_aim_track_id(observation.detections[cand_anchor]) != 0 ||
                matched_aim_track_id(box) != 0) {
                const double tol_x = std::min(8.0, std::max(2.5, half_w * 0.60));
                const double tol_y = std::min(10.0, std::max(3.0, half_h * 0.60));
                if (std::abs(static_cast<double>(observation.center_x) - observation.aim_point_x) > tol_x ||
                    std::abs(static_cast<double>(observation.center_y) - observation.aim_point_y) > tol_y) {
                    continue;
                }
            }
        }
        if (margin > best_margin || (margin == best_margin && box.confidence > best_confidence)) {
            selected = i; best_margin = margin; best_confidence = box.confidence;
        }
        if (preferred != TriggerRegion::NONE && region == preferred &&
            (margin > preferred_margin ||
             (margin == preferred_margin && box.confidence > preferred_confidence))) {
            preferred_selected = i; preferred_margin = margin; preferred_confidence = box.confidence;
        }
    }
    // 只改变“优先选谁”，身体/头部仍各自保留资格；只有单框时自然回退到该框。
    // 2026-12-08 起步枪/冲锋枪/重机枪不再强制等头：准星在身体时就允许打身体，
    // 爆头与否交给 Aim 的瞄点和玩家准星位置；手枪/霰弹枪的降级路径不变。
    if (preferred_selected != observation.detections.size()) {
        selected = preferred_selected; best_margin = preferred_margin; best_confidence = preferred_confidence;
    }
    unsigned matches = 0;
    std::size_t matched_anchor = observation.detections.size();
    // 成对头框折叠到人体索引，只计一次；关联检查包含未覆盖准星的有效检测。
    if (candidate_valid_) {
        for (std::size_t i = 0; i < observation.detections.size(); ++i) {
            const auto& box = observation.detections[i];
            if (!valid_box(box, observation, config_.min_confidence) ||
                (role(config_, box.class_id) == TriggerRegion::HEAD && phantom_head_at(i)) ||
                (role(config_, box.class_id) == TriggerRegion::BODY && phantom_body_at(i)) ||
                anchor_index(config_, observation, i) != i) continue;
            const bool id_match = anchor_track_id_ != 0 &&
                matched_aim_track_id(box) == anchor_track_id_;
            if (role(config_, box.class_id) == anchor_region_ && (id_match || iou(anchor_, box) > 0.5f)) {
                ++matches;
                matched_anchor = i;
            }
        }
    }
    if (selected == observation.detections.size()) {
        // 范围只决定新点射准入。已ACK的短点射在唯一原目标仍可关联时完成原按住时长。
        // NONE明确本帧没有准入区域；期满后不能借此观测再发一枪。
        if (config_.fire_mode != TriggerFireMode::SINGLE || state_.phase != TriggerPhase::HELD ||
            pending_ != TriggerButtonAction::NONE || !candidate_valid_ || matches != 1) return false;
        anchor_ = observation.detections[matched_anchor];
        anchor_track_id_ = matched_aim_track_id(anchor_);
        state_.region = TriggerRegion::NONE;
        state_.normalized_margin = 0.0f;
        return true;
    }
    const std::size_t selected_anchor = anchor_index(config_, observation, selected);
    const auto& next_anchor = observation.detections[selected_anchor];
    const auto next_region = role(config_, next_anchor.class_id);
    const std::uint64_t next_track_id = matched_aim_track_id(next_anchor);
    const bool same = candidate_valid_ && next_region == anchor_region_ &&
        ((anchor_track_id_ != 0 && next_track_id != 0)
            ? (anchor_track_id_ == next_track_id)
            : (matches == 1 && iou(anchor_, next_anchor) > 0.5f));
    if (!same) {
        if (next_candidate_id_ == std::numeric_limits<std::uint64_t>::max()) return false;
        state_.candidate_id = ++next_candidate_id_;
        qualified_at_ = now;
        state_.sampled_fire_delay_ms = config_.random_timing_enabled
            ? jittered_interval(timing_random_,45,65) : config_.fire_delay_ms;
        state_.reason = TriggerReason::TARGET_CHANGED;
    }
    anchor_ = next_anchor;
    anchor_region_ = next_region;
    anchor_track_id_ = next_track_id;
    state_.region = role(config_, observation.detections[selected].class_id);
    state_.normalized_margin = best_margin;
    candidate_valid_ = true;
    return true;
}

TriggerDecision TriggerController::observe(const TriggerObservation& observation, const TriggerPermit& permit, TriggerTime now) noexcept {
    if (now < last_now_) return cancel(TriggerReason::INVALID_OBSERVATION, last_now_);
    last_now_ = now;
    state_.speed_gate_required = config_.calibrated_speed_allow;
    state_.speed_gate_observed_allow = !config_.calibrated_speed_allow || permit.speed_gate_allow;
    // 暂停期间仍观察安全许可，不能让武器不可用遮蔽失焦或人工接管。
    if (const auto canceled = check_permission(permit, now)) return *canceled;
    if (const auto canceled = check_context(permit, now)) return *canceled;
    const auto reject_observation = [&](TriggerReason reason) {
        observation_failure_ = reason;
        return release(reason, now);
    };
    if (permit.context.team_filter_required && observation.team_epoch != permit.context.team_epoch)
        return reject_observation(TriggerReason::CONTEXT_CHANGED);
    const bool same_epoch = observation.epoch == state_.observation_epoch;
    if (!observation.valid || observation.epoch == 0 || observation.sequence == 0 ||
        (same_epoch && observation.sequence <= state_.observation_sequence) ||
        observation.roi_width <= 0 || observation.roi_height <= 0 ||
        !std::isfinite(observation.center_x) || !std::isfinite(observation.center_y) ||
        observation.center_x < 0 || observation.center_y < 0 || observation.center_x >= observation.roi_width ||
        observation.center_y >= observation.roi_height) return reject_observation(TriggerReason::INVALID_OBSERVATION);
    if (!observation.timing_valid || observation.observed_at == TriggerTime{} || observation.uncertainty.count() < 0 ||
        observation.observed_at > now) return reject_observation(TriggerReason::TIMING_UNAVAILABLE);
    const auto max_age = std::chrono::duration_cast<std::chrono::nanoseconds>(Ms(config_.max_observation_age_ms));
    if (observation.uncertainty >= max_age || now - observation.observed_at >= max_age - observation.uncertainty)
        return reject_observation(TriggerReason::STALE);
    observation_failure_ = TriggerReason::NONE;
    const bool geometry_changed = roi_width_ != observation.roi_width || roi_height_ != observation.roi_height ||
        center_x_ != observation.center_x || center_y_ != observation.center_y;
    // 测量世代只隔离候选与停稳证据，不代表可信输入会话重新开始。
    // 健康松键资格由 permission/context 的真实取消维护，不能因相机重建抹除。
    const bool rebuilt_epoch = !same_epoch && state_.observation_epoch != 0;
    const auto previous_id = state_.candidate_id;
    const bool had_candidate = candidate_valid_;
    if (!same_epoch || geometry_changed || now >= observation_expires_) {
        candidate_valid_ = false;
        anchor_track_id_ = 0;
    }
    state_.observation_epoch = observation.epoch;
    state_.observation_sequence = observation.sequence;
    center_x_ = observation.center_x; center_y_ = observation.center_y;
    roi_width_ = observation.roi_width; roi_height_ = observation.roi_height;
    observation_expires_ = observation.observed_at + (max_age - observation.uncertainty);
    if (rebuilt_epoch && (state_.button_may_be_down || state_.stop_request_id != 0))
        return release(TriggerReason::TARGET_CHANGED, now);
    if (!select_candidate(observation, now)) return release(TriggerReason::NO_CANDIDATE, now);
    if (had_candidate && state_.candidate_id != previous_id && (state_.button_may_be_down || state_.stop_request_id))
        return release(TriggerReason::TARGET_CHANGED, now);
    return tick(permit, now);
}

std::optional<TriggerDecision> TriggerController::check_permission(const TriggerPermit& permit, TriggerTime now) noexcept {
    state_.permission_block = TriggerPermissionBlock::NONE;
    if (!config_valid_) return cancel(TriggerReason::INVALID_CONFIG, now);
    if (!config_.enabled || !permit.enabled) return cancel(TriggerReason::DISABLED, now);
    if (permit.healthy && permit.physical_left_down) {
        last_physical_left_down_at_ = now;
        physical_left_was_down_ = true;
    } else if (permit.healthy && physical_left_was_down_) {
        last_physical_left_down_at_ = now;
        physical_left_was_down_ = false;
    }
    if (!permit.healthy || !permit.focused || !permit.armed || permit.physical_left_down) {
        state_.permission_block = !permit.healthy ? TriggerPermissionBlock::INPUT_UNHEALTHY :
            !permit.focused ? TriggerPermissionBlock::NOT_FOCUSED :
            !permit.armed ? TriggerPermissionBlock::NOT_ARMED : TriggerPermissionBlock::MANUAL_FIRE;
        // 只有人工左键这一项阻断时，松开左键即可重新武装；其他许可失效仍要求真实释放。
        manual_left_rearm_ = permit.healthy && permit.focused && permit.armed && permit.physical_left_down;
        return cancel(TriggerReason::PERMISSION, now);
    }
    return std::nullopt;
}

void TriggerController::note_wait_stop(TriggerTime now) noexcept {
    if (state_.phase != TriggerPhase::WAIT_STOP) stop_wait_started_ = now;
    state_.phase = TriggerPhase::WAIT_STOP;
    state_.reason = TriggerReason::STOP_UNVERIFIED;
    state_.stop_wait_started_at = stop_wait_started_;
    state_.stop_wait_ms = stop_wait_started_ == TriggerTime{} ? -1 :
        std::chrono::duration_cast<std::chrono::milliseconds>(now - stop_wait_started_).count();
}

TriggerDecision TriggerController::tick(const TriggerPermit& permit, TriggerTime now) noexcept {
    if (now < last_now_) return cancel(TriggerReason::INVALID_OBSERVATION, last_now_);
    last_now_ = now;
    state_.speed_gate_required = config_.calibrated_speed_allow;
    state_.speed_gate_observed_allow = !config_.calibrated_speed_allow || permit.speed_gate_allow;
    if (const auto canceled = check_permission(permit, now)) return *canceled;
    if (const auto canceled = check_context(permit, now)) return *canceled;
    if (!permit.held) {
        manual_left_rearm_ = false;
        release_seen_ = true;
        released_before_context_ = true;
        return release(TriggerReason::RELEASED, now);
    }
    released_before_context_ = false;
    // 人工左键松开：允许键仍按住也视为重新武装，避免点按一次后扳机永久停摆。
    if (manual_left_rearm_) {
        manual_left_rearm_ = false;
        release_seen_ = true;
    }
    if (state_.faulted) return result(now);
    if (!release_seen_) return release(TriggerReason::WAIT_RELEASE, now);
    const bool automatic_weapon_class =
        permit.context.weapon_class == weapon::WeaponClass::RIFLE ||
        permit.context.weapon_class == weapon::WeaponClass::SMG ||
        permit.context.weapon_class == weapon::WeaponClass::HEAVY;
    if (automatic_weapon_class && last_physical_left_down_at_ != TriggerTime{} &&
        now < last_physical_left_down_at_ + Ms(240)) {
        state_.phase = TriggerPhase::COOLDOWN;
        state_.reason = TriggerReason::COOLDOWN;
        return result(now);
    }
    if (!candidate_valid_) return release(observation_failure_ == TriggerReason::NONE ?
        TriggerReason::NO_CANDIDATE : observation_failure_, now);
    if (now >= observation_expires_) return release(TriggerReason::STALE, now);
    if (config_.require_stop && config_.allow_estimated_stop && pending_ != TriggerButtonAction::UP) {
        const bool qualified = permit.stop_estimated_qualified && permit.estimated_stop_request_id != 0;
        const bool same_stop = state_.stop_not_needed ? permit.stop_not_needed :
            (qualified && state_.estimated_stop_request_id == permit.estimated_stop_request_id);
        if (state_.button_may_be_down && !same_stop)
            return release(TriggerReason::STOP_EXPIRED, now);
        if (!state_.button_may_be_down) {
            state_.stop_not_needed = permit.stop_not_needed;
            state_.estimated_stop_request_id = qualified && !permit.stop_not_needed ? permit.estimated_stop_request_id : 0;
        }
    }
    if (config_.require_stop && !config_.allow_estimated_stop && state_.stop_request_id) {
        stop_expires_ = permit.stop_expires_at;
        stop_release_deadline_ = permit.stop_release_deadline;
        const bool qualified = permit.stop_observed_qualified && permit.stop_request_id == state_.stop_request_id &&
            permit.stop_observation_epoch == state_.observation_epoch && stop_expires_ > now && stop_release_deadline_ > now;
        if (!qualified && state_.button_may_be_down) return release(TriggerReason::STOP_EXPIRED, now);
        if (stop_release_deadline_ != TriggerTime{} && stop_release_deadline_ <= now)
            return release(TriggerReason::STOP_EXPIRED, now);
    }
    if (pending_ != TriggerButtonAction::NONE) { state_.reason = TriggerReason::COMMAND_PENDING; return result(now); }
    if (state_.button_may_be_down) {
        if (now >= held_until_) {
            const auto region = state_.region;
            auto decision = release(TriggerReason::RELEASED, now);
            // 正常点射结束不意味着准星离域，连续驻留与冷却互相独立。
            candidate_valid_ = region != TriggerRegion::NONE;
            state_.region = region;
            decision.snapshot = state_;
            return decision;
        }
        return result(now);
    }
    if (config_.require_stop && !config_.allow_estimated_stop && state_.stop_request_id == 0) {
        if (permit.next_stop_request_id == 0 || permit.next_stop_request_id <= last_stop_id_) {
            note_wait_stop(now); return result(now);
        }
        state_.stop_request_id = permit.next_stop_request_id;
        last_stop_id_ = state_.stop_request_id;
        note_wait_stop(now);
        auto decision = result(now);
        decision.stop_action = TriggerStopAction::REQUEST;
        decision.stop_request_id = state_.stop_request_id;
        return decision;
    }
    if (now < qualified_at_ + Ms(state_.sampled_fire_delay_ms)) {
        state_.phase = TriggerPhase::QUALIFYING; state_.reason = TriggerReason::DELAY; return result(now);
    }
    const bool stop_qualified = config_.allow_estimated_stop ?
        (permit.stop_not_needed || (permit.stop_estimated_qualified && permit.estimated_stop_request_id != 0)) :
        (permit.stop_observed_qualified && permit.stop_request_id == state_.stop_request_id &&
            permit.stop_observation_epoch == state_.observation_epoch && permit.stop_expires_at > now && permit.stop_release_deadline > now);
    if (config_.require_stop && !stop_qualified) {
        note_wait_stop(now); return result(now);
    }
    if (now < cooldown_until_) { state_.phase = TriggerPhase::COOLDOWN; state_.reason = TriggerReason::COOLDOWN; return result(now); }
    if (state_.observation_epoch == last_down_epoch_ && state_.observation_sequence <= last_down_sequence_) {
        state_.reason = TriggerReason::WAIT_NEW_FRAME; return result(now);
    }
    // 保留候选与急停调试；不开枪不产生命令、按钮债务或伪造回执。
    if (!config_.fire_enabled) {
        state_.phase = TriggerPhase::QUALIFYING;
        state_.reason = TriggerReason::FIRE_DISABLED;
        return result(now);
    }
    if (config_.calibrated_speed_allow && !permit.speed_gate_allow) {
        state_.phase = TriggerPhase::QUALIFYING;
        state_.reason = TriggerReason::SPEED_GATE;
        return result(now);
    }
    if (next_command_id_ == std::numeric_limits<std::uint64_t>::max()) {
        state_.faulted = true; state_.phase = TriggerPhase::FAULT; state_.reason = TriggerReason::COUNTER_EXHAUSTED; return result(now);
    }
    pending_ = TriggerButtonAction::DOWN;
    state_.firing_context = state_.context;
    state_.firing_context_available = true;
    const bool weapon_timing = config_.fire_mode == TriggerFireMode::SINGLE && permit.context.timing_required;
    active_hold_ms_ = config_.fire_mode == TriggerFireMode::AUTOMATIC ? config_.max_hold_ms :
        weapon_timing ? permit.context.shot_hold_ms : config_.press_duration_ms;
    active_interval_ms_ = weapon_timing ? permit.context.fire_interval_ms : config_.shot_interval_ms;
    state_.sampled_release_interval_ms = config_.random_timing_enabled
        ? jittered_interval(timing_random_,120,180) : 0;
    unconfirmed_down_ = true;
    pending_at_ = now;
    state_.command_id = ++next_command_id_;
    state_.button_may_be_down = true;
    state_.stop_wait_started_at = stop_wait_started_;
    state_.stop_wait_ms = stop_wait_started_ == TriggerTime{} ? -1 :
        std::chrono::duration_cast<std::chrono::milliseconds>(now - stop_wait_started_).count();
    stop_wait_started_ = {};
    state_.phase = TriggerPhase::DOWN_PENDING;
    state_.reason = TriggerReason::NONE;
    last_down_epoch_ = state_.observation_epoch; last_down_sequence_ = state_.observation_sequence;
    auto decision = result(now);
    decision.button_action = TriggerButtonAction::DOWN; decision.command_id = state_.command_id;
    return decision;
}

bool TriggerController::withdraw_unsent(std::uint64_t down_command_id, TriggerTime now) noexcept {
    const bool down_matches = pending_ == TriggerButtonAction::DOWN && state_.command_id == down_command_id;
    const bool release_matches = pending_ == TriggerButtonAction::UP && down_command_id != 0 &&
        state_.command_id > down_command_id && state_.command_id - down_command_id == 1;
    if (down_command_id == 0 || state_.faulted || !unconfirmed_down_ ||
        (!down_matches && !release_matches) || now < last_now_) return false;
    last_now_ = now;
    pending_ = TriggerButtonAction::NONE;
    unconfirmed_down_ = false;
    state_.button_may_be_down = false;
    state_.phase = config_.enabled ? TriggerPhase::WAITING : TriggerPhase::DISABLED;
    return true;
}

TriggerDecision TriggerController::acknowledge(const TriggerReceipt& receipt, TriggerTime now) noexcept {
    if (pending_ == TriggerButtonAction::NONE || receipt.command_id != state_.command_id || receipt.action != pending_) return result(now);
    const auto submitted_at = receipt.submitted_at == TriggerTime{} ? receipt.completed_at : receipt.submitted_at;
    const auto protocol_ack_at = receipt.protocol_ack_received_at == TriggerTime{} ?
        receipt.completed_at : receipt.protocol_ack_received_at;
    const bool valid_time = now >= last_now_ && receipt.completed_at >= pending_at_ && receipt.completed_at <= now &&
        submitted_at >= pending_at_ && submitted_at <= protocol_ack_at && protocol_ack_at <= receipt.completed_at;
    last_now_ = std::max(last_now_, now);
    if (!valid_time || receipt.status == TriggerReceiptStatus::UNKNOWN) {
        state_.faulted = true;
        state_.phase = TriggerPhase::FAULT;
        state_.reason = TriggerReason::UNKNOWN_RECEIPT;
        if (pending_ == TriggerButtonAction::DOWN) return release(TriggerReason::UNKNOWN_RECEIPT, now);
        return result(now);
    }
    const auto action = pending_;
    pending_ = TriggerButtonAction::NONE;
    if (receipt.status == TriggerReceiptStatus::NOT_SENT) {
        if (action == TriggerButtonAction::DOWN) { state_.button_may_be_down = false; unconfirmed_down_ = false; }
        else {
            // UP未发出仍保留同一清理命令，后续有界幂等重试的ACK必须能消债。
            pending_ = TriggerButtonAction::UP;
            state_.faulted = true; state_.phase = TriggerPhase::FAULT;
            state_.reason = TriggerReason::UNKNOWN_RECEIPT; return result(now);
        }
        return release(TriggerReason::CANCELED, now);
    }
    if (action == TriggerButtonAction::DOWN) {
        unconfirmed_down_ = false;
        state_.phase = TriggerPhase::HELD;
        cooldown_until_ = submitted_at + Ms(active_interval_ms_);
        // 与人工点射测试工具一致；连续扫射仍保持既有后端完成相位。
        held_until_ = (config_.fire_mode == TriggerFireMode::SINGLE ? protocol_ack_at : receipt.completed_at) + Ms(active_hold_ms_);
        if (now >= observation_expires_) return release(TriggerReason::STALE, now);
        if (config_.require_stop && !config_.allow_estimated_stop && (now >= stop_expires_ || now >= stop_release_deadline_))
            return release(TriggerReason::STOP_EXPIRED, now);
        if (now >= held_until_) return release(TriggerReason::RELEASED, now);
    } else {
        // 取消抢在 down 回执之前时，不能把可能已开火的事务当成没有冷却。
        // up 完成是可证明的保守参考；过期 down 回执不会推进新事务。
        if (unconfirmed_down_) cooldown_until_ = std::max(cooldown_until_, receipt.completed_at + Ms(active_interval_ms_));
        unconfirmed_down_ = false;
        state_.button_may_be_down = false;
        if (config_.random_timing_enabled) {
            // 只限制下一次DOWN，不延迟本次UP或方向归还；武器DOWN间隔
            // 下限仍保留。下一发候选驻留与此松开间隔并行，不串联等待。
            cooldown_until_ = std::max(cooldown_until_,
                receipt.completed_at + Ms(state_.sampled_release_interval_ms));
            if (candidate_valid_) {
                qualified_at_ = receipt.completed_at;
                state_.sampled_fire_delay_ms = jittered_interval(timing_random_,45,65);
            }
        }
        state_.phase = state_.faulted ? TriggerPhase::FAULT : TriggerPhase::COOLDOWN;
    }
    return result(now);
}
