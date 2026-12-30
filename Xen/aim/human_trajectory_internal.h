#ifndef XEN_AIM_HUMAN_TRAJECTORY_INTERNAL_H
#define XEN_AIM_HUMAN_TRAJECTORY_INTERNAL_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace aim::detail {

// 基于辅机 85MB (27,408 条) 真手轨迹实测统计的默认 Schema 3 运动学兜底参数。
struct HumanTrajectoryProfile {
    bool loaded = false;
    float fitts_a_ms = 85.0f;
    float fitts_b_ms = 42.0f;
    float fitts_w0_counts = 18.0f;
    std::array<float, 10> velocity_envelope = {
        0.2753f, 0.3833f, 0.4404f, 0.4616f, 0.4617f,
        0.4480f, 0.4289f, 0.4036f, 0.3642f, 0.3053f
    };
    float arc_p25 = 0.0322f;
    float arc_p50 = 0.0611f;
    float arc_p75 = 0.1146f;
    float arc_positive_ratio = 0.537f;
    float ou_sigma = 0.22f;
    float ou_tau_ms = 32.0f;
};

inline HumanTrajectoryProfile parse_human_trajectory_profile(const nlohmann::json& doc) noexcept {
    HumanTrajectoryProfile out;
    try {
        if (!doc.is_object()) return out;
        const auto read_f = [](const nlohmann::json& obj, const char* key, float lo, float hi, float& dst) {
            if (obj.contains(key) && obj[key].is_number()) {
                const float v = obj[key].get<float>();
                if (std::isfinite(v)) dst = std::clamp(v, lo, hi);
            }
        };
        const auto read_env = [&](const nlohmann::json& arr) {
            if (!arr.is_array() || arr.size() != 10) return false;
            std::array<float, 10> tmp{};
            float peak = 0.0f;
            for (std::size_t i = 0; i < 10; ++i) {
                if (!arr[i].is_number()) return false;
                const float v = arr[i].get<float>();
                if (!std::isfinite(v) || v <= 1e-4f || v > 100.0f) return false;
                tmp[i] = v;
                peak = std::max(peak, v);
            }
            if (peak <= 1e-4f) return false;
            for (float& v : tmp) v /= peak;
            out.velocity_envelope = tmp;
            return true;
        };

        if (doc.contains("kinematics") && doc["kinematics"].is_object()) {
            const auto& kin = doc["kinematics"];
            if (kin.contains("fitts") && kin["fitts"].is_object()) {
                const auto& fitts = kin["fitts"];
                read_f(fitts, "a_ms", 40.0f, 130.0f, out.fitts_a_ms);
                read_f(fitts, "b_ms", 15.0f, 75.0f, out.fitts_b_ms);
                read_f(fitts, "w0_counts", 4.0f, 40.0f, out.fitts_w0_counts);
            }
            if (kin.contains("velocity_envelope_10bins")) {
                (void)read_env(kin["velocity_envelope_10bins"]);
            }
            if (kin.contains("arc_curvature") && kin["arc_curvature"].is_object()) {
                const auto& arc = kin["arc_curvature"];
                read_f(arc, "p25", 0.005f, 0.12f, out.arc_p25);
                read_f(arc, "p50", 0.015f, 0.15f, out.arc_p50);
                read_f(arc, "p75", out.arc_p50, 0.20f, out.arc_p75);
                read_f(arc, "positive_sign_ratio", 0.1f, 0.9f, out.arc_positive_ratio);
            }
            if (kin.contains("ou_micro_jitter") && kin["ou_micro_jitter"].is_object()) {
                const auto& ou = kin["ou_micro_jitter"];
                read_f(ou, "sigma_counts_per_step", 0.05f, 0.45f, out.ou_sigma);
                read_f(ou, "tau_ms", 10.0f, 100.0f, out.ou_tau_ms);
            }
            out.loaded = true;
            return out;
        }
        if (doc.contains("metrics") && doc["metrics"].is_object()) {
            const auto& m = doc["metrics"];
            if (m.contains("normalized_velocity_envelope_10bins")) {
                out.loaded = read_env(m["normalized_velocity_envelope_10bins"]);
            }
        }
    } catch (...) {
    }
    return out;
}

inline HumanTrajectoryProfile load_human_trajectory_profile(
        const std::filesystem::path& profile_path = std::filesystem::path("cache/human-motion/profile.json")) noexcept {
    try {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(profile_path, ec) || ec) {
            return {};
        }
        std::ifstream in(profile_path, std::ios::binary);
        if (!in.is_open()) return {};
        const auto doc = nlohmann::json::parse(in, nullptr, false);
        if (doc.is_discarded()) return {};
        return parse_human_trajectory_profile(doc);
    } catch (...) {
        return {};
    }
}

