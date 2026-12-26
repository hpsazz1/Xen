#include "auto_stop/hud_stop.h"
#include "auto_stop/basic_motion_internal.h"
#include "weapon/weapon_movement.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr double kInvSqrt2 = 0.7071067811865475244;
// 预留制动停止裕度（远低于 CS2 0.34 精准移速阈值），避免 ACK 锚点+唤醒过冲导致越零反向移动；
// 残余 0.08 移速会在松键后 18ms SETTLING 窗口内随自然摩擦继续衰减归零。
constexpr double kBrakeStopMargin = 0.08;
// Shift/Ctrl 边沿后速度仍逐步收敛；在过渡窗口内速度影子不得给出放行结论。
constexpr std::int64_t kSpeedShadowModeHoldNs = 300000000;
constexpr int kStableSpeedMargin = 5;
constexpr std::int64_t kShadowStepNs =
    static_cast<std::int64_t>(movement::kInputMotionMaxStepSeconds * 1e9);
std::array<int, 2> axes(std::uint8_t mask) noexcept {
    return {int(bool(mask & 1)) - int(bool(mask & 4)),
            int(bool(mask & 8)) - int(bool(mask & 2))};
}
bool conflict(std::uint8_t mask) noexcept { return (mask & 5) == 5 || (mask & 10) == 10; }
}
HudStopController::HudStopController(const AutoStopConfig& config) noexcept
    : after_release_ns_(std::int64_t(config.shot_after_release_ms) * 1000000),
      timing_valid_(config.shot_after_release_ms >= 0 && config.shot_after_release_ms <= 200),
      shadow_enabled_(config.calibrated_speed_shadow) {
    if (config.experimental_hud_model && config.use_counterpulse_timing && shadow_enabled_ &&
        config.ak47_stable_speed > kStableSpeedMargin &&
        config.ak47_stable_speed <= weapon::accurate_speed("ak47"))
        ak47_target_speed_ = config.ak47_stable_speed - kStableSpeedMargin;
}

void HudStopController::update_speed_shadow(
        const HudSpeedShadowContext& context, std::int64_t now) noexcept {
    shadow_telemetry_ = {};
    shadow_telemetry_.enabled = shadow_enabled_;
    shadow_telemetry_.accurate_speed = context.accurate_speed;
    lateral_valid_ = false;
    if (!shadow_enabled_) return;
    const auto& weapon = context.weapon;
    const bool tracked = ak47_target_speed_ && weapon.required && weapon.valid && weapon.session_trusted &&
        weapon.stop_required && weapon.canonical_id == "ak47" && weapon.generation && weapon.trust_generation;
    const auto generation = tracked ? weapon.generation : 0;
    const auto trust = tracked ? weapon.trust_generation : 0;
    if (generation != weapon_generation_ || trust != trust_generation_) {
        // 同上限武器不能借用上一把 AK 的标定状态；失信后重新从真实中性输入同步。
        shadow_motion_.reset();
        shadow_have_mode_ = false;
        weapon_generation_ = generation;
        trust_generation_ = trust;
    }
    if (now <= 0 || now < shadow_time_ns_ || shadow_time_ns_ == 0 ||
        (shadow_epoch_ != 0 && input_.epoch == shadow_epoch_ && input_.sequence < shadow_sequence_) ||
        (shadow_epoch_ != 0 && input_.epoch < shadow_epoch_) ||
        (input_.received_at_ns > 0 && now < input_.received_at_ns)) {
        shadow_motion_.reset();
        shadow_have_mode_ = false;
        shadow_epoch_ = 0;
        shadow_sequence_ = 0;
        shadow_time_ns_ = now > 0 ? now : 0;
        return;
    }
    const double dt = double(now - shadow_time_ns_) / 1e9;
    shadow_time_ns_ = now;
    const bool base_valid = context.input_valid && context.weapon_valid && !context.jump &&
        synchronized_ && timing_valid_ && context.max_player_speed > 0 && context.accurate_speed > 0;
    if (!base_valid) {
        shadow_motion_.reset();
        shadow_have_mode_ = false;
        return;
    }
    if (!shadow_have_mode_) {
        shadow_have_mode_ = true;
        shadow_walk_ = context.walking;
        shadow_duck_ = context.ducking;
        shadow_mode_hold_until_ns_ = now + kSpeedShadowModeHoldNs;
    } else if (shadow_walk_ != context.walking || shadow_duck_ != context.ducking) {
        shadow_walk_ = context.walking;
        shadow_duck_ = context.ducking;
        shadow_mode_hold_until_ns_ = now + kSpeedShadowModeHoldNs;
    }
    const bool mode_stable = now >= shadow_mode_hold_until_ns_;
    // 与旧模型使用同一个游戏有效 WASD 目标；软件接管后不能用物理按键。
    const std::uint8_t target = output_started_ ? applied_mask_ : input_.held_mask;
    movement::InputMotionInput motion_input;
    motion_input.valid = true;
    motion_input.forward = (target & 1U) != 0;
    motion_input.back = (target & 4U) != 0;
    motion_input.left = (target & 2U) != 0;
    motion_input.right = (target & 8U) != 0;
    motion_input.walk = context.walking;
    motion_input.duck = context.ducking;
    motion_input.jump = context.jump;
    motion_input.max_player_speed_u_per_s = context.max_player_speed;
    const auto motion = shadow_motion_.update(dt, motion_input);
    shadow_telemetry_.mode_stable = mode_stable;
    shadow_telemetry_.horizontal_speed = motion.horizontal_available ? motion.horizontal_speed : 0.0;
    shadow_telemetry_.model_valid = motion.horizontal_available && mode_stable;
    shadow_telemetry_.would_allow = shadow_telemetry_.model_valid &&
        motion.horizontal_speed <= static_cast<double>(context.accurate_speed);
    shadow_sequence_ = input_.sequence;
    shadow_epoch_ = input_.epoch;
    lateral_valid_ = tracked && context.direction_current &&
        context.max_player_speed == weapon::max_player_speed("ak47") &&
        context.accurate_speed == weapon::accurate_speed("ak47") &&
        !context.walking && !context.ducking && shadow_telemetry_.model_valid &&
        motion.forward_speed == 0.0 && motion.right_speed * input_.horizontal > 0.0;
}

