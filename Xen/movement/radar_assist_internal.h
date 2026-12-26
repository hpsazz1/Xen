#ifndef XEN_MOVEMENT_RADAR_ASSIST_INTERNAL_H
#define XEN_MOVEMENT_RADAR_ASSIST_INTERNAL_H

#include "movement/radar_assist.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace movement::radar_assist::detail {

using Clock = std::chrono::steady_clock;

double wrap_signed_deg(double deg) noexcept;
bool ack(const KeyboardReceipt& r) noexcept;
bool sleep_while_active(int total_ms, const std::function<bool()>& active);
bool live_player(const weapon::WeaponSnapshot& snap, Clock::time_point now) noexcept;
bool any_held(const InputSnapshot& snap, const std::vector<int>& keys) noexcept;
std::uint8_t wasd_mask_from_rel_deg(double rel_deg, std::uint8_t prev_mask) noexcept;
bool smooth_horizontal_move(IMouseController& device,
                            int total_counts,
                            const CycleConfig& cfg,
                            const std::function<bool()>& active);

struct AssistCycleContext {
    IMouseController& device;
    const radar::MovementAnchor& anchor;
    const movement::timeline::Plan& plan;
    const movement::Config& move_config;
    const CycleConfig& cfg;
    const CycleCallbacks& cb;
    double deg_per_count = 0.0;
    CycleResult result;
    bool keyboard_debt = false;

    void notify(State st, const std::string& msg, double dist, double dyaw) const;
    std::string resolve_cancel_message(const char* fallback) const;
    bool cleanup_keys() noexcept;
    std::optional<radar::Position> wait_valid_position(
        std::uint64_t min_seq, int timeout_ms, bool& canceled_out) const;
    bool run_yaw_align(double target_tol_deg, int max_steps, bool& ok_out);
};

bool run_flying_assist_cycle(AssistCycleContext& ctx);
bool run_corner_snap_assist_cycle(AssistCycleContext& ctx);
void run_stationary_assist_cycle(AssistCycleContext& ctx);

} // namespace movement::radar_assist::detail

#endif // XEN_MOVEMENT_RADAR_ASSIST_INTERNAL_H