inline float sample_bell_envelope(float u, const std::array<float, 10>& env) noexcept {
    const float clamped = std::clamp(u, 0.0f, 1.0f);
    float prof_norm = 0.0f;
    float peak = 0.0f;
    for (float v : env) peak = std::max(peak, v);
    if (peak > 1e-6f) {
        const float pos = clamped * 9.0f;
        const std::size_t idx0 = static_cast<std::size_t>(pos);
        const std::size_t idx1 = std::min<std::size_t>(9, idx0 + 1);
        const float frac = pos - static_cast<float>(idx0);
        const float val = env[idx0] + (env[idx1] - env[idx0]) * frac;
        prof_norm = std::clamp(val / peak, 0.0f, 1.0f);
    }
    // 单次真手非对称 Minimum-Jerk 钟形起落曲线：峰值位于 u = 1.45/3.80 ≈ 0.382，
    // 与实测 decel_ratio_p50 ≈ 0.539 吻合，消除跨相位均值造成的梯形平顶。
    constexpr float kAlpha = 1.45f;
    constexpr float kBeta = 2.35f;
    constexpr float kPeakU = kAlpha / (kAlpha + kBeta);
    const float peak_b = std::pow(kPeakU, kAlpha) * std::pow(1.0f - kPeakU, kBeta);
    const float mj = (clamped > 0.0f && clamped < 1.0f && peak_b > 1e-6f)
        ? std::clamp(std::pow(clamped, kAlpha) * std::pow(1.0f - clamped, kBeta) / peak_b, 0.0f, 1.0f)
        : 0.0f;
    const float prof_cube = prof_norm * prof_norm * prof_norm;
    return std::clamp(0.16f + 0.84f * (0.80f * mj + 0.20f * prof_cube), 0.16f, 1.0f);
}

inline float compute_fitts_duration_ms(
        float distance_counts,
        const HumanTrajectoryProfile& profile,
        float tempo_scale) noexcept {
    const float safe_d = std::max(0.0f, distance_counts);
    const float safe_w0 = std::max(1.0f, profile.fitts_w0_counts);
    const float base_ms = profile.fitts_a_ms +
        profile.fitts_b_ms * std::log2(1.0f + safe_d / safe_w0);
    const float scaled = base_ms * std::clamp(tempo_scale, 0.5f, 2.0f);
    return std::clamp(scaled, 70.0f, 380.0f);
}

// 归一化非对称手腕圆弧形状 g(u) = (27/4) * u * (1 - u)^2:
// 在 u = 1/3 处峰值恰好为 1.0，u = 0 与 u = 1 处严格归零（终点精确命中不偏靶）。
inline float arc_bump_shape(float u) noexcept {
    const float c = std::clamp(u, 0.0f, 1.0f);
    return 6.75f * c * (1.0f - c) * (1.0f - c);
}

// 非重复可变相位手腕微弧核：支持每次拉枪随机化峰值位置 peak_u 与提前直线入靶截止 end_u，
// 避免固定模板引发的周期性重复绕圈感，同时保证起点 u=0 与 u>=end_u 严格归零。
inline float variable_arc_bump_shape(float u, float peak_u, float end_u) noexcept {
    const float safe_end = std::clamp(end_u, 0.55f, 1.0f);
    if (u <= 0.0f || u >= safe_end) return 0.0f;
    const float v = u / safe_end;
    const float p = std::clamp(peak_u / safe_end, 0.22f, 0.50f);
    const float k = (2.0f * p) / std::max(0.10f, 1.0f - p);
    const float peak_norm = std::pow(p, k) * (1.0f - p) * (1.0f - p);
    if (peak_norm <= 1e-6f) return arc_bump_shape(v);
    return std::clamp((std::pow(v, k) * (1.0f - v) * (1.0f - v)) / peak_norm, 0.0f, 1.0f);
}

struct HumanStepGuidance {
    float arc_offset_roi_x = 0.0f;
    float arc_offset_roi_y = 0.0f;
    float arc_vel_x_counts = 0.0f;
    float arc_vel_y_counts = 0.0f;
    float envelope_cap_counts = 0.0f; // 0 表示不额外覆盖原生上限
    float ou_jitter_x_counts = 0.0f;
    float ou_jitter_y_counts = 0.0f;
    float progress_u = 1.0f;
    bool flick_active = false;
    bool just_triggered = false;
};