bool HudStopController::calibrated_lateral(std::int64_t now) const noexcept {
    // Worker 在本轮读键后和零应答处刷新；不复用跨事件或超过一个运动子步的旧值。
    return lateral_valid_ && synchronized_ && input_.history_valid && input_.input_continuous &&
        (input_.held_mask == 2 || input_.held_mask == 8) && input_.epoch == shadow_epoch_ &&
        input_.sequence == shadow_sequence_ && shadow_time_ns_ >= input_.received_at_ns &&
        now >= shadow_time_ns_ && now - shadow_time_ns_ <= kShadowStepNs && telemetry_.velocity[0] == 0.0;
}

bool HudStopController::active() const noexcept {
    return decision_.phase == AutoStopPhase::WAITING_ACK || decision_.phase == AutoStopPhase::BRAKING ||
        decision_.phase == AutoStopPhase::SETTLING;
}
bool HudStopController::idle_for_trigger(std::int64_t now) const noexcept {
    if (!timing_valid_ || !synchronized_ || active() || output_started_ || applied_mask_ != 0 ||
        decision_.phase != AutoStopPhase::IDLE || input_.held_mask != 0 || !input_.history_valid ||
        !valid_intent(input_, now) || time_ns_ <= 0 || now < time_ns_) return false;
    // 轮询不能把正式积分游标推进到尚未消费的真实边沿之后。
    // 只在副本上复用既有零输入自然衰减，不发反向、不添加固定等待。
    auto projected = *this;
    return projected.advance(now) && projected.telemetry_.velocity[0] == 0.0 &&
        projected.telemetry_.velocity[1] == 0.0;
}
bool HudStopController::defer_target_brake(std::int64_t now) const noexcept {
    if (!timing_valid_ || !synchronized_ || output_started_ || decision_.phase != AutoStopPhase::IDLE ||
        !input_.held_mask || (!input_.history_valid && !resumed_overlap_) || !valid_intent(input_, now) ||
        now < time_ns_ || calibrated_lateral(now)) return false;
    // 沿用原反向裕度。提前 request 会使模型失效，清理后按满速重建，丢掉可信短按历史。
    auto projected = *this;
    return projected.advance(now) && projected.reverse_mask() == 0;
}
void HudStopController::invalidate() noexcept {
    overlap_from_ = 0;
    resumed_overlap_ = false;
    lateral_valid_ = false;
    if (ak47_target_speed_) {
        shadow_motion_.reset();
        shadow_have_mode_ = false;
    }
    synchronized_ = false;
    decision_.phase = AutoStopPhase::INVALID;
    decision_.desired_mask = 0;
    decision_.axis_deadline_ns = {};
    decision_.completion_ready_ns = 0;
    ++decision_.command_id;
}
void HudStopController::issue(std::uint8_t mask) noexcept {
    decision_.phase = AutoStopPhase::WAITING_ACK;
    decision_.desired_mask = mask;
    decision_.axis_deadline_ns = {};
    ++decision_.command_id;
}
bool HudStopController::valid_intent(const WasdMotionIntent& intent, std::int64_t now) const noexcept {
    if (!intent.input_continuous || intent.conflicting || intent.held_mask > 15 || conflict(intent.held_mask) ||
        intent.epoch == 0 || intent.sequence == 0 || intent.received_at_ns <= 0 ||
        intent.received_at_ns > now || now <= 0) return false;
    const auto direction = axes(intent.held_mask);
    if (intent.longitudinal != direction[0] || intent.horizontal != direction[1]) return false;
    if (intent.history_valid) for (unsigned key = 0; key < 4; ++key) {
        const auto edge = intent.held_since_ns[key];
        if ((intent.held_mask & (1U << key)) ? edge <= 0 || edge > intent.received_at_ns : edge != 0) return false;
    }
    return true;
}
bool HudStopController::ordered(const WasdMotionIntent& intent) const noexcept {
    if (intent.epoch < seen_epoch_ || intent.received_at_ns < seen_time_ns_) return false;
    if (intent.epoch != seen_epoch_) return true;
    if ((intent.sequence == seen_sequence_ && input_.sequence != seen_sequence_) ||
        intent.sequence < seen_sequence_ ||
        (seen_sequence_ && intent.sequence > seen_sequence_ && intent.sequence - seen_sequence_ > 1)) return false;
    if (intent.sequence == input_.sequence && intent.epoch == input_.epoch &&
        (intent.held_mask != input_.held_mask || intent.received_at_ns != input_.received_at_ns ||
         intent.held_since_ns != input_.held_since_ns)) return false;
    return true;
}
void HudStopController::remember(const WasdMotionIntent& intent) noexcept {
    if (intent.epoch > seen_epoch_) { seen_epoch_ = intent.epoch; seen_sequence_ = intent.sequence; }
    else if (intent.epoch == seen_epoch_) seen_sequence_ = std::max(seen_sequence_, intent.sequence);
    seen_time_ns_ = std::max(seen_time_ns_, intent.received_at_ns);
}
bool HudStopController::advance(std::int64_t now) noexcept {
    if (now <= 0 || now < time_ns_) { invalidate(); return false; }
    if ((synchronized_ || overlap_from_) && time_ns_ != 0) {
        const auto target = axes(output_started_ ? applied_mask_ : input_.held_mask);
        const double dt = double(now - time_ns_) / 1e9;
        for (unsigned axis = 0; axis < 2; ++axis)
            xen::auto_stop::detail::advance_axis(telemetry_.velocity[axis], target[axis], dt);
        // 对应 Source/CS2 WalkMove 单位方向向量约束：斜向双轴同时输入时总速度幅值不超过 1.0（单轴约 1/sqrt(2)），
        // 避免斜向急停按每轴 1.0 满速多拉约 21ms。
        if (!output_started_ && target[0] != 0 && target[1] != 0) {
            const double norm = std::hypot(telemetry_.velocity[0], telemetry_.velocity[1]);
            if (norm > 1.0) {
                telemetry_.velocity[0] /= norm;
                telemetry_.velocity[1] /= norm;
            }
        }
    }
    time_ns_ = now;
    return true;
}
AutoStopDecision HudStopController::observe(const WasdMotionIntent& intent, std::int64_t now) noexcept {
    const bool epoch_changed = input_.epoch && input_.epoch != intent.epoch;
    // 冲突仍阻断准入。只沿连续横移边沿积分，模型将 A+D 视为横向零输入。
    const bool pair = intent.held_mask == 10 && intent.conflicting && intent.input_continuous &&
        !intent.history_valid && intent.horizontal == 0 && intent.longitudinal == 0 &&
        intent.held_since_ns == std::array<std::int64_t, 4>{};
    const bool lateral = intent.held_mask == 2 || intent.held_mask == 8;
    // 连续横向重叠已回到单键，此后真实全松只恢复输入历史。
    // 先积分到释放时刻，避免初始同步分支误把仍在滑行的角色当作静止。
    if (overlap_from_ && !epoch_changed && !output_started_ && !active() &&
        (input_.held_mask == 2 || input_.held_mask == 8) &&
        intent.held_mask == 0 && intent.history_valid && valid_intent(intent, now) &&
        ordered(intent) && intent.received_at_ns >= time_ns_ && advance(intent.received_at_ns)) {
        remember(intent);
        input_ = intent;
        overlap_from_ = 0;
        synchronized_ = true;
        decision_.phase = AutoStopPhase::IDLE;
        return decision_;
    }
    const bool entering = pair && (input_.held_mask == 2 || input_.held_mask == 8);
    if ((overlap_from_ || (entering && synchronized_ && decision_.phase == AutoStopPhase::IDLE)) &&
        !epoch_changed && !output_started_ && telemetry_.velocity[0] == 0.0 &&
        (pair || (lateral && (input_.held_mask == 10 || input_.held_mask == intent.held_mask) &&
            valid_intent(intent, now))) && ordered(intent) &&
        intent.received_at_ns >= time_ns_ && intent.received_at_ns <= now) {
        advance(intent.received_at_ns);
        if (entering) {
            invalidate();
            overlap_from_ = input_.held_mask;
        }
        remember(intent);
        input_ = intent;
        return decision_;
    }
    if (!valid_intent(intent, now) || !ordered(intent) || now < time_ns_) {
        remember(intent); invalidate(); return decision_;
    }
    remember(intent);
    const bool changed = intent.held_mask != input_.held_mask;
    if (changed) resumed_overlap_ = false;
    if (epoch_changed || !synchronized_) {
        const bool was_output = active() || output_started_;
        invalidate();
        input_ = intent;
        // 首次持键不具备历史，必须真实全松；清理后持续持键走显式重建接口。
        if (!was_output && intent.held_mask == 0 && intent.history_valid) {
            telemetry_ = {}; synchronized_ = true; applied_mask_ = 0;
            time_ns_ = intent.received_at_ns;
            decision_.phase = AutoStopPhase::IDLE;
        }
        return decision_;
    }
    if (intent.sequence == input_.sequence) return decision_;
    if (active() && changed) {
        // 接管后物理变化只取消计划，不能驱动被屏蔽的模型。
        if (intent.received_at_ns >= time_ns_) advance(intent.received_at_ns);
        input_ = intent;
        decision_.phase = AutoStopPhase::CANCELLED;
        decision_.desired_mask = 0; decision_.axis_deadline_ns = {};
        decision_.completion_ready_ns = 0; ++decision_.command_id;
        return decision_;
    }
    if (intent.received_at_ns < time_ns_ && !changed) { input_ = intent; return decision_; }
    if (!advance(intent.received_at_ns)) return decision_;
    input_ = intent;
    return decision_;
}
std::uint8_t HudStopController::reverse_mask() const noexcept {
    std::uint8_t mask = 0;
    if (telemetry_.velocity[0] > kBrakeStopMargin) mask |= 4;
    else if (telemetry_.velocity[0] < -kBrakeStopMargin) mask |= 1;
    if (telemetry_.velocity[1] > kBrakeStopMargin) mask |= 2;
    else if (telemetry_.velocity[1] < -kBrakeStopMargin) mask |= 8;
    return mask;
}
AutoStopDecision HudStopController::request(std::uint64_t id, std::int64_t now) noexcept {
    if (id == 0 || id <= request_watermark_ || active() || output_started_ ||
        decision_.phase == AutoStopPhase::CANCELLED) return decision_;
    request_watermark_ = id;
    if (overlap_from_ && now >= time_ns_) return decision_;
    if (!timing_valid_ || !synchronized_ || !advance(now)) { invalidate(); return decision_; }
    decision_.request_id = id; decision_.completion_ready_ns = 0;
    telemetry_.planned_ms = {}; deadlines_ = {};
    telemetry_.ak47_threshold_used = false;
    telemetry_.ak47_target_speed = calibrated_lateral(now) ? ak47_target_speed_ : 0;
    if (reverse_mask() == 0 && !telemetry_.ak47_target_speed) { invalidate(); return decision_; }
    initial_zero_ = true;
    issue(0);
    return decision_;
}
AutoStopDecision HudStopController::request_manual_release(
        std::uint64_t id, std::uint8_t released, std::int64_t now) noexcept {
    if (released == 0 || released > 15 || conflict(released) || input_.held_mask != 0 ||
        !input_.history_valid || !input_.input_continuous) return decision_;
    return request(id, now);
}
AutoStopDecision HudStopController::tick(std::int64_t now) noexcept {
    // IDLE 由事件时间积分；轮询不能先于尚在队列中的真实边沿推进模型。
    if (!active()) { if (now <= 0 || now < time_ns_) invalidate(); return decision_; }
    if (!advance(now)) return decision_;
    if (decision_.phase == AutoStopPhase::SETTLING) {
        if (now >= decision_.completion_ready_ns) decision_.phase = AutoStopPhase::COMPLETE_ESTIMATED;
        return decision_;
    }
    if (decision_.phase != AutoStopPhase::BRAKING) return decision_;
    auto mask = applied_mask_;
    if (deadlines_[0] && now >= deadlines_[0]) mask = std::uint8_t(mask & ~5U);
    if (deadlines_[1] && now >= deadlines_[1]) mask = std::uint8_t(mask & ~10U);
    // 不延长原期限。已失效的请求不能在同一脉冲内重新获得提前结束资格。
    if (telemetry_.ak47_target_speed && !calibrated_lateral(now)) telemetry_.ak47_target_speed = 0;
    if (telemetry_.ak47_target_speed && mask == applied_mask_ && mask == (input_.held_mask == 2 ? 8 : 2) &&
        shadow_telemetry_.horizontal_speed <= telemetry_.ak47_target_speed) {
        mask = 0;
        telemetry_.ak47_threshold_used = true;
    }
    if (mask != applied_mask_) issue(mask);
    return decision_;
}
AutoStopDecision HudStopController::acknowledge(std::uint64_t id, std::uint64_t command,
        std::uint8_t mask, std::int64_t now) noexcept {
    if (decision_.phase != AutoStopPhase::WAITING_ACK || id != decision_.request_id ||
        command != decision_.command_id || mask != decision_.desired_mask) return decision_;
    if (!advance(now)) return decision_;
    const auto previous_mask = applied_mask_;
    output_started_ = true; applied_mask_ = mask;
    if (initial_zero_) {
        initial_zero_ = false;
        if (!calibrated_lateral(now)) telemetry_.ak47_target_speed = 0;
        if (!telemetry_.ak47_target_speed ||
            shadow_telemetry_.horizontal_speed > telemetry_.ak47_target_speed) {
            const auto reverse = reverse_mask();
            if (reverse != 0) { issue(reverse); return decision_; }
            // 零报告应答期间速度已自然衰减入原制动裕度 [-0.08, 0.08]：
            // 不再补发无效反向脉冲，也不触发 INVALID 拆屏蔽重建满速；
            // 复用最终零应答的 after_release_ns_ 等待（不置 ak47_threshold_used）。
        } else {
            // 复用最终零应答的等待和溢出检查，避免再发一次相同的零报告。
            telemetry_.ak47_threshold_used = true;
        }
    }
    if (mask == 0) {
        if (now > std::numeric_limits<std::int64_t>::max() - after_release_ns_) { invalidate(); return decision_; }
        decision_.phase = AutoStopPhase::SETTLING;
        decision_.completion_ready_ns = now + after_release_ns_;
        decision_.axis_deadline_ns = {};
        return tick(now);
    }
    const auto target = axes(mask);
    for (unsigned axis = 0; axis < 2; ++axis) {
        if (target[axis] == 0) { deadlines_[axis] = 0; continue; }
        const auto axis_bits = axis == 0 ? 5U : 10U;
        if ((previous_mask & axis_bits) == (mask & axis_bits) && deadlines_[axis]) continue;
        const auto speed = std::abs(telemetry_.velocity[axis]);
        const double excess = std::max(0.0, speed - kBrakeStopMargin);
        const double seconds = (target[axis] * telemetry_.velocity[axis] < 0 && excess > 0.0) ? excess / 14.0 : 0.0;
        const auto duration = std::int64_t(std::ceil(seconds * 1e9));
        telemetry_.planned_ms[axis] = seconds * 1000.0;
        if (now > std::numeric_limits<std::int64_t>::max() - duration) { invalidate(); return decision_; }
        deadlines_[axis] = now + duration;
    }
    decision_.phase = AutoStopPhase::BRAKING;
    decision_.axis_deadline_ns = deadlines_;
    return tick(now);
}
AutoStopDecision HudStopController::cancel(std::uint64_t id, std::int64_t now) noexcept {
    if (id == 0 || id != decision_.request_id) return decision_;
    if (!advance(now)) return decision_;
    decision_.phase = AutoStopPhase::CANCELLED; decision_.desired_mask = 0;
    decision_.axis_deadline_ns = {}; decision_.completion_ready_ns = 0;
    ++decision_.command_id;
    return decision_;
}
bool HudStopController::restart_after_cleanup(const WasdMotionIntent& intent, std::int64_t cleanup,
        std::int64_t masked_zero_ack) noexcept {
    // 接管期间由 worker 逐事件检查连续性；此处允许其已核验快照跨多步序号。
    if (!timing_valid_ || !valid_intent(intent, cleanup) || cleanup < time_ns_ ||
        intent.epoch < seen_epoch_ || intent.received_at_ns < seen_time_ns_ ||
        (input_.epoch && intent.epoch != input_.epoch) ||
        (intent.epoch == seen_epoch_ && intent.sequence < seen_sequence_) ||
        (intent.epoch == input_.epoch && intent.sequence == input_.sequence &&
         (intent.held_mask != input_.held_mask || intent.received_at_ns != input_.received_at_ns ||
          intent.held_since_ns != input_.held_since_ns))) return false;
    const bool reversed = overlap_from_ && intent.held_mask == (overlap_from_ ^ 10) &&
        (input_.held_mask == 10 || input_.held_mask == intent.held_mask) &&
        masked_zero_ack >= time_ns_ && masked_zero_ack <= cleanup;
    if (reversed) {
        // 仅屏蔽请求没有常规反向计划。零应答到归还之间按零输入衰减，不回填物理键。
        if (!advance(masked_zero_ack)) return false;
        output_started_ = true;
        applied_mask_ = 0;
    }
    const bool trusted = synchronized_ || reversed;
    if (!advance(cleanup)) return false;
    overlap_from_ = 0;
    resumed_overlap_ = reversed;
    if (!trusted) {
        const auto direction = axes(intent.held_mask);
        // 明确的实验适配：历史已失信但清理ACK及当前方向连续时按上界重建（斜向同样遵循单位圆 1/sqrt(2)）。
        // 这是保守估计，不是旧完成的继承，也不是实际停稳证据。
        const double scale = (direction[0] != 0 && direction[1] != 0) ? kInvSqrt2 : 1.0;
        telemetry_.velocity = {double(direction[0]) * scale, double(direction[1]) * scale};
        telemetry_.seeded = intent.held_mask != 0;
    }
    remember(intent); input_ = intent;
    synchronized_ = true; output_started_ = false; applied_mask_ = 0; initial_zero_ = false;
    const auto command = decision_.command_id;
    decision_ = {}; decision_.command_id = command;
    deadlines_ = {}; telemetry_.planned_ms = {};
    telemetry_.ak47_target_speed = 0;
    telemetry_.ak47_threshold_used = false;
    lateral_valid_ = false;
    // 清理/回收窗口内游戏输入已被屏蔽或归零；丢弃旧积分并要求重新从中性输入同步，避免把新方向回填到整个窗口。
    if (ak47_target_speed_) {
        shadow_motion_.reset();
        shadow_have_mode_ = false;
        shadow_time_ns_ = 0;
    }
    return true;
}
bool HudStopController::resume_after_masked_hold(const WasdMotionIntent& intent, std::int64_t released) noexcept {
    if (decision_.phase != AutoStopPhase::COMPLETE_ESTIMATED || !synchronized_ ||
        !output_started_ || applied_mask_ != 0 || decision_.desired_mask != 0) return false;
    return restart_after_cleanup(intent, released);
}
