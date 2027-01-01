#ifndef RUNTIME_AIM_FRAME_INTERNAL_H
#define RUNTIME_AIM_FRAME_INTERNAL_H

#include <limits>
#include "auto_stop/auto_stop_worker.h"
#include "detector/head_geometry_guard_internal.h"
#include "detector/scene_state_guard_internal.h"
#include "runtime/camera_motion_internal.h"
#include "runtime/runtime_internal.h"
#include "runtime/weapon_context_internal.h"
#include "runtime/team_filter_internal.h"

namespace runtime::detail {

struct PreparedAimFrame {
    AimFrame frame;
    bool reset_aim = false;
    double background_motion_ms = 0.0;
};

inline std::uint32_t filter_giant_phantom_heads(
        std::vector<Detection>& detections,
        const AimConfig& aim_config,
        const TeamFilterConfig& team_filter,
        int roi_width,
        int roi_height,
        std::vector<Detection>* raw_detections_out = nullptr) {
    return detector::detail::filter_giant_phantom_heads_in_place(
        detections, aim_config.person_class_ids, aim_config.head_class_ids,
        team_filter.ct_class_ids, team_filter.t_class_ids,
        roi_width, roi_height, 0.0f, raw_detections_out);
}

inline bool suppress_flashbang_whiteout(
        const cv::Mat& bgr_image,
        std::vector<Detection>& detections,
        detector::detail::SceneStateMetrics* metrics_out = nullptr) noexcept {
    return detector::detail::suppress_flashbang_whiteout_detections(
        bgr_image, detections, metrics_out);
}

inline bool apply_scene_state_guard(
        const cv::Mat& bgr_image,
        std::vector<Detection>& detections,
        detector::detail::SceneStateMetrics* metrics_out = nullptr,
        const detector::detail::GsiSceneHints& gsi_hints = {}) noexcept {
    return detector::detail::apply_scene_state_guard(
        bgr_image, detections, metrics_out, gsi_hints);
}

struct AimWeaponSessionDecision {
    bool allowed = false;
    bool reset_aim = false;
    std::uint64_t generation = 0;
    weapon::Team team = weapon::Team::UNKNOWN;
    std::uint64_t team_epoch = 0;
    bool team_valid = false;
    weapon::GamePhase game_phase = weapon::GamePhase::UNKNOWN;
    weapon::WeaponClass weapon_class = weapon::WeaponClass::UNKNOWN;
    bool is_single_tap_pistol = false;
    bool is_pistol = false;
    bool is_fast_pistol = false;
    bool is_headshot_sniper = false;
    bool is_bolt_sniper = false;
};

// 持续按住左键压枪时所有武器瞄点切身体，保证有效射击；其余情况：
// 手枪始终优先头，所有狙击（含 ssg08 与 awp）统一瞄准上胸身体；步枪/冲锋枪/机枪/霰弹枪默认身体，
// 只有准星已落在头框上半部（真正瞄脸）时才切头。该策略只影响瞄点，
// 不改变开火许可；手枪不受影响。
inline AimFrame::PreferredPart aim_preferred_part(
        weapon::WeaponClass weapon_class, bool physical_left_down,
        bool is_headshot_sniper = false) noexcept {
    if (is_headshot_sniper) return AimFrame::PreferredPart::HEAD;
    if (physical_left_down) return AimFrame::PreferredPart::BODY;
    switch (weapon_class) {
    case weapon::WeaponClass::PISTOL:
        return AimFrame::PreferredPart::HEAD;
    case weapon::WeaponClass::SHOTGUN:
        return AimFrame::PreferredPart::BODY;
    case weapon::WeaponClass::SNIPER:
        return AimFrame::PreferredPart::BODY;
    case weapon::WeaponClass::RIFLE:
    case weapon::WeaponClass::SMG:
    case weapon::WeaponClass::HEAVY:
        return AimFrame::PreferredPart::BODY;
    default:
        return AimFrame::PreferredPart::BODY;
    }
}

// 步枪/冲锋枪/机枪/霰弹枪按准星是否真正压在头部选部位：准星落在头框
// 上半部（顶部 35%）才进入瞄头；一旦进入，允许保持到 85% 头高，只有
// 离开头框或降到 85% 以下才回到身体。身体瞄点在头框下缘/颈部时不会再
// 被拉成爆头，也避免身体/头部逐帧翻转导致目标点和急停许可抖动。
// 手枪/狙击沿用固定策略。
inline bool aim_part_is_dynamic(weapon::WeaponClass value) noexcept {
    return value == weapon::WeaponClass::RIFLE ||
        value == weapon::WeaponClass::SMG ||
        value == weapon::WeaponClass::HEAVY ||
        value == weapon::WeaponClass::SHOTGUN;
}

inline AimFrame::PreferredPart aim_preferred_part(
        weapon::WeaponClass weapon_class, bool physical_left_down,
        std::span<const Detection> detections, float center_x, float center_y,
        const AimConfig& config, int roi_width, int roi_height,
        bool is_headshot_sniper = false) noexcept {
    if (!aim_part_is_dynamic(weapon_class)) {
        return aim_preferred_part(weapon_class, physical_left_down, is_headshot_sniper);
    }
    // 持续压枪时统一瞄身体，避免自动扳机在扫射中追头造成抖动。
    if (physical_left_down) return AimFrame::PreferredPart::BODY;
    if (roi_width <= 0 || roi_height <= 0) return AimFrame::PreferredPart::BODY;
    for (const auto& detection : detections) {
        const bool head = std::find(config.head_class_ids.begin(), config.head_class_ids.end(), detection.class_id) !=
            config.head_class_ids.end();
        if (!head || !(detection.x2 > detection.x1) || !(detection.y2 > detection.y1)) continue;
        const float head_width = detection.x2 - detection.x1;
        const float head_height = detection.y2 - detection.y1;
        const float x_margin = 0.08f * head_width;
        const float upper_bound = detection.y1 + 0.85f * head_height;
        if (center_x >= detection.x1 - x_margin && center_x <= detection.x2 + x_margin &&
            center_y >= detection.y1 && center_y <= upper_bound) {
            return AimFrame::PreferredPart::HEAD;
        }
    }
    return AimFrame::PreferredPart::BODY;
}

// 生产用部位门：步枪顺势瞄头区收紧至头框上部 85%（滞回 105% + 左右 8% 头宽容差），
// 避免锁骨上胸瞄点（0.235）误触发 HEAD 导致压枪飘头；持续压枪超 55ms 即回落 BODY。
inline constexpr auto kAimPartHeadLossHold = std::chrono::milliseconds(16);
inline constexpr auto kAimPartRecoilFallbackDelay = std::chrono::milliseconds(55);

class AimPartGate final {
public:
    void reset() noexcept {
        part_ = AimFrame::PreferredPart::BODY;
        has_last_head_box_ = false;
        last_head_inside_at_ = {};
        last_target_track_id_ = 0;
        left_down_started_at_ = {};
    }