class HumanTrajectoryGenerator final {
public:
    explicit HumanTrajectoryGenerator(
            HumanTrajectoryProfile profile = {},
            std::uint64_t seed = 0x517cc1b727220a95ULL) noexcept
        : profile_(profile), prng_state_(seed ? seed : 0x517cc1b727220a95ULL) {}

    void set_profile(const HumanTrajectoryProfile& profile) noexcept { profile_ = profile; }
    const HumanTrajectoryProfile& profile() const noexcept { return profile_; }
    void seed(std::uint64_t s) noexcept { prng_state_ = s ? s : 0x517cc1b727220a95ULL; }

    void reset() noexcept {
        flick_active_ = false;
        last_track_id_ = 0;
        last_control_at_ = {};
        flick_started_at_ = {};
        flick_duration_ms_ = 160.0f;
        start_distance_counts_ = 0.0f;
        start_phys_counts_ = 0.0f;
        start_distance_px_ = 0.0f;
        dir_x_ = 1.0f;
        dir_y_ = 0.0f;
        arc_kappa_signed_ = 0.0f;
        arc_peak_u_ = 0.30f;
        arc_end_u_ = 0.80f;
        last_arc_counts_ = 0.0f;
        last_anchor_x_ = 0.0f;
        last_anchor_y_ = 0.0f;
        has_last_anchor_ = false;
        ou_x_ = 0.0f;
        ou_y_ = 0.0f;
    }

    void on_no_target() noexcept {
        flick_active_ = false;
        has_last_anchor_ = false;
        last_track_id_ = 0;
        last_arc_counts_ = 0.0f;
        ou_x_ = 0.0f;
        ou_y_ = 0.0f;
    }

