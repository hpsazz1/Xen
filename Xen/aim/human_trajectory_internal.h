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

// 单侧 $C^1$ 光滑手腕微弧包络（起点 s=0、峰值 s=peak_s 与截止点 s=end_s 导数均为 0）：
// 彻底消除 u=0 处非零初斜率导致的起手斜蹿与拐点，升弧段采用三次 Hermite w^2*(3-2w)。
inline float smooth_unilateral_c_arc_shape(float s, float peak_s, float end_s) noexcept {
    const float safe_end = std::clamp(end_s, 0.65f, 0.98f);
    const float safe_peak = std::clamp(peak_s, 0.28f, safe_end - 0.18f);
    if (s <= 0.0f || s >= safe_end) return 0.0f;
    if (s <= safe_peak) {
        const float w = std::clamp(s / safe_peak, 0.0f, 1.0f);
        return w * w * (3.0f - 2.0f * w);
    }
    const float w = std::clamp((s - safe_peak) / std::max(0.05f, safe_end - safe_peak), 0.0f, 1.0f);
    return 1.0f - w * w * (3.0f - 2.0f * w);
}

struct HumanStepGuidance {
    float arc_offset_roi_x = 0.0f;
    float arc_offset_roi_y = 0.0f;
    float arc_vel_x_counts = 0.0f;
    float arc_vel_y_counts = 0.0f;
    float chord_dir_x = 1.0f;
    float chord_dir_y = 0.0f;
    float arc_sign = 0.0f;
    float max_arc_counts = 0.0f;
    float spatial_progress_s = 1.0f;
    float arc_peak_s = 0.40f;
    float arc_end_s = 0.92f;
    float start_phys_counts = 0.0f;
    float envelope_cap_counts = 0.0f; // 0 表示不额外覆盖原生上限
    float ou_jitter_x_counts = 0.0f;
    float ou_jitter_y_counts = 0.0f;
    float progress_u = 1.0f;
    bool flick_active = false;
    bool rising_arc_phase = false;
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
        flick_count_ = 0;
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
        arc_peak_u_ = 0.40f;
        arc_end_u_ = 0.92f;
        spatial_s_ = 0.0f;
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
        spatial_s_ = 0.0f;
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
            ++flick_count_;
            flick_active_ = true;
            flick_started_at_ = now;
            start_distance_counts_ = dist_cnt;
            start_phys_counts_ = phys_dist_cnt;
            start_distance_px_ = dist_px;
            dir_x_ = dist_px > 1e-4f ? err_px_x / dist_px : 1.0f;
            dir_y_ = dist_px > 1e-4f ? err_px_y / dist_px : 0.0f;
            spatial_s_ = 0.0f;
            flick_duration_ms_ = compute_fitts_duration_ms(phys_dist_cnt, profile_, tempo_scale);
            if (max_reaim_duration_ms > 0.0f) {
                flick_duration_ms_ = std::clamp(flick_duration_ms_, 65.0f, max_reaim_duration_ms);
            }
            // 真人点对点轨迹模态：
            // 1. 短距微调 (<26px) 与单发重瞄 100% 走高直度直线加减速；
            // 2. 中远距 (>=26px) 采用黄金分割低差异相位混合 ~38% 肘部直拉模态与 ~62% 克制手腕单侧浅 C 弧，
            //    消除“每枪必弯、夸张 2x 弧度与左右交替 S 波浪”；对角移动优先取矩形内侧单调弧号，从几何上封死反走与过冲折返。
            if (dist_px >= 26.0f && !force_reaim && arc_strength > 1e-4f) {
                const float golden_phase = std::fmod(
                    static_cast<float>(flick_count_) * 0.6180339887f + 0.12f * uniform01(), 1.0f);
                const bool straight_elbow_mode = (flick_count_ > 1) && (golden_phase < 0.38f);
                if (straight_elbow_mode) {
                    arc_kappa_signed_ = 0.0f;
                    arc_peak_u_ = 0.40f;
                    arc_end_u_ = 0.90f;
                } else {
                    const float u_arc = uniform01();
                    const float lo_k = std::clamp(0.68f * profile_.arc_p25, 0.018f, 0.032f);
                    const float hi_k = std::clamp(0.82f * profile_.arc_p50, lo_k + 0.010f, 0.054f);
                    float base_kappa = lo_k + (hi_k - lo_k) * u_arc;
                    if (flick_count_ == 1 && dist_px >= 75.0f) {
                        base_kappa = std::max(base_kappa, 0.038f);
                    }
                    const float dist_ramp = std::clamp((dist_px - 22.0f) / 56.0f, 0.32f, 1.0f);
                    float kappa_mag = base_kappa * dist_ramp;
                    float sign = 1.0f;
                    if (std::fabs(err_px_x) > 3.5f && std::fabs(err_px_y) > 3.5f) {
                        // 对角矩形内侧单调弧方向：保证两轴全程单调逼近目标，不向副轴反方向外撇，也不越过靶高折返。
                        sign = (dir_x_ * dir_y_ >= 0.0f) ? -1.0f : 1.0f;
                    } else if (std::fabs(dir_x_) >= 0.5f) {
                        // 近水平扫动遵循腕部掌根支点解剖偏置：主方向轻微上拱 (dy <= 0)，偶发反向极浅微弧幅度减半。
                        const float anat_up_sign = (dir_x_ >= 0.0f) ? -1.0f : 1.0f;
                        if (uniform01() <= 0.78f) {
                            sign = anat_up_sign;
                        } else {
                            sign = -anat_up_sign;
                            kappa_mag *= 0.55f;
                        }
                    } else {
                        sign = (uniform01() <= profile_.arc_positive_ratio) ? 1.0f : -1.0f;
                    }
                    arc_kappa_signed_ = sign * kappa_mag;
                    arc_peak_u_ = 0.38f + 0.08f * uniform01();
                    arc_end_u_ = 0.88f + 0.08f * uniform01();
                }
            } else {
                arc_kappa_signed_ = 0.0f;
                arc_peak_u_ = 0.40f;
                arc_end_u_ = 0.90f;
            }
            last_arc_counts_ = 0.0f;
            out.just_triggered = true;
        } else if (recoil_y_owned) {
            flick_active_ = false;
            spatial_s_ = 0.0f;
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
            const float rem_along_px = err_px_x * dir_x_ + err_px_y * dir_y_;
            const float s_geom = (start_distance_px_ > 1e-3f)
                ? std::clamp(1.0f - rem_along_px / start_distance_px_, 0.0f, 1.0f)
                : u;
            if (s_geom > 0.004f) {
                spatial_s_ = std::max(spatial_s_, s_geom);
            } else if (elapsed_ms > 12.0f) {
                // 兼容静态坐标不更新的纯开环单元测试调用
                spatial_s_ = std::max(spatial_s_, u);
            }
            if (dist_px <= deadzone_px * 1.5f || spatial_s_ >= 0.995f ||
                (u >= 1.0f && dist_px < 3.5f) || elapsed_ms > flick_duration_ms_ * 2.20f) {
                flick_active_ = false;
                spatial_s_ = 1.0f;
                last_arc_counts_ = 0.0f;
            } else {
                out.flick_active = true;
                out.chord_dir_x = dir_x_;
                out.chord_dir_y = dir_y_;
                out.spatial_progress_s = spatial_s_;
                out.arc_peak_s = arc_peak_u_;
                out.arc_end_s = arc_end_u_;
                out.start_phys_counts = std::max(start_phys_counts_, start_distance_px_ / safe_plant);
                out.rising_arc_phase = (spatial_s_ < arc_peak_u_);

                const float perp_x = -dir_y_;
                const float perp_y = dir_x_;
                const float clamped_strength = std::clamp(arc_strength, 0.0f, 2.0f);
                const float bump = smooth_unilateral_c_arc_shape(spatial_s_, arc_peak_u_, arc_end_u_);
                const float raw_arc_px = arc_kappa_signed_ * clamped_strength * start_distance_px_ * bump;
                const float max_arc_px = std::min(7.5f, 0.065f * start_distance_px_ * std::max(1.0f, clamped_strength));
                const float arc_px = std::clamp(raw_arc_px, -max_arc_px, max_arc_px);
                out.arc_offset_roi_x = (perp_x * arc_px) / std::max(0.01f, source_per_roi_x);
                out.arc_offset_roi_y = recoil_y_owned ? 0.0f
                    : (perp_y * arc_px) / std::max(0.01f, source_per_roi_y);

                const float signed_peak_counts = arc_kappa_signed_ * clamped_strength * out.start_phys_counts;
                const float cap_arc_counts = std::min(
                    13.5f * std::max(1.0f, clamped_strength),
                    0.068f * out.start_phys_counts * std::max(1.0f, clamped_strength));
                const float clamped_signed_peak = std::clamp(signed_peak_counts, -cap_arc_counts, cap_arc_counts);
                out.arc_sign = (std::fabs(clamped_signed_peak) >= 0.65f)
                    ? (clamped_signed_peak > 0.0f ? 1.0f : -1.0f)
                    : 0.0f;
                out.max_arc_counts = std::fabs(clamped_signed_peak);

                // 单侧空间微弧前馈：仅在升弧段 (spatial_s_ < arc_peak_u_) 产出平滑外展分量，
                // 过峰后严格置 0（绝不输出负向反抽脉冲，避免与闭环回正力双倍叠加穿零形成 S 形曲线）。
                const float cur_arc_counts = clamped_signed_peak * bump;
                const float raw_delta_arc = cur_arc_counts - last_arc_counts_;
                last_arc_counts_ = cur_arc_counts;
                const bool outward_step = (out.arc_sign != 0.0f) && out.rising_arc_phase &&
                    (raw_delta_arc * out.arc_sign > 0.0f);
                const float near_fade = std::clamp((dist_px - deadzone_px * 2.0f) / 12.0f, 0.0f, 1.0f);
                const float delta_arc = outward_step
                    ? std::clamp(raw_delta_arc * near_fade, -2.4f, 2.4f)
                    : 0.0f;
                out.arc_vel_x_counts = perp_x * delta_arc;
                out.arc_vel_y_counts = recoil_y_owned ? 0.0f : (perp_y * delta_arc);

                // 按物理位移计数对应的 Fitts 期望帧数与非对称 Minimum-Jerk 钟形包络调制全行程加减速节奏：
                // 补偿 target_transition_ms 与 output_slew 吃掉的起手面积 (峰值系数 1.66)，防止 u=1 时未到靶心触发半路断电二次加速。
                const float phys_counts = std::max(start_phys_counts_, phys_dist_cnt);
                const float expected_frames = std::max(11.0f, flick_duration_ms_ / 4.167f);
                const float fitts_peak = 1.66f * phys_counts / expected_frames;
                const float tier_cap = start_distance_px_ < 25.0f ? (0.68f * max_counts_per_frame) :
                    start_distance_px_ < 65.0f ? (0.88f * max_counts_per_frame) : (1.00f * max_counts_per_frame);
                const float base_peak = std::min(fitts_peak, tier_cap);
                const float env = sample_bell_envelope(u, profile_.velocity_envelope);
                const float scaled_cap = base_peak * env;
                const float glide_floor = std::clamp(0.18f * phys_dist_cnt, 1.10f, std::min(max_counts_per_frame, 2.60f));
                const float min_cap = (u >= 0.82f) ? glide_floor : 1.00f;
                const float near_taper = dist_px < 18.0f
                    ? std::clamp(dist_px / 18.0f, 0.35f, 1.0f)
                    : 1.0f;
                out.envelope_cap_counts = std::clamp(scaled_cap * near_taper, min_cap * near_taper, max_counts_per_frame);
            }
        }

        // OU 连续有色生理微波动：仅在拉枪冲刺途中（flick_active 且显著偏离死区）轻微生效，
        // 稳态跟枪与框内瞄准严格归零，收敛上限防量化边界正负摆头。
        const float safe_dt_ms = std::clamp(dt_ms, 0.5f, 50.0f);
        const float tau = std::max(5.0f, profile_.ou_tau_ms);
        const float alpha = std::exp(-safe_dt_ms / tau);
        const float sigma_step = profile_.ou_sigma *
            std::sqrt(std::max(0.0f, 1.0f - alpha * alpha)) *
            std::clamp(micro_jitter_scale, 0.0f, 2.0f);
        const auto [z1, z2] = normal_pair();
        ou_x_ = std::clamp(ou_x_ * alpha + z1 * sigma_step, -0.18f, 0.18f);
        ou_y_ = std::clamp(ou_y_ * alpha + z2 * sigma_step, -0.18f, 0.18f);

        if (!out.flick_active || dist_px <= std::max(deadzone_pixels_floor(deadzone_px), 5.0f)) {
            out.ou_jitter_x_counts = 0.0f;
            out.ou_jitter_y_counts = 0.0f;
        } else {
            const float fade = std::clamp((dist_px - 5.0f) / 18.0f, 0.0f, 1.0f);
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
    std::uint64_t flick_count_ = 0;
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
    float arc_peak_u_ = 0.40f;
    float arc_end_u_ = 0.90f;
    float spatial_s_ = 0.0f;
    float last_arc_counts_ = 0.0f;
    float last_anchor_x_ = 0.0f;
    float last_anchor_y_ = 0.0f;
    bool has_last_anchor_ = false;
    float ou_x_ = 0.0f;
    float ou_y_ = 0.0f;
};

} // namespace aim::detail

#endif // XEN_AIM_HUMAN_TRAJECTORY_INTERNAL_H