    AimFrame::PreferredPart update(weapon::WeaponClass weapon_class, bool physical_left_down,
            std::span<const Detection> detections, float center_x, float center_y,
            const AimConfig& config, int roi_width, int roi_height,
            std::chrono::steady_clock::time_point now = {},
            std::uint64_t active_target_track_id = 0,
            bool is_headshot_sniper = false) noexcept {
        if (weapon_class != weapon_) {
            weapon_ = weapon_class;
            reset();
        }
        if (!aim_part_is_dynamic(weapon_class)) {
            reset();
            return aim_preferred_part(weapon_class, physical_left_down, is_headshot_sniper);
        }
        if (roi_width <= 0 || roi_height <= 0) {
            reset();
            return part_;
        }
        if (physical_left_down) {
            if (now == std::chrono::steady_clock::time_point{}) {
                reset();
                return part_;
            }
            if (left_down_started_at_ == std::chrono::steady_clock::time_point{}) {
                left_down_started_at_ = now;
            }
            if (part_ == AimFrame::PreferredPart::BODY ||
                (now >= left_down_started_at_ &&
                 now - left_down_started_at_ >= kAimPartRecoilFallbackDelay)) {
                const auto saved_down_at = left_down_started_at_;
                reset();
                left_down_started_at_ = saved_down_at;
                return AimFrame::PreferredPart::BODY;
            }
        } else {
            left_down_started_at_ = {};
        }
        if (last_target_track_id_ != 0 && active_target_track_id != 0 &&
            active_target_track_id != last_target_track_id_) {
            const auto saved_down_at = left_down_started_at_;
            reset();
            left_down_started_at_ = saved_down_at;
        }
        if (active_target_track_id != 0) {
            last_target_track_id_ = active_target_track_id;
        }
        // 进入：头框上部 85%（左右 8% 容差）；已瞄头时滞回保持到 105% 头高。
        const float upper_ratio = part_ == AimFrame::PreferredPart::HEAD ? 1.05f : 0.85f;
        const Detection* matched_head = nullptr;
        bool previous_head_still_present = false;
        for (const auto& detection : detections) {
            const bool head = std::find(config.head_class_ids.begin(), config.head_class_ids.end(), detection.class_id) !=
                config.head_class_ids.end();
            if (!head || !(detection.x2 > detection.x1) || !(detection.y2 > detection.y1)) continue;
            const float head_width = detection.x2 - detection.x1;
            const float head_height = detection.y2 - detection.y1;
            const float x_margin = 0.08f * head_width;
            if (center_x >= detection.x1 - x_margin && center_x <= detection.x2 + x_margin &&
                center_y >= detection.y1 && center_y <= detection.y1 + upper_ratio * head_height) {
                matched_head = &detection;
                break;
            }
            if (has_last_head_box_ && same_head_region(last_head_box_, detection)) {
                previous_head_still_present = true;
            }
        }
        if (matched_head != nullptr) {
            part_ = AimFrame::PreferredPart::HEAD;
            last_head_box_ = *matched_head;
            has_last_head_box_ = true;
            if (now != std::chrono::steady_clock::time_point{}) {
                last_head_inside_at_ = now;
            }
            return part_;
        }
        // 仅当原头框本帧短暂漏检（而非原头框仍在场且准星移出 125% 范围）时，
        // 在 16ms 保持窗口内维持 HEAD。
        const bool brief_head_loss = part_ == AimFrame::PreferredPart::HEAD &&
            !previous_head_still_present &&
            now != std::chrono::steady_clock::time_point{} &&
            last_head_inside_at_ != std::chrono::steady_clock::time_point{} &&
            now >= last_head_inside_at_ &&
            (now - last_head_inside_at_) <= kAimPartHeadLossHold;
        if (brief_head_loss) {
            return AimFrame::PreferredPart::HEAD;
        }
        part_ = AimFrame::PreferredPart::BODY;
        has_last_head_box_ = false;
        last_head_inside_at_ = {};
        return part_;
    }

private:
    static bool same_head_region(const Detection& a, const Detection& b) noexcept {
        const float aw = a.x2 - a.x1;
        const float ah = a.y2 - a.y1;
        const float bw = b.x2 - b.x1;
        const float bh = b.y2 - b.y1;
        const float acx = (a.x1 + a.x2) * 0.5f;
        const float acy = (a.y1 + a.y2) * 0.5f;
        const float bcx = (b.x1 + b.x2) * 0.5f;
        const float bcy = (b.y1 + b.y2) * 0.5f;
        return std::abs(acx - bcx) <= std::max(aw, bw) * 1.5f &&
            std::abs(acy - bcy) <= std::max(ah, bh) * 1.5f;
    }