    HumanStepGuidance advance(
            std::uint64_t track_id,
            float target_roi_x,
            float target_roi_y,
            float center_roi_x,
            float center_roi_y,
            float source_per_roi_x,
            float source_per_roi_y,
            float counts_per_px_x,
            float counts_per_px_y,
            float deadzone_px,
            float max_counts_per_frame,
            float tempo_scale,
            float arc_strength,
            float micro_jitter_scale,
            bool activation_edge,
            bool recoil_y_owned,
            bool force_reaim,
            float max_reaim_duration_ms,
            std::chrono::steady_clock::time_point now,
            float plant_px_per_count = 0.5215f) noexcept {
        HumanStepGuidance out{};
        const float err_px_x = (target_roi_x - center_roi_x) * source_per_roi_x;
        const float err_px_y = recoil_y_owned ? 0.0f : (target_roi_y - center_roi_y) * source_per_roi_y;
        const float dist_px = std::hypot(err_px_x, err_px_y);
        const float err_cnt_x = err_px_x * counts_per_px_x;
        const float err_cnt_y = err_px_y * counts_per_px_y;
        const float dist_cnt = std::hypot(err_cnt_x, err_cnt_y);
        const float safe_plant = std::clamp(plant_px_per_count, 0.25f, 2.0f);
        const float phys_dist_cnt = std::max(dist_cnt, dist_px / safe_plant);

        const float dt_ms = (last_control_at_ != std::chrono::steady_clock::time_point{} && now > last_control_at_)
            ? static_cast<float>(std::chrono::duration<double, std::milli>(now - last_control_at_).count())
            : 4.167f;
        const bool gap_reacquire = (last_control_at_ != std::chrono::steady_clock::time_point{}) && (dt_ms > 60.0f);
        const bool empty_to_target = !has_last_anchor_;
        const bool target_switched = (last_track_id_ != 0 && track_id != last_track_id_);
        const float anchor_jump_px = has_last_anchor_
            ? std::hypot((target_roi_x - last_anchor_x_) * source_per_roi_x,
                         (target_roi_y - last_anchor_y_) * source_per_roi_y)
            : 0.0f;
        const bool anchor_jumped = has_last_anchor_ && (anchor_jump_px > 32.0f);

        const bool any_trigger = activation_edge || empty_to_target || target_switched ||
            gap_reacquire || anchor_jumped || force_reaim;
        const float min_trigger_cnt = force_reaim ? 2.0f : 4.0f;

        if (any_trigger && dist_cnt >= min_trigger_cnt && !recoil_y_owned) {
            flick_active_ = true;
            flick_started_at_ = now;
            start_distance_counts_ = dist_cnt;
            start_phys_counts_ = phys_dist_cnt;
            start_distance_px_ = dist_px;
            dir_x_ = dist_px > 1e-4f ? err_px_x / dist_px : 1.0f;
            dir_y_ = dist_px > 1e-4f ? err_px_y / dist_px : 0.0f;
            flick_duration_ms_ = compute_fitts_duration_ms(phys_dist_cnt, profile_, tempo_scale);
            if (max_reaim_duration_ms > 0.0f) {
                flick_duration_ms_ = std::clamp(flick_duration_ms_, 65.0f, max_reaim_duration_ms);
            }
            // 在中短及远距拉枪（>=12px 且非短距重瞄）时施加完整人手自然微弧；随机化幅度、峰值相位与提前入靶点，保留真手曲线同时终点精确归零。
            if (dist_px >= 12.0f && !force_reaim && arc_strength > 1e-4f) {
                const float u_arc = uniform01();
                const float variety_scale = 1.45f + 0.65f * uniform01();
                const float kappa_mag = (profile_.arc_p25 + (profile_.arc_p75 - profile_.arc_p25) * u_arc) * variety_scale;
                const float sign = (uniform01() <= profile_.arc_positive_ratio) ? 1.0f : -1.0f;
                arc_kappa_signed_ = sign * kappa_mag;
                arc_peak_u_ = 0.28f + 0.16f * uniform01();
                arc_end_u_ = 0.82f + 0.12f * uniform01();
            } else {
                arc_kappa_signed_ = 0.0f;
                arc_peak_u_ = 0.30f;
                arc_end_u_ = 0.80f;
            }
            last_arc_counts_ = 0.0f;
            out.just_triggered = true;
        } else if (recoil_y_owned) {
            flick_active_ = false;
            last_arc_counts_ = 0.0f;
        }

        last_track_id_ = track_id;
        last_control_at_ = now;
        last_anchor_x_ = target_roi_x;
        last_anchor_y_ = target_roi_y;
        has_last_anchor_ = true;

        if (flick_active_) {
            const float elapsed_ms = now > flick_started_at_
                ? static_cast<float>(std::chrono::duration<double, std::milli>(now - flick_started_at_).count())
                : 0.0f;
            const float u = std::clamp(elapsed_ms / std::max(1.0f, flick_duration_ms_), 0.0f, 1.0f);
            out.progress_u = u;
            if ((u >= 1.0f && dist_px < 4.5f) || dist_px <= deadzone_px * 1.5f || elapsed_ms > flick_duration_ms_ * 1.25f) {
                flick_active_ = false;
                last_arc_counts_ = 0.0f;
            } else {
                out.flick_active = true;
                const float perp_x = -dir_y_;
                const float perp_y = dir_x_;
                const float bump = variable_arc_bump_shape(u, arc_peak_u_, arc_end_u_);
                const float raw_arc_px = arc_kappa_signed_ *
                    std::clamp(arc_strength, 0.0f, 2.0f) *
                    start_distance_px_ * bump;
                const float max_arc_px = std::min(34.0f, 0.20f * start_distance_px_);
                const float arc_px = std::clamp(raw_arc_px, -max_arc_px, max_arc_px);
                out.arc_offset_roi_x = (perp_x * arc_px) / std::max(0.01f, source_per_roi_x);
                out.arc_offset_roi_y = recoil_y_owned ? 0.0f
                    : (perp_y * arc_px) / std::max(0.01f, source_per_roi_y);

                // 守恒微分手腕圆弧速度前馈：直接输出 A(u_now) - A(u_prev) 法向计数步进（在 u=0 与 u>=end_u 积分严格守恒归零），
                // 避免横向拉枪时法向微弧被死区或植物未见库存吃成 0 直线。
                const float start_phys_arc_counts = std::max(start_phys_counts_, start_distance_px_ / safe_plant);
                const float max_arc_counts = std::min(48.0f, 0.22f * start_phys_arc_counts);
                const float cur_arc_counts = std::clamp(
                    arc_kappa_signed_ * std::clamp(arc_strength, 0.0f, 2.0f) * start_phys_arc_counts * bump,
                    -max_arc_counts, max_arc_counts);
                const float raw_delta_arc = cur_arc_counts - last_arc_counts_;
                last_arc_counts_ = cur_arc_counts;
                const float near_fade = std::clamp((dist_px - deadzone_px * 1.5f) / 10.0f, 0.0f, 1.0f);
                const float delta_arc = std::clamp(raw_delta_arc * near_fade, -4.5f, 4.5f);
                out.arc_vel_x_counts = perp_x * delta_arc;
                out.arc_vel_y_counts = recoil_y_owned ? 0.0f : (perp_y * delta_arc);

                // 按物理位移计数对应的 Fitts 期望帧数与非对称 Minimum-Jerk 钟形包络调制全行程加减速节奏：
                // 钟形均值约 0.636，故峰值系数 1.48 (1.48 * 0.636 ≈ 0.94) 使拉枪完整走完起升 -> 峰值 -> 尾段减速。
                const float phys_counts = std::max(start_phys_counts_, phys_dist_cnt);
                const float expected_frames = std::max(12.0f, flick_duration_ms_ / 4.167f);
                const float fitts_peak = 1.48f * phys_counts / expected_frames;
                const float tier_cap = start_distance_px_ < 25.0f ? (0.62f * max_counts_per_frame) :
                    start_distance_px_ < 65.0f ? (0.85f * max_counts_per_frame) : (1.00f * max_counts_per_frame);
                const float base_peak = std::min(fitts_peak, tier_cap);
                const float env = sample_bell_envelope(u, profile_.velocity_envelope);
                const float scaled_cap = base_peak * env;
                const float min_cap = (u >= 0.85f && dist_px > 24.0f)
                    ? std::min(max_counts_per_frame, 3.5f)
                    : 1.05f;
                out.envelope_cap_counts = std::clamp(scaled_cap, min_cap, max_counts_per_frame);
            }
        }

        // OU 连续有色生理微波动：仅在拉枪冲刺途中（flick_active 且显著偏离死区）生效，
        // 稳态跟枪与框内瞄准严格归零，彻底消除框内无休止绕圈游走。
        const float safe_dt_ms = std::clamp(dt_ms, 0.5f, 50.0f);
        const float tau = std::max(5.0f, profile_.ou_tau_ms);
        const float alpha = std::exp(-safe_dt_ms / tau);
        const float sigma_step = profile_.ou_sigma *
            std::sqrt(std::max(0.0f, 1.0f - alpha * alpha)) *
            std::clamp(micro_jitter_scale, 0.0f, 2.0f);
        const auto [z1, z2] = normal_pair();
        ou_x_ = std::clamp(ou_x_ * alpha + z1 * sigma_step, -0.35f, 0.35f);
        ou_y_ = std::clamp(ou_y_ * alpha + z2 * sigma_step, -0.35f, 0.35f);

        if (!out.flick_active || dist_px <= std::max(deadzone_pixels_floor(deadzone_px), 4.0f)) {
            out.ou_jitter_x_counts = 0.0f;
            out.ou_jitter_y_counts = 0.0f;
        } else {
            const float fade = std::clamp((dist_px - 4.0f) / 16.0f, 0.0f, 1.0f);
            out.ou_jitter_x_counts = ou_x_ * fade;
            out.ou_jitter_y_counts = recoil_y_owned ? 0.0f : (ou_y_ * fade);
        }
        return out;
    }

