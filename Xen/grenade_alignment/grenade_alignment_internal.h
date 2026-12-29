#ifndef GRENADE_ALIGNMENT_INTERNAL_H
#define GRENADE_ALIGNMENT_INTERNAL_H

#include "grenade_alignment/grenade_alignment.h"
#include "source_context/source_context.h"
#include <array>
#include <chrono>
#include <filesystem>

namespace grenade_alignment::detail {
using Clock = std::chrono::steady_clock;

// 默认 10-bin 归一化人手速度包络（无 profile.json 或解析失败时的安全兜底）。
inline constexpr std::array<double, 10> kDefaultHumanVelocityEnvelope = {
    0.2722, 0.3800, 0.4404, 0.4635, 0.4670,
    0.4543, 0.4335, 0.4059, 0.3653, 0.3062
};

// 解析 cache/human-motion/profile.json（兼容 schema 1 与 schema 2）中的 10-bin 速度包络；
// 任意字段缺失、长度不为 10 或存在非正/非有限值时返回默认包络。
std::array<double, 10> parse_human_velocity_envelope(const nlohmann::json& doc) noexcept;
std::array<double, 10> load_human_velocity_envelope(
    const std::filesystem::path& profile_path = std::filesystem::path("cache/human-motion/profile.json")) noexcept;
double human_envelope_cdf(double u, const std::array<double, 10>& envelope) noexcept;

struct Dependencies {
    std::function<std::unique_ptr<ICapture>(const CaptureConfig&)> create_capture;
    std::function<Clock::time_point()> now;
    std::function<void(std::chrono::milliseconds)> sleep;
    std::function<source_context::SourceContextSnapshot()> source;
    bool settle_before_alignment = false;
};

// 生产runner与测试共用；替换实际采集、时钟及焦点来源，算法和设备许可不旁路。
Result run_with_dependencies(const Reference&, const AppConfig&,
    std::shared_ptr<IMouseController>, std::atomic_bool&, bool verify_only,
    std::function<bool()> permitted, const Dependencies&) noexcept;
}

#endif