    AimFrame::PreferredPart part_ = AimFrame::PreferredPart::BODY;
    weapon::WeaponClass weapon_ = weapon::WeaponClass::UNKNOWN;
    Detection last_head_box_{};
    bool has_last_head_box_ = false;
    std::chrono::steady_clock::time_point last_head_inside_at_{};
    std::uint64_t last_target_track_id_ = 0;
    std::chrono::steady_clock::time_point left_down_started_at_{};
};

// 仅由 pipeline 线程推进。普通武器变化撤销旧目标/命令；信任断点才撤销持键恢复资格。
class AimWeaponSessionGate final {
public:
    AimWeaponSessionDecision update(const weapon::WeaponSnapshot& weapon, bool weapon_required,
            const source_context::SourceContextSnapshot& source, bool focus_required,
            bool hold_active, weapon::Clock::time_point now, bool team_filter_required = false) {
        const bool team_allowed = !team_filter_required || (weapon_required && team_context_valid(weapon, now));
        const auto team_epoch = team_filter_required ? weapon.team_epoch : 0;
        const auto team = team_filter_required ? weapon.team : weapon::Team::UNKNOWN;
        const auto phase = team_filter_required ? weapon.game_phase : weapon::GamePhase::UNKNOWN;
        const bool trusted = !weapon_required || weapon_session_trusted(weapon, now);
        const bool ready = !weapon_required || weapon_ready(weapon, now);
        const bool focused = !focus_required || (source.available && source.focused && source.session_id != 0);
        const auto trust_epoch = weapon_required ? weapon.control_safety_epoch : 0;
        const auto weapon_epoch = weapon_required ? weapon.source_epoch : 0;
        const auto focus_session = focus_required ? source.session_id : 0;
        const auto focus_epoch = focus_required ? source.control_safety_epoch : 0;
        const std::string_view weapon_id = weapon_required ? weapon.canonical_id : std::string_view{};
        const bool trust_changed = initialized_ && (trust_epoch_ != trust_epoch || focus_session_ != focus_session ||
            focus_epoch_ != focus_epoch);
        const bool previous_release_required = release_required_;
        if (!trusted || !focused || trust_changed) release_required_ = true;
        // 不健康期间看到的松键不作为新的许可；信任恢复后才接受真实松键。
        if (trusted && focused && !hold_active) release_required_ = false;
        const bool changed = !initialized_ || ready_ != ready || trusted_ != trusted || focused_ != focused ||
            weapon_epoch_ != weapon_epoch || weapon_id_ != weapon_id || trust_changed ||
            previous_release_required != release_required_ || team_allowed_ != team_allowed ||
            team_epoch_ != team_epoch || team_ != team || game_phase_ != phase;
        if (changed) {
            if (generation_ == std::numeric_limits<std::uint64_t>::max()) exhausted_ = true;
            else ++generation_;
        }
        initialized_ = true;
        ready_ = ready; trusted_ = trusted; focused_ = focused;
        weapon_epoch_ = weapon_epoch; trust_epoch_ = trust_epoch; focus_session_ = focus_session;
        focus_epoch_ = focus_epoch;
        weapon_id_ = weapon_id;
        team_allowed_ = team_allowed; team_epoch_ = team_epoch; team_ = team; game_phase_ = phase;
        const bool is_pistol = weapon_required && weapon.weapon_class == weapon::WeaponClass::PISTOL;
        const bool single_tap_pistol = weapon_required &&
            (weapon.canonical_id == "deagle" || weapon.canonical_id == "revolver" ||
             (weapon.weapon_class == weapon::WeaponClass::PISTOL && weapon.canonical_id.empty()));
        const bool is_fast_pistol = is_pistol && !single_tap_pistol;
        const bool headshot_sniper = false;
        const bool bolt_sniper = weapon_required &&
            (weapon.canonical_id == "awp" || weapon.canonical_id == "ssg08");
        return {ready && trusted && focused && team_allowed && !release_required_ && !exhausted_,
            changed, generation_, team, team_epoch, team_allowed, phase,
            weapon_required ? weapon.weapon_class : weapon::WeaponClass::UNKNOWN,
            single_tap_pistol, is_pistol, is_fast_pistol, headshot_sniper, bolt_sniper};
    }
private:
    bool initialized_ = false, ready_ = false, trusted_ = false, focused_ = false;
    bool release_required_ = false, exhausted_ = false;
    std::uint64_t weapon_epoch_ = 0, trust_epoch_ = 0, focus_session_ = 0, focus_epoch_ = 0, generation_ = 0;
    std::string weapon_id_;
    bool team_allowed_ = true;
    std::uint64_t team_epoch_ = 0;
    weapon::Team team_ = weapon::Team::UNKNOWN;
    weapon::GamePhase game_phase_ = weapon::GamePhase::UNKNOWN;
};

// 新按键许可不能追溯激活按未输出状态计算的旧帧；当前撤销仍立即生效。
inline bool aim_frame_dispatch_allowed(const AimFrame& frame, bool current_permission) noexcept {
    return frame.lock_active && current_permission;
}

inline bool aim_frame_dispatch_allowed(const AimFrame& frame, bool current_permission,
        const AimWeaponSessionDecision& frame_session, const AimWeaponSessionDecision& current_session) noexcept {
    return aim_frame_dispatch_allowed(frame, current_permission) && frame_session.allowed &&
        current_session.allowed && frame_session.generation == current_session.generation;
}

inline std::chrono::steady_clock::time_point aim_output_slot_deadline(
        const AimFrame& frame, std::chrono::milliseconds backend_budget) noexcept {
    return std::min(frame.control_at + backend_budget, frame.captured_at + AimFrame::kObservationHorizon);
}

struct AimOutputSlot {
    std::unique_lock<std::timed_mutex> guard;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    AimDispatchRejectionRecord rejection;
    bool reset_aim_only = false;
};

inline void reject_aim_output(AimFrame& frame, SafetyGate& gate, AimOutputSlot& slot,
        AimDispatchRejection reason, std::chrono::steady_clock::time_point now) noexcept {
    slot.rejection.sequence = frame.sequence;
    slot.rejection.reason = reason;
    slot.rejection.observation_age_ms = std::chrono::duration<double, std::milli>(now - frame.captured_at).count();
    frame.lock_active = false;
    if (reason == AimDispatchRejection::OUTPUT_FAULT) gate.emergency_stop();
    // 普通时限拒绝只约束本观察；既有硬阻断既不新增，也不清除。
    else slot.reset_aim_only = true;
}

inline void finish_aim_output_slot(Aim& aim, const AimOutputSlot& slot) noexcept {
    // 必须在本帧未发送回执结算后调用。拒绝旧帧不是图像源切换，
    // 不能重置 CameraMotionEstimator 或重建 Trigger 观察世代。
    if (slot.reset_aim_only) aim.reset();
}

// 同一准入入口供 Runtime 与无设备回归使用；锁仍覆盖计算和回执。
inline AimOutputSlot acquire_aim_output_slot(AimFrame& frame, SafetyGate& gate,
        AutoStopOutputArbiter& arbiter, std::chrono::milliseconds backend_budget) noexcept {
    AimOutputSlot slot;
    if (!aim_frame_dispatch_allowed(frame, gate.can_dispatch())) return slot;
    slot.deadline = aim_output_slot_deadline(frame, backend_budget);
    const auto started = std::chrono::steady_clock::now();
    OutputArbiterRejection reason = OutputArbiterRejection::NONE;
    slot.guard = arbiter.enter_aim_until(slot.deadline, &reason);
    const auto finished = std::chrono::steady_clock::now();
    slot.rejection.wait_ms = std::chrono::duration<double, std::milli>(finished - started).count();
    if (!slot.guard.owns_lock() || finished > slot.deadline) {
        const auto classified = reason == OutputArbiterRejection::OUTPUT_FAULT
            ? AimDispatchRejection::OUTPUT_FAULT
            : started >= slot.deadline ? AimDispatchRejection::ENTRY_DEADLINE_EXPIRED
            : slot.guard.owns_lock() ? AimDispatchRejection::ACQUIRED_DEADLINE_EXPIRED
            : AimDispatchRejection::WAIT_DEADLINE_EXPIRED;
        reject_aim_output(frame, gate, slot, classified, finished);
    }
    return slot;
}

inline bool aim_output_fresh_before_send(AimFrame& frame, SafetyGate& gate,
        AimOutputSlot& slot, std::chrono::steady_clock::time_point now) noexcept {
    if (now <= slot.deadline) return true;
    reject_aim_output(frame, gate, slot, AimDispatchRejection::COMPUTE_DEADLINE_EXPIRED, now);
    return false;
}

inline void record_aim_dispatch_rejection(AimDispatchRejectionSummary& summary,
        const AimDispatchRejectionRecord& record) noexcept {
    if (record.reason == AimDispatchRejection::NONE) return;
    const auto increment = [](std::uint64_t& value) {
        if (value != (std::numeric_limits<std::uint64_t>::max)()) ++value;
    };
    if (summary.total == 0) summary.first = record;
    increment(summary.total);
    summary.last = record;
    switch (record.reason) {
    case AimDispatchRejection::ENTRY_DEADLINE_EXPIRED: increment(summary.entry_deadline_expired); break;
    case AimDispatchRejection::WAIT_DEADLINE_EXPIRED: increment(summary.wait_deadline_expired); break;
    case AimDispatchRejection::ACQUIRED_DEADLINE_EXPIRED: increment(summary.acquired_deadline_expired); break;
    case AimDispatchRejection::COMPUTE_DEADLINE_EXPIRED: increment(summary.compute_deadline_expired); break;
    case AimDispatchRejection::OUTPUT_FAULT: increment(summary.output_fault); break;
    default: break;
    }
}

// Runtime 与离线验证共用实际组装入口。measure_background 的 false 仅供
// 无输出性能基线，不暴露为产品配置；生产调用始终使用默认值。
inline PreparedAimFrame prepare_aim_frame(
        const CapturedFrame& captured, std::vector<Detection> detections,
        RuntimeObservationClock& clock, CameraMotionEstimator& estimator,
        bool lock_active, bool measure_background = true) {
    PreparedAimFrame result;
    auto& frame = result.frame;
    result.reset_aim = clock.apply(captured.timing, frame);
    frame.roi_width = captured.width;
    frame.roi_height = captured.height;
    frame.control_center_x = static_cast<float>(
        (captured.source_width * 0.5 - captured.roi_x) /
        captured.source_pixels_per_pixel_x);
    frame.control_center_y = static_cast<float>(
        (captured.source_height * 0.5 - captured.roi_y) /
        captured.source_pixels_per_pixel_y);
    frame.source_pixels_per_roi_pixel_x =
        static_cast<float>(captured.source_pixels_per_pixel_x);
    frame.source_pixels_per_roi_pixel_y =
        static_cast<float>(captured.source_pixels_per_pixel_y);
    frame.lock_active = lock_active;
    frame.ease_first_activation = true;
    frame.detections = std::move(detections);
    if (measure_background) {
        const auto measured = estimator.observe(captured, frame, result.reset_aim);
        frame.observation_epoch = measured.observation_epoch;
        frame.background_motion_x = measured.motion;
        result.background_motion_ms = measured.elapsed_ms;
    }
    // 图像测量完成后才取控制时间，新增 CPU 成本必须进入真实帧龄。
    frame.control_at = std::chrono::steady_clock::now();
    return result;
}

inline PreparedAimFrame finalize_aim_frame_from_prepared(
        AimFrame prepared_meta, bool reset_aim,
        const CapturedFrame& captured, std::vector<Detection> detections,
        CameraMotionEstimator& estimator, bool lock_active,
        double parallel_wait_ms = 0.0) {
    PreparedAimFrame result;
    result.reset_aim = reset_aim;
    auto& frame = result.frame;
    frame = std::move(prepared_meta);
    frame.roi_width = captured.width;
    frame.roi_height = captured.height;
    frame.control_center_x = static_cast<float>(
        (captured.source_width * 0.5 - captured.roi_x) /
        captured.source_pixels_per_pixel_x);
    frame.control_center_y = static_cast<float>(
        (captured.source_height * 0.5 - captured.roi_y) /
        captured.source_pixels_per_pixel_y);
    frame.source_pixels_per_roi_pixel_x =
        static_cast<float>(captured.source_pixels_per_pixel_x);
    frame.source_pixels_per_roi_pixel_y =
        static_cast<float>(captured.source_pixels_per_pixel_y);
    frame.lock_active = lock_active;
    frame.ease_first_activation = true;
    frame.detections = std::move(detections);
    const auto measured = estimator.finalize(frame.detections);
    frame.observation_epoch = measured.observation_epoch;
    frame.background_motion_x = measured.motion;
    result.background_motion_ms = parallel_wait_ms + measured.elapsed_ms;
    frame.control_at = std::chrono::steady_clock::now();
    return result;
}

} // namespace runtime::detail

#endif