    bool flick_active() const noexcept { return flick_active_; }

private:
    static float deadzone_pixels_floor(float dz) noexcept {
        return std::isfinite(dz) && dz > 0.0f ? dz : 0.0f;
    }

    std::uint64_t next_u64() noexcept {
        std::uint64_t z = (prng_state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    float uniform01() noexcept {
        return static_cast<float>((next_u64() >> 11) * (1.0 / 9007199254740992.0));
    }

    std::pair<float, float> normal_pair() noexcept {
        const float u1 = std::max(1e-6f, uniform01());
        const float u2 = uniform01();
        const float r = std::sqrt(-2.0f * std::log(u1));
        constexpr float kTwoPi = 6.283185307179586f;
        return {r * std::cos(kTwoPi * u2), r * std::sin(kTwoPi * u2)};
    }

    HumanTrajectoryProfile profile_{};
    std::uint64_t prng_state_ = 0x517cc1b727220a95ULL;
    bool flick_active_ = false;
    std::uint64_t last_track_id_ = 0;
    std::chrono::steady_clock::time_point last_control_at_{};
    std::chrono::steady_clock::time_point flick_started_at_{};
    float flick_duration_ms_ = 160.0f;
    float start_distance_counts_ = 0.0f;
    float start_phys_counts_ = 0.0f;
    float start_distance_px_ = 0.0f;
    float dir_x_ = 1.0f;
    float dir_y_ = 0.0f;
    float arc_kappa_signed_ = 0.0f;
    float arc_peak_u_ = 0.30f;
    float arc_end_u_ = 0.80f;
    float last_arc_counts_ = 0.0f;
    float last_anchor_x_ = 0.0f;
    float last_anchor_y_ = 0.0f;
    bool has_last_anchor_ = false;
    float ou_x_ = 0.0f;
    float ou_y_ = 0.0f;
};

} // namespace aim::detail

#endif // XEN_AIM_HUMAN_TRAJECTORY_INTERNAL_H
