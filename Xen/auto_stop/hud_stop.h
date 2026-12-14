#ifndef XEN_HUD_STOP_H
#define XEN_HUD_STOP_H

#include "auto_stop/auto_stop.h"
#include "movement/input_motion.h"

struct HudStopTelemetry {
    // 纵向、横向；均为软件模型归一量，不是游戏速度。
    std::array<double, 2> velocity{};
    std::array<double, 2> planned_ms{};
    bool seeded = false;
};

// 只读速度影子上下文。有效需同时满足可信输入、已知武器阈值与未跳跃；
// Shift/Ctrl 变化后由控制器自行加入过渡失效窗口，调用方不要绕过。
struct HudSpeedShadowContext {
    bool input_valid = false;
    bool weapon_valid = false;
    bool walking = false;
    bool ducking = false;
    bool jump = false;
    int max_player_speed = 0;
    int accurate_speed = 0;
};

struct HudSpeedShadowTelemetry {
    bool enabled = false;
    bool model_valid = false;
    bool mode_stable = false;
    // 只表示“当前模型速度低于武器阈值”的只读诊断；未计入输入延迟、
    // 未合并 Trigger/Aim 条件，也不是完整开火许可或真实停稳证据。
    bool would_allow = false;
    double horizontal_speed = 0.0;
    int accurate_speed = 0;
};

// HUD 运动积分 + Xen ACK/清理适配。与现有控制器互斥选择，永不提供实际停稳证据。
class HudStopController {
public:
    explicit HudStopController(const AutoStopConfig& config = {}) noexcept;
    AutoStopDecision observe(const WasdMotionIntent&, std::int64_t now_ns) noexcept;
    AutoStopDecision request(std::uint64_t request_id, std::int64_t now_ns) noexcept;
    AutoStopDecision request_manual_release(std::uint64_t request_id,
        std::uint8_t released_mask, std::int64_t now_ns) noexcept;
    AutoStopDecision cancel(std::uint64_t request_id, std::int64_t now_ns) noexcept;
    AutoStopDecision tick(std::int64_t now_ns) noexcept;
    bool resume_after_masked_hold(const WasdMotionIntent&, std::int64_t released_at_ns) noexcept;
    bool restart_after_cleanup(const WasdMotionIntent&, std::int64_t cleanup_ns) noexcept;
    AutoStopDecision acknowledge(std::uint64_t request_id, std::uint64_t command_id,
        std::uint8_t applied_mask, std::int64_t ack_ns) noexcept;
    AutoStopDecision decision() const noexcept { return decision_; }
    HudStopTelemetry telemetry() const noexcept { return telemetry_; }
    // 独立速度影子：使用同一目标 WASD mask 和物理 Shift/Ctrl，只读地计算阈值资格。
    // 它不参与旧模型、计划时长、ACK 或 fire_permitted。
    void update_speed_shadow(const HudSpeedShadowContext&, std::int64_t now_ns) noexcept;
    HudSpeedShadowTelemetry speed_shadow_telemetry() const noexcept { return shadow_telemetry_; }
    // 只读的模型免制动资格；不产生输入，也不声明游戏内真实停稳。
    bool idle_for_trigger(std::int64_t now_ns) const noexcept;
private:
    bool active() const noexcept;
    bool advance(std::int64_t now_ns) noexcept;
    void invalidate() noexcept;
    void issue(std::uint8_t mask) noexcept;
    bool valid_intent(const WasdMotionIntent&, std::int64_t now_ns) const noexcept;
    bool ordered(const WasdMotionIntent&) const noexcept;
    void remember(const WasdMotionIntent&) noexcept;
    std::uint8_t reverse_mask() const noexcept;
    AutoStopDecision decision_;
    HudStopTelemetry telemetry_;
    WasdMotionIntent input_;
    std::array<std::int64_t, 2> deadlines_{};
    std::int64_t time_ns_ = 0, after_release_ns_ = 18000000;
    std::uint64_t request_watermark_ = 0, seen_epoch_ = 0, seen_sequence_ = 0;
    std::int64_t seen_time_ns_ = 0;
    std::uint8_t applied_mask_ = 0;
    bool synchronized_ = false, output_started_ = false, initial_zero_ = false;
    bool timing_valid_ = true;
    bool shadow_enabled_ = false, shadow_have_mode_ = false;
    bool shadow_walk_ = false, shadow_duck_ = false;
    std::int64_t shadow_time_ns_ = 0, shadow_mode_hold_until_ns_ = 0;
    movement::InputMotionEstimator shadow_motion_;
    HudSpeedShadowTelemetry shadow_telemetry_;
};
#endif
