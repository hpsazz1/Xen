#ifndef XEN_RECOIL_HUMAN_RECOIL_PROFILE_INTERNAL_H
#define XEN_RECOIL_HUMAN_RECOIL_PROFILE_INTERNAL_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace recoil::detail {

struct HumanRecoilProfile {
    bool loaded = false;
    double straightness_p50 = 0.90;
    double micro_jitter_std_p50 = 0.22;
    double slew_match_ratio = 1.0;
};

inline HumanRecoilProfile parse_human_recoil_profile(const nlohmann::json& doc) noexcept {
    HumanRecoilProfile out;
    try {
        if (!doc.is_object()) return out;
        if (doc.contains("recoil_profile") && doc["recoil_profile"].is_object()) {
            const auto& rp = doc["recoil_profile"];
            if (rp.contains("straightness_p50") && rp["straightness_p50"].is_number()) {
                const double v = rp["straightness_p50"].get<double>();
                if (std::isfinite(v)) out.straightness_p50 = std::clamp(v, 0.65, 1.0);
            }
            if (rp.contains("micro_jitter_std_p50") && rp["micro_jitter_std_p50"].is_number()) {
                const double v = rp["micro_jitter_std_p50"].get<double>();
                if (std::isfinite(v)) out.micro_jitter_std_p50 = std::clamp(v, 0.05, 0.65);
            }
            if (rp.contains("recommended_slew_match_ratio") && rp["recommended_slew_match_ratio"].is_number()) {
                const double v = rp["recommended_slew_match_ratio"].get<double>();
                if (std::isfinite(v)) out.slew_match_ratio = std::clamp(v, 0.75, 1.35);
            }
            out.loaded = true;
            return out;
        }
        if (doc.contains("metrics") && doc["metrics"].is_object()) {
            const auto& m = doc["metrics"];
            if (m.contains("straightness_p50") && m["straightness_p50"].is_number()) {
                const double v = m["straightness_p50"].get<double>();
                if (std::isfinite(v)) out.straightness_p50 = std::clamp(v, 0.65, 1.0);
            }
            if (m.contains("tail_vel_std_p50") && m["tail_vel_std_p50"].is_number()) {
                const double v = m["tail_vel_std_p50"].get<double>();
                if (std::isfinite(v)) out.micro_jitter_std_p50 = std::clamp(v, 0.05, 0.65);
            }
            out.loaded = true;
        }
    } catch (...) {
    }
    return out;
}

inline HumanRecoilProfile load_human_recoil_profile(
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
        return parse_human_recoil_profile(doc);
    } catch (...) {
        return {};
    }
}

// 零均值位移守恒的成对微拟人整形器：
// 在高密度子步曲线中，仅对幅值 >= 2 counts 的子步叠加受个人 micro_jitter_std_p50 约束的 ±1 count
// 成对互补微扰，下一有效子步（或末尾子步）立即归还挂账，硬保证累计位移零漂移、轴向不反转。
class RecoilHumanizer {
public:
    explicit RecoilHumanizer(HumanRecoilProfile profile = {}, std::uint64_t seed = 0x9e3779b97f4a7c15ULL) noexcept
        : profile_(profile), state_(seed ? seed : 0x9e3779b97f4a7c15ULL) {}

    void set_profile(HumanRecoilProfile profile) noexcept { profile_ = profile; }

    void reset_session(std::uint64_t session_id) noexcept {
        session_id_ = session_id;
        debt_x_ = 0;
        debt_y_ = 0;
        step_index_ = 0;
        state_ ^= (session_id * 0xbf58476d1ce4e5b9ULL) + 0x9e3779b97f4a7c15ULL;
    }

    void apply(std::uint64_t session_id, int& dx, int& dy, bool is_last_step) noexcept {
        if (session_id != session_id_) {
            reset_session(session_id);
        }
        ++step_index_;
        if (is_last_step) {
            dx += debt_x_;
            dy += debt_y_;
            debt_x_ = 0;
            debt_y_ = 0;
            return;
        }
        // 根据个人尾段微操波动率决定微扰触发率（保守区间 [0.15, 0.45]）
        const double prob = std::clamp(0.12 + profile_.micro_jitter_std_p50 * 0.55, 0.15, 0.45);
        apply_axis(dx, debt_x_, prob);
        apply_axis(dy, debt_y_, prob);
    }

    int debt_x() const noexcept { return debt_x_; }
    int debt_y() const noexcept { return debt_y_; }

private:
    std::uint64_t next_u64() noexcept {
        std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    void apply_axis(int& delta, int& debt, double prob) noexcept {
        if (debt != 0) {
            // 优先在同号或非零步还清挂账，避免反转原位移符号
            if (delta != 0 && (delta + debt) * delta >= 0) {
                delta += debt;
                debt = 0;
            }
            return;
        }
        if (std::abs(delta) < 2) return;
        const std::uint64_t r = next_u64();
        const double u = static_cast<double>(r & 0xFFFFULL) / 65536.0;
        if (u >= prob) return;
        const int jitter = ((r >> 16) & 1ULL) ? 1 : -1;
        if ((delta + jitter) * delta > 0) {
            delta += jitter;
            debt = -jitter;
        }
    }

    HumanRecoilProfile profile_{};
    std::uint64_t state_ = 0x9e3779b97f4a7c15ULL;
    std::uint64_t session_id_ = 0;
    int debt_x_ = 0;
    int debt_y_ = 0;
    std::uint64_t step_index_ = 0;
};

} // namespace recoil::detail

#endif
