#include "grenade_alignment/grenade_alignment_internal.h"
#include "grenade_alignment/waitable_timer.h"
#include "log/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>

namespace grenade_alignment {
namespace {
using Clock = detail::Clock;
using namespace std::chrono_literals;
// 局部搜索范围：320 ROI 的 30%（约96px）。旧值20%在左侧偏移稍大时
// 直接找不到相关峰，表现为必须“贴得很近”才能找点；扩大范围后仍由
// 唯一相关峰、第二峰歧义门和多块位移共识约束，不会放宽精度判据。
constexpr double kSearchRatio = 0.30;
constexpr double kAgreementRatio = 1.5 / 320.0;
// 精确瞄点不能在仍有一像素以上残差时结束；以ROI比例统一主动细调与投前复核。
// 主动对齐落于悬崖带 (0.28, 0.35] 时尝试至多一次 1-count 试探步以落入更稳的相邻格点，
// 消除 0.349px 贴线停点在投前复核因 0.05px 亚像素噪声越线失败的问题，且高敏不乒乓。
constexpr double kObservedMoveThresholdPixels = 0.15;
constexpr auto kLocalInFlightWaitLimit = 50ms;
constexpr auto kNetworkInFlightWaitLimit = 100ms;
constexpr auto kStableDuration = 80ms;
constexpr auto kFrameAge = 200ms;
constexpr auto kNoFrameDuration = 350ms;
constexpr auto kRunDuration = 5s;
// 图像直接接管时没有雷达横向大跳，X/Y两轴需在原有5秒窗口内一起收尾；
// 仍保留有限步数和进度门，不允许无响应时无限输出。
constexpr int kMaximumAlignmentCommands = 96;
// 图像闭环人手轨迹参数（优先实时加载 cache/human-motion/profile.json 真实人手拉枪拟合）：
// 10-bin 归一化速度包络（起步加速 → 中段峰值 → 末段自然减速），以 4ms 微步节拍发包，
// 每微步严格受 max_counts_per_frame 约束，大幅缩短道具瞄点耗时且丝滑连贯无阶跃感。
constexpr double kSmoothMoveThreshold = 0.015;
constexpr auto kSmoothMoveChunkInterval = 4ms;

bool extract_valid_envelope(const nlohmann::json& arr, std::array<double, 10>& out) noexcept {
    if (!arr.is_array() || arr.size() != out.size()) return false;
    double sum = 0.0;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (!arr[i].is_number()) return false;
        const double v = arr[i].get<double>();
        if (!std::isfinite(v) || v <= 1e-4 || v > 100.0) return false;
        out[i] = v;
        sum += v;
    }
    return std::isfinite(sum) && sum > 1e-3;
}
} // anonymous namespace

namespace detail {

std::array<double, 10> parse_human_velocity_envelope(const nlohmann::json& doc) noexcept {
    try {
        if (!doc.is_object()) return kDefaultHumanVelocityEnvelope;
        std::array<double, 10> parsed{};
        if (doc.contains("grenade_alignment") && doc["grenade_alignment"].is_object() &&
            doc["grenade_alignment"].contains("velocity_envelope_10bins") &&
            extract_valid_envelope(doc["grenade_alignment"]["velocity_envelope_10bins"], parsed)) {
            return parsed;
        }
        if (doc.contains("metrics") && doc["metrics"].is_object() &&
            doc["metrics"].contains("normalized_velocity_envelope_10bins") &&
            extract_valid_envelope(doc["metrics"]["normalized_velocity_envelope_10bins"], parsed)) {
            return parsed;
        }
    } catch (...) {
    }
    return kDefaultHumanVelocityEnvelope;
}

std::array<double, 10> load_human_velocity_envelope(
        const std::filesystem::path& profile_path) noexcept {
    try {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(profile_path, ec) || ec) {
            return kDefaultHumanVelocityEnvelope;
        }
        std::ifstream in(profile_path, std::ios::binary);
        if (!in.is_open()) return kDefaultHumanVelocityEnvelope;
        const auto doc = nlohmann::json::parse(in, nullptr, false);
        if (doc.is_discarded()) return kDefaultHumanVelocityEnvelope;
        return parse_human_velocity_envelope(doc);
    } catch (...) {
        return kDefaultHumanVelocityEnvelope;
    }
}

double human_envelope_cdf(double u, const std::array<double, 10>& envelope) noexcept {
    if (u <= 0.0) return 0.0;
    if (u >= 1.0) return 1.0;
    double total_weight = 0.0;
    for (double v : envelope) total_weight += v;
    if (!std::isfinite(total_weight) || total_weight <= 1e-6) return u;
    const double scaled = u * static_cast<double>(envelope.size());
    const int full = std::clamp(static_cast<int>(std::floor(scaled)), 0,
                                static_cast<int>(envelope.size()));
    const double frac = scaled - static_cast<double>(full);
    double acc = 0.0;
    for (int i = 0; i < full; ++i) acc += envelope[static_cast<std::size_t>(i)];
    if (full < static_cast<int>(envelope.size())) {
        acc += envelope[static_cast<std::size_t>(full)] * frac;
    }
    return std::clamp(acc / total_weight, 0.0, 1.0);
}

} // namespace detail

namespace {
// 高频共识只信任“有硬边缘且彼此位移一致”的块；天空/云彩即使亮度标准差
// 达标，也会因梯度能量低或位移不成簇被排除。阈值只决定是否进入回退，
// 不参与最终精度判据。
constexpr double kMinimumHardEdgeHf = 12.0;
// 64px块四角也必须落在硬边缘纹理内；只覆盖半个建筑、另一半是天空/云彩的
// 块会在云层变化时产生第二相关峰，不能作为共识证据。
constexpr double kMinimumCornerHf = 8.0;
// 硬边缘像素占比：柔和云层即使有低频亮度起伏，强梯度像素也很少。
constexpr double kStrongGradient = 60.0;
constexpr double kMinimumStrongFraction = 0.10;
constexpr double kHighFrequencyQuantile = 0.40;
constexpr int kMaximumPatchCandidates = 12;

struct Match {
    bool valid = false;
    cv::Point2d shift{};
    double score = 0;
    int patches = 0;
    std::string error;
    std::vector<cv::Point2d> centers;
    bool coarse_only = false;
    bool motion_conflict = false;
    // 仅用于回放定责，不参与控制判据；旧版路径标记legacy/fallback_texture。
    std::string patch_mode = "legacy";
    int candidate_count = 0, selected_count = 0, patch_count = 0, inlier_count = 0;
    double inlier_ratio = 0, hf_mean = 0, cluster_residual = 0;
};
struct PatchMatch { cv::Point2d shift, center; double score = 0, hf = 0; };
struct PatchCandidate {
    cv::Rect patch;
    cv::Point2d center;
    double hf = 0, sd = 0, score = 0;
};
bool near(double a, double b) { return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) < 1e-6; }
Match match_wide(const cv::Mat& reference, const cv::Mat& current, cv::Point2d center,
                 cv::Point2d target_offset);
cv::Mat prepare_wide_reference(const Reference& reference);
Match match_wide_reference(const cv::Mat& wide_reference,const Reference& reference,
                           const cv::Mat& current_bgr);

bool geometry_matches(const Reference& reference, const CapturedFrame& frame) {
    const auto& g = reference.geometry;
    return frame.storage == CapturedFrameStorage::CPU_BGR &&
        frame.bgr.type() == CV_8UC3 && !frame.bgr.empty() &&
        frame.width == g.roi_width && frame.height == g.roi_height &&
        frame.bgr.cols == frame.width && frame.bgr.rows == frame.height &&
        frame.source_width == g.source_width && frame.source_height == g.source_height &&
        near(frame.roi_x, g.roi_x) && near(frame.roi_y, g.roi_y) &&
        near(frame.source_pixels_per_pixel_x, g.scale_x) &&
        near(frame.source_pixels_per_pixel_y, g.scale_y);
}
cv::Mat reference_roi(const Reference& reference) {
    const auto& g = reference.geometry;
    if (g.roi_width != 320 || g.roi_height != 320 || g.source_width <= 0 || g.source_height <= 0 ||
        reference.aim_image.empty() || reference.aim_image.type() != CV_8UC3 ||
        reference.aim_image.cols != g.source_width || reference.aim_image.rows != g.source_height ||
        !std::isfinite(g.roi_x) || !std::isfinite(g.roi_y) ||
        !std::isfinite(g.scale_x) || !std::isfinite(g.scale_y) ||
        g.roi_x < 0 || g.roi_y < 0 || g.scale_x <= 0 || g.scale_y <= 0 ||
        g.roi_x + g.roi_width * g.scale_x > g.source_width ||
        g.roi_y + g.roi_height * g.scale_y > g.source_height)
        throw std::runtime_error("参考图或ROI映射不合法");
    cv::Mat map_x(g.roi_height, g.roi_width, CV_32F), map_y(map_x.size(), CV_32F);
    for (int y = 0; y < g.roi_height; ++y)
        for (int x = 0; x < g.roi_width; ++x) {
            map_x.at<float>(y, x) = static_cast<float>(g.roi_x + x * g.scale_x);
            map_y.at<float>(y, x) = static_cast<float>(g.roi_y + y * g.scale_y);
        }
    cv::Mat roi, gray;
    cv::remap(reference.aim_image, roi, map_x, map_y, cv::INTER_LINEAR);
    cv::cvtColor(roi, gray, cv::COLOR_BGR2GRAY);
    // 与实时图采用同一带宽，避免半像素视角变化的插值把真实相关峰压低。
    // 不降低匹配分数或第二峰歧义门；固定纹理和重复图案仍由后续质量判据决定。
    cv::GaussianBlur(gray, gray, {5,5}, 1.0);
    return gray;
}
bool safe_patch(const cv::Rect& patch, const cv::Point2d& center, int side) {
    // 准星固定在屏幕上，不能作为地图纹理；避开底部HUD/手臂常驻区域。
    const int margin = side / 20;
    const cv::Rect crosshair(static_cast<int>(center.x) - margin,
                            static_cast<int>(center.y) - margin, margin * 2 + 1, margin * 2 + 1);
    return patch.x >= 0 && patch.y >= 0 && patch.x + patch.width <= side &&
        patch.y + patch.height <= side * 7 / 8 && (patch & crosshair).area() == 0;
}
double subpixel(const cv::Mat& scores, const cv::Point& at, bool horizontal) {
    const int x = at.x, y = at.y;
    if ((horizontal && (x == 0 || x + 1 >= scores.cols)) ||
        (!horizontal && (y == 0 || y + 1 >= scores.rows))) return 0;
    const double a = scores.at<float>(y - !horizontal, x - horizontal);
    const double b = scores.at<float>(y, x);
    const double c = scores.at<float>(y + !horizontal, x + horizontal);
    const double denominator = a - 2 * b + c;
    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || denominator >= -1e-6) return 0;
    return std::clamp(0.5 * (a - c) / denominator, -0.5, 0.5);
}
Match combine_matches(const std::vector<PatchMatch>& matches, int side) {
    if (matches.size() < 2) return {false,{},0,0,"共同纹理不足或匹配存在歧义，请手动靠近参考瞄点"};
    std::vector<double> xs, ys;
    for (const auto& value : matches) { xs.push_back(value.shift.x); ys.push_back(value.shift.y); }
    std::sort(xs.begin(),xs.end()); std::sort(ys.begin(),ys.end());
    const auto median = [](const auto& values) { return (values[(values.size()-1)/2] + values[values.size()/2])*0.5; };
    const cv::Point2d middle(median(xs),median(ys));
    Match result; result.score = 1;
    std::vector<cv::Point2d> centers;
    for (const auto& value : matches)
        if (std::abs(value.shift.x-middle.x) <= side*kAgreementRatio &&
            std::abs(value.shift.y-middle.y) <= side*kAgreementRatio) {
            result.shift += value.shift; result.score = std::min(result.score,value.score);
            centers.push_back(value.center); ++result.patches;
        }
    bool distributed = false;
    for (const auto& a : centers) for (const auto& b : centers)
        if (cv::norm(a-b) >= side*0.25) distributed = true;
    if (result.patches < 2 || !distributed)
        return {false,{},0,0,"不同区域的匹配位移不一致，请确认仍在站位点、画面未被烟雾遮挡"};
    result.shift *= 1.0/result.patches;
    result.valid = std::abs(result.shift.x) < side*kSearchRatio && std::abs(result.shift.y) < side*kSearchRatio;
    if (!result.valid) result.error = "瞄点偏移超过本次局部对齐范围，请手动靠近参考瞄点";
    result.centers=std::move(centers);
    return result;
}
cv::Mat gradient_magnitude(const cv::Mat& gray) {
    cv::Mat gx, gy;
    cv::Sobel(gray, gx, CV_32F, 1, 0, 3);
    cv::Sobel(gray, gy, CV_32F, 0, 1, 3);
    return cv::abs(gx) + cv::abs(gy);
}
double mean_of(const std::vector<double>& values) {
    if (values.empty()) return 0;
    double total = 0;
    for (const auto value : values) total += value;
    return total / static_cast<double>(values.size());
}
double standard_deviation_of(const std::vector<double>& values, double mean) {
    if (values.size() < 2) return 0;
    double total = 0;
    for (const auto value : values) total += (value - mean) * (value - mean);
    return std::sqrt(total / static_cast<double>(values.size() - 1));
}
// 16px步长覆盖整幅参考ROI；沿用safe_patch排除准星和底部HUD。云彩边缘稀疏，
// 高频能量远低于屋檐/砖缝/天线，因此这一步只负责“候选”，最终仍由相关峰和
// 位移共识决定是否可用。
std::vector<PatchCandidate> collect_candidates(const cv::Mat& reference, const cv::Mat& magnitude,
                                               cv::Point2d center, int side, double& maximum_hf,
                                               double& maximum_strong) {
    std::vector<PatchCandidate> result;
    const int width = side / 5;
    for (int y = 0; y + width <= side * 7 / 8; y += 16)
        for (int x = 0; x + width <= side; x += 16) {
            const cv::Rect patch(x,y,width,width);
            if (!safe_patch(patch,center,side)) continue;
            // 靠近取景边缘的块在真实位移后会被裁剪；只保留有16px余量的块。
            if (patch.x < 16 || patch.y < 16 || patch.x + width > side - 16 ||
                patch.y + width > side * 7 / 8) continue;
            cv::Scalar mean, deviation;
            cv::meanStdDev(reference(patch), mean, deviation);
            if (deviation[0] < 6.0) continue;
            const double hf = cv::mean(magnitude(patch))[0];
            maximum_hf = std::max(maximum_hf, hf);
            const double strong = static_cast<double>(cv::countNonZero(magnitude(patch) > kStrongGradient)) /
                static_cast<double>(patch.area());
            maximum_strong = std::max(maximum_strong, strong);
            if (strong < kMinimumStrongFraction) continue;
            const int inset = std::max(4, width / 4);
            double corner = std::numeric_limits<double>::max();
            double corner_strong = std::numeric_limits<double>::max();
            for (const auto& point : {cv::Point(0,0),cv::Point(width-inset,0),
                                      cv::Point(0,width-inset),cv::Point(width-inset,width-inset)}) {
                const cv::Rect sub(patch.x + point.x,patch.y + point.y,inset,inset);
                corner = std::min(corner,cv::mean(magnitude(sub))[0]);
                corner_strong = std::min(corner_strong,
                    static_cast<double>(cv::countNonZero(magnitude(sub) > kStrongGradient)) /
                    static_cast<double>(sub.area()));
            }
            // 四角都必须在建筑硬边缘内；只有部分落在建筑、其余是天空/云彩的块
            // 会随云层变化产生偏置峰，不能进入共识。
            if (corner < kMinimumCornerHf || corner_strong <= 0.0) continue;
            result.push_back({patch,{x + width*0.5,y + width*0.5},hf,deviation[0],0});
        }
    return result;
}
// 取hf 60分位以上候选，按 0.7*hf_z+0.3*sd_z 排序；64px非极大抑制、
// 每80px网格最多2块，并要求空间分散（不强制跨象限）。候选不足时返回空，
// 由调用方回退。
std::vector<PatchCandidate> select_high_frequency(std::vector<PatchCandidate> candidates, int side) {
    if (candidates.size() < 2) return {};
    std::vector<double> hf_values;
    hf_values.reserve(candidates.size());
    for (const auto& value : candidates) hf_values.push_back(value.hf);
    std::sort(hf_values.begin(),hf_values.end(),std::greater<double>());
    const auto index = static_cast<std::size_t>((hf_values.size() - 1) * (1.0 - kHighFrequencyQuantile));
    const double threshold = hf_values[index];
    std::vector<PatchCandidate> kept;
    for (const auto& value : candidates)
        if (value.hf >= threshold) kept.push_back(value);
    if (kept.size() < 2) return {};
    std::vector<double> hf_kept, sd_kept;
    for (const auto& value : kept) { hf_kept.push_back(value.hf); sd_kept.push_back(value.sd); }
    const double hf_mean = mean_of(hf_kept), sd_mean = mean_of(sd_kept);
    const double hf_sd = standard_deviation_of(hf_kept,hf_mean);
    const double sd_sd = standard_deviation_of(sd_kept,sd_mean);
    for (auto& value : kept) {
        const double hf_z = hf_sd > 1e-6 ? (value.hf - hf_mean) / hf_sd : 0;
        const double sd_z = sd_sd > 1e-6 ? (value.sd - sd_mean) / sd_sd : 0;
        value.score = 0.7 * hf_z + 0.3 * sd_z;
    }
    std::sort(kept.begin(),kept.end(),[](const auto& a, const auto& b) { return a.score > b.score; });
    const int width = side / 5;
    std::vector<PatchCandidate> selected;
    std::map<std::pair<int,int>,int> per_cell;
    for (const auto& value : kept) {
        bool suppressed = false;
        for (const auto& accepted : selected)
            // 同区域保留最多两块（32px非极大抑制）；真实画面高频纹理常集中在
            // 一扇 100px 左右的窗户，48px 会把 18 个候选压成 1 块。32px 仍能
            // 避免同一窗格重复，跨块一致性由后续位移共识负责。
            if (cv::norm(value.center - accepted.center) < width / 2) { suppressed = true; break; }
        if (suppressed) continue;
        auto& count = per_cell[{static_cast<int>(value.center.x) / 80,static_cast<int>(value.center.y) / 80}];
        if (count >= 3) continue;
        ++count;
        selected.push_back(value);
        if (static_cast<int>(selected.size()) >= kMaximumPatchCandidates) break;
    }
    // 不能强制跨象限：真实找点画面常把高频纹理集中在一扇窗户/一侧墙面，
    // 18 个有效候选如果都在右上象限会被全部丢弃，导致 selected=0 并永久
    // 回退旧路径。这里改为要求“至少两块且空间上有足够分散”，同象限内
    // 窗框/窗格的多块纹理仍然可用；重复纹理仍由相关峰歧义门负责。
    double spread = 0;
    for (std::size_t i = 0; i < selected.size(); ++i)
        for (std::size_t j = i + 1; j < selected.size(); ++j)
            spread = std::max(spread,cv::norm(selected[i].center - selected[j].center));
    if (selected.size() < 2 || spread < width / 2) return {};
    return selected;
}
// 确定性穷举种子：块数≤12，无需随机采样。先比内点数，再比残差平方和，
// 最后比相关峰和。第二簇与最优簇内点数相同且中心差>tau 时直接判歧义。
Match combine_consensus(const std::vector<PatchMatch>& matches, int side) {
    Match failure;
    failure.patch_count = static_cast<int>(matches.size());
    if (matches.size() < 2) {
        failure.error = "共同纹理不足或匹配存在歧义，请手动靠近参考瞄点"; return failure;
    }
    const double tau = std::max(1.5, side * 0.005);
    struct Cluster { std::vector<std::size_t> inliers; cv::Point2d mean; double residual = 0, score = 0; };
    std::vector<Cluster> clusters;
    for (std::size_t seed = 0; seed < matches.size(); ++seed) {
        Cluster cluster;
        for (std::size_t index = 0; index < matches.size(); ++index) {
            const auto delta = matches[index].shift - matches[seed].shift;
            if (std::max(std::abs(delta.x),std::abs(delta.y)) <= tau + 1e-9)
                cluster.inliers.push_back(index);
        }
        if (cluster.inliers.size() < 2) continue;
        for (const auto index : cluster.inliers) {
            cluster.mean += matches[index].shift;
            cluster.score += matches[index].score;
        }
        cluster.mean *= 1.0 / static_cast<double>(cluster.inliers.size());
        for (const auto index : cluster.inliers) {
            const auto diff = matches[index].shift - cluster.mean;
            cluster.residual += diff.dot(diff);
        }
        clusters.push_back(std::move(cluster));
    }
    if (clusters.empty()) {
        failure.error = "共同纹理不足或匹配存在歧义，请手动靠近参考瞄点"; return failure;
    }
    std::sort(clusters.begin(),clusters.end(),[](const auto& a, const auto& b) {
        if (a.inliers.size() != b.inliers.size()) return a.inliers.size() > b.inliers.size();
        if (std::abs(a.residual - b.residual) > 1e-9) return a.residual < b.residual;
        return a.score > b.score;
    });
    for (std::size_t index = 1; index < clusters.size(); ++index) {
        const auto delta = clusters[index].mean - clusters[0].mean;
        if (clusters[index].inliers.size() == clusters[0].inliers.size() &&
            std::max(std::abs(delta.x),std::abs(delta.y)) > tau + 1e-9) {
            Match ambiguous;
            ambiguous.patch_count = static_cast<int>(matches.size());
            ambiguous.inlier_count = static_cast<int>(clusters[0].inliers.size());
            ambiguous.error = "不同区域的匹配位移不一致，请确认站位和画面";
            return ambiguous;
        }
        break;
    }
    Match result;
    result.patch_count = static_cast<int>(matches.size());
    result.inlier_count = static_cast<int>(clusters[0].inliers.size());
    result.inlier_ratio = result.patch_count ?
        static_cast<double>(result.inlier_count) / static_cast<double>(result.patch_count) : 0;
    std::vector<double> hf_values;
    for (const auto index : clusters[0].inliers) {
        const auto& value = matches[index];
        result.shift += value.shift;
        result.score = result.patches == 0 ? value.score : std::min(result.score,value.score);
        result.centers.push_back(value.center);
        hf_values.push_back(value.hf);
        ++result.patches;
    }
    result.hf_mean = mean_of(hf_values);
    result.cluster_residual = clusters[0].residual;
    bool distributed = false;
    for (const auto& a : result.centers) for (const auto& b : result.centers)
        if (cv::norm(a-b) >= side*0.25) distributed = true;
    if (result.patches < 2 || !distributed) {
        result.error = "不同区域的匹配位移不一致，请确认仍在站位点、画面未被烟雾遮挡";
        return result;
    }
    result.shift *= 1.0 / result.patches;
    result.valid = std::abs(result.shift.x) < side*kSearchRatio && std::abs(result.shift.y) < side*kSearchRatio;
    if (!result.valid) result.error = "瞄点偏移超过本次局部对齐范围，请手动靠近参考瞄点";
    result.patch_mode = "hf_consensus";
    return result;
}
Match refine_match(const cv::Mat& reference,const cv::Mat& current,Match coarse,
                   cv::Point2d center,cv::Point2d target_offset) {
    const auto error=coarse.shift+target_offset;
    if(!coarse.valid||std::max(std::abs(error.x),std::abs(error.y))>2.0) return coarse;
    // 相关峰的独立抛物线会低估斜向纹理的亚像素位移。只在末段用原认可块精修平移，
    // 不重新搜索、不纳入准星/HUD；精修位移仍交给原0.35px及稳定帧判断。
    const int side=reference.cols,width=side/5,margin=side/20+3;
    cv::Mat template_mask=cv::Mat::zeros(reference.size(),CV_8U);
    for(const auto point:coarse.centers)
        template_mask(cv::Rect(cvRound(point.x-width*0.5),cvRound(point.y-width*0.5),width,width)).setTo(255);
    cv::Mat input_mask=cv::Mat::zeros(current.size(),CV_8U);
    input_mask(cv::Rect(3,3,side-6,side*7/8-6)).setTo(255);
    const cv::Rect crosshair(cvRound(center.x)-margin,cvRound(center.y)-margin,margin*2+1,margin*2+1);
    const auto excluded=crosshair&cv::Rect(0,0,side,side);
    template_mask(excluded).setTo(0);input_mask(excluded).setTo(0);
    cv::Mat warp=(cv::Mat_<float>(2,3)<<1,0,static_cast<float>(coarse.shift.x),
                                        0,1,static_cast<float>(coarse.shift.y));
    double score = 0.0;
    try {
        score=cv::findTransformECCWithMask(reference,current,template_mask,input_mask,warp,
            cv::MOTION_TRANSLATION,{cv::TermCriteria::COUNT|cv::TermCriteria::EPS,30,1e-5},1);
    } catch (const cv::Exception&) {
        return coarse;
    }
    const cv::Point2d refined(warp.at<float>(0,2),warp.at<float>(1,2));
    if(!std::isfinite(score)||!std::isfinite(refined.x)||!std::isfinite(refined.y)||
        std::abs(refined.x-coarse.shift.x)>side*kAgreementRatio||
        std::abs(refined.y-coarse.shift.y)>side*kAgreementRatio) {
        coarse.valid=false;coarse.error="道具图像匹配失败，未继续输出";
        return coarse;
    }
    coarse.shift=refined;
    return coarse;
}
std::optional<PatchMatch> measure_patch(const cv::Mat& reference, const cv::Mat& current,
    const cv::Rect& patch, double hf, cv::Point2d center, int side, double minimum_score = 0.82,
    int template_inset = 0) {
    const cv::Rect inner(patch.x + template_inset,patch.y + template_inset,
                         patch.width - template_inset*2,patch.height - template_inset*2);
    if (inner.width <= 0 || !safe_patch(inner, center, side)) return std::nullopt;
    const int width = inner.width, search_radius = static_cast<int>(side * kSearchRatio);
    const int min_x = std::max(0, inner.x - search_radius), min_y = std::max(0, inner.y - search_radius);
    const int max_x = std::min(side - width, inner.x + search_radius);
    const int max_y = std::min(side - width, inner.y + search_radius);
    const cv::Rect search(min_x, min_y, max_x - min_x + width, max_y - min_y + width);
    cv::Mat scores;
    cv::matchTemplate(current(search), reference(inner), scores, cv::TM_CCOEFF_NORMED);
    double best = -1, second = -1;
    cv::Point best_at;
    for (int y = 0; y < scores.rows; ++y)
        for (int x = 0; x < scores.cols; ++x) {
            const double value = scores.at<float>(y, x);
            if (std::isfinite(value) && value > best &&
                safe_patch({min_x+x, min_y+y, width, width}, center, side)) {
                best = value; best_at = {x,y};
            }
        }
    if (best < minimum_score) return std::nullopt;
    for (int y = 0; y < scores.rows; ++y)
        for (int x = 0; x < scores.cols; ++x) {
            if (std::abs(x-best_at.x) <= 3 && std::abs(y-best_at.y) <= 3) continue;
            const double value = scores.at<float>(y,x);
            if (std::isfinite(value) && safe_patch({min_x+x,min_y+y,width,width},center,side))
                second = std::max(second,value);
        }
    if (best - second < 0.06) return std::nullopt;
    return PatchMatch{{min_x + best_at.x - inner.x + subpixel(scores,best_at,true),
                       min_y + best_at.y - inner.y + subpixel(scores,best_at,false)},
                      {patch.x + patch.width*0.5, patch.y + patch.height*0.5},best,hf};
}
// 旧版“固定6块+网格、中位数一致”路径，保留为配置关闭与高频候选不足时的
// 回退；行为与升级前一致，便于回滚和稀疏纹理回归。
Match match_legacy(const cv::Mat& reference, const cv::Mat& current, cv::Point2d center,
                   cv::Point2d target_offset, const std::string& mode) {
    const int side = reference.cols, width = side / 5;
    const std::array<cv::Point, 6> origins{{{24,24}, {128,24}, {232,24}, {24,120}, {232,120}, {24,208}}};
    std::vector<PatchMatch> matches;
    const auto try_patch = [&](const cv::Rect& patch) {
        cv::Scalar mean, deviation;
        cv::meanStdDev(reference(patch), mean, deviation);
        if (deviation[0] < 6.0) return;
        const auto measured = measure_patch(reference,current,patch,0,center,side);
        if (measured) matches.push_back(*measured);
    };
    for (const auto origin : origins)
        try_patch({origin.x * side / 320, origin.y * side / 320, width, width});
    auto combined = combine_matches(matches,side);
    if (!combined.valid) {
        // 天空等稀疏场景的细节可能恰好落在固定块之间。仅在原取样不能定位时补查网格，
        // 继续使用同一相关峰、二维位移和精度要求；相邻重叠块不能重复计作独立区域。
        const int step=width/2, last_y=side*7/8-width;
        for (int y=0;;y=std::min(y+step,last_y)) {
            for (int x=0;x+width<=side;x+=step) {
                const cv::Rect patch(x,y,width,width);
                const cv::Point2d patch_center(x+width*0.5,y+width*0.5);
                if (std::any_of(matches.begin(),matches.end(),[&](const auto& value) {
                    const auto delta=value.center-patch_center;
                    return cv::norm(delta)<side*0.25 || (std::abs(delta.x)<width && std::abs(delta.y)<width);
                })) continue;
                try_patch(patch);
            }
            if(y==last_y) break;
        }
        combined = combine_matches(matches,side);
    }
    combined.patch_mode = mode;
    combined.patch_count = static_cast<int>(matches.size());
    combined.inlier_count = combined.patches;
    combined.inlier_ratio = combined.patch_count ?
        static_cast<double>(combined.inlier_count) / static_cast<double>(combined.patch_count) : 0;
    return refine_match(reference,current,combined,center,target_offset);
}
// 大俯仰下水平转动会让各处位移随位置改变。仅在平移共识失败后尝试相似变换，
// 用分散硬纹理估计目标点的粗位移；不替代末段平移精修或稳定帧判据。
Match match_rotation(const cv::Mat& reference, const cv::Mat& current, const cv::Mat& magnitude,
                     cv::Point2d center, cv::Point2d target_offset) {
    const int side=reference.cols, width=side/5, step=width/2;
    std::vector<cv::Point2d> from, to;
    std::vector<double> scores;
    for (int y=step/2;y+width<=side*7/8;y+=step)
        for (int x=step/2;x+width<=side;x+=step) {
            const cv::Rect patch(x,y,width,width);
            if (!safe_patch(patch,center,side) || cv::mean(magnitude(patch))[0]<kMinimumHardEdgeHf)
                continue;
            cv::Scalar mean, deviation;
            cv::meanStdDev(reference(patch),mean,deviation);
            if (deviation[0]<6.0) continue;
            if (const auto p=measure_patch(reference,current,patch,0,center,side,0.82,width/8)) {
                from.push_back(p->center);
                to.push_back(p->center+p->shift);
                scores.push_back(p->score);
            }
        }
    if (from.size()<4) return {};
    const double tolerance=side*kAgreementRatio;
    cv::Mat inliers;
    const auto warp=cv::estimateAffinePartial2D(from,to,inliers,cv::RANSAC,tolerance);
    if (warp.empty() || !cv::checkRange(warp)) return {};
    const double a=warp.at<double>(0,0), b=warp.at<double>(1,0);
    const double angle=std::abs(std::atan2(b,a))*180.0/CV_PI;
    if (angle<1.0 || angle>6.0 || std::abs(std::hypot(a,b)-1.0)>0.015) return {};
    const auto project=[&](cv::Point2d p) {
        return cv::Point2d(a*p.x-b*p.y+warp.at<double>(0,2),
                           b*p.x+a*p.y+warp.at<double>(1,2));
    };
    Match result;
    result.score=1;
    // 拟合后再核对残差与覆盖；排除只靠同一条边或局部重叠块支撑的解。
    for (std::size_t i=0;i<from.size();++i) {
        const auto residual=project(from[i])-to[i];
        if (!inliers.at<unsigned char>(static_cast<int>(i)) || cv::norm(residual)>tolerance) continue;
        result.centers.push_back(from[i]);
        result.score=std::min(result.score,scores[i]);
        result.cluster_residual+=residual.dot(residual);
    }
    if (result.centers.size()<4 || result.centers.size()*3<from.size()*2) return {};
    double area=0;
    for (const auto& p : result.centers) for (const auto& q : result.centers) {
        if (cv::norm(q-p)<side*0.25) continue;
        for (const auto& r : result.centers)
            area=std::max(area,std::abs((q-p).cross(r-p))*0.5);
    }
    if (area<width*width*0.5) return {};
    const auto target=center+target_offset;
    result.shift=project(target)-target;
    const auto displacement=result.shift+target_offset;
    const double error=std::max(std::abs(displacement.x),std::abs(displacement.y));
    if (error<=side*0.025 || error>=side*kSearchRatio) return {};
    result.valid=true;
    result.coarse_only=true;
    result.patch_mode="rotation_coarse";
    result.patch_count=static_cast<int>(from.size());
    result.inlier_count=result.patches=static_cast<int>(result.centers.size());
    result.inlier_ratio=static_cast<double>(result.patches)/result.patch_count;
    result.cluster_residual/=result.patches;
    return result;
}
Match match(const cv::Mat& reference, const cv::Mat& current_bgr, cv::Point2d center,
            cv::Point2d target_offset, bool hf_consensus) {
    cv::Mat current;
    cv::cvtColor(current_bgr, current, cv::COLOR_BGR2GRAY);
    cv::GaussianBlur(current, current, {5,5}, 1.0);
    if (!hf_consensus) return match_legacy(reference,current,center,target_offset,"legacy");
    const int side = reference.cols, width = side / 5;
    // 高频路径只改变选块来源；相关仍在灰度域，保持原有相关峰/歧义门与
    // ECC 停点。Sobel 幅值用于判断是否存在硬边缘，不替代灰度匹配。
    const auto reference_magnitude = gradient_magnitude(reference);
    double maximum_hf = 0;
    double maximum_strong = 0;
    auto candidates = collect_candidates(reference,reference_magnitude,center,side,maximum_hf,maximum_strong);
    const int candidate_count = static_cast<int>(candidates.size());
    auto selected = select_high_frequency(candidates,side);
    if (selected.size() < 2) {
        // 只有确认存在硬边缘时才退回旧版纹理选块；纯天空/纯云彩没有可用的
        // 二维证据，直接失败，避免云块被中位数当成建筑位移。
        if (maximum_hf < kMinimumHardEdgeHf || maximum_strong < kMinimumStrongFraction) {
            Match pure_sky;
            pure_sky.patch_mode = "pure_sky";
            pure_sky.hf_mean = maximum_hf;
            pure_sky.error = "画面缺少稳定硬边缘，请手动靠近参考瞄点";
            return pure_sky;
        }
        auto fallback = match_legacy(reference,current,center,target_offset,"fallback_texture");
        fallback.hf_mean = maximum_hf;
        fallback.candidate_count = candidate_count;
        if (fallback.valid) return fallback;
        auto wide = match_wide(reference,current,center,target_offset);
        if (wide.valid) return wide;
        return fallback;
    }
    // 只有两块主证据时，固定基线块很容易把位移拉到另一簇；这种低置信
    // 高频结果不能直接驱动鼠标。先让旧路径给出稳定结果，旧路径也失败时
    // 才继续尝试下面的多块补强。
    if (selected.size() < 3) {
        auto fallback = match_legacy(reference,current,center,target_offset,"fallback_texture");
        fallback.hf_mean = maximum_hf;
        fallback.candidate_count = candidate_count;
        fallback.selected_count = static_cast<int>(selected.size());
        if (fallback.valid) return fallback;
        auto wide = match_wide(reference,current,center,target_offset);
        if (wide.valid) return wide;
    }
    std::vector<PatchMatch> matches;
    for (const auto& candidate : selected)
        // 高频块已通过四角硬边缘门；云层变化会把相关峰从0.9压到0.8附近，
        // 因此该路径单独使用0.78相关下限，仍保留0.06第二峰歧义门。
        // 64px块负责选块，相关模板内缩8px取48px：部分覆盖天空/云彩的块
        // 其中心仍在建筑纹理内，避免边缘内容把相关峰拉偏。
        if (const auto measured = measure_patch(reference,current,candidate.patch,candidate.hf,center,side,0.78,8))
            matches.push_back(*measured);
    // 低纹理墙面/窗户可能只产生 1～3 个高频候选；只靠这些候选一旦相关峰
    // 轻微下降就会全军覆没。补入旧版固定纹理块作为“稳健基线”，让共识在
    // 高频候选不足时仍有多块建筑纹理可用；固定块仍走相同的相关峰、歧义和
    // ECC 门，不会绕过精度判据。
    if (selected.size() < 4) {
        const std::array<cv::Point,6> origins{{{24,24},{128,24},{232,24},{24,120},{232,120},{24,208}}};
        for (const auto origin : origins) {
            const cv::Rect patch(origin.x,origin.y,width,width);
            if (!safe_patch(patch,center,side)) continue;
            cv::Scalar mean, deviation;
            cv::meanStdDev(reference(patch),mean,deviation);
            if (deviation[0] < 6.0) continue;
            bool duplicate = false;
            for (const auto& existing : matches)
                if (cv::norm(existing.center - cv::Point2d(origin.x + width*0.5,origin.y + width*0.5)) < width*0.5) {
                    duplicate = true; break;
                }
            if (duplicate) continue;
            if (const auto measured = measure_patch(reference,current,patch,0,center,side,0.78))
                matches.push_back(*measured);
        }
    }
    // 两个空间分散、相互独立的运动簇不能互相作证；不允许回退继续挑中其中一侧。
    if (matches.size()>=4) {
        const auto coherent=[&](const PatchMatch& seed) {
            for (const auto& other : matches)
                if (cv::norm(seed.center-other.center)>=side*0.25 &&
                    cv::norm(seed.shift-other.shift)<=side*kAgreementRatio) return true;
            return false;
        };
        for (const auto& a : matches) for (const auto& b : matches)
            if (cv::norm(a.shift-b.shift)>side*0.1 && coherent(a) && coherent(b)) {
                Match conflict;
                conflict.motion_conflict=true;
                conflict.error="不同区域存在相互冲突的运动，请确认站位和画面";
                conflict.patch_mode="conflicting_motion";
                conflict.patch_count=static_cast<int>(matches.size());
                return conflict;
            }
    }
    auto combined = combine_consensus(matches,side);
    combined.candidate_count = candidate_count;
    combined.selected_count = static_cast<int>(selected.size());
    if (combined.patch_mode == "legacy") combined.patch_mode = "hf_consensus";
    // 高频路径只负责“更好的选块”；一旦候选块无法形成唯一共识，必须回到
    // 已验证的旧纹理匹配，而不是让一次选块失败直接把整个找点判死。旧路径
    // 仍会经过原有相关峰/歧义/ECC 门，云彩场景若旧路径也歧义仍会失败。
    if (!combined.valid) {
        auto fallback = match_legacy(reference,current,center,target_offset,"fallback_texture");
        fallback.hf_mean = combined.hf_mean;
        fallback.candidate_count = candidate_count;
        fallback.selected_count = static_cast<int>(selected.size());
        if (fallback.valid) return fallback;
        auto rotation=match_rotation(reference,current,reference_magnitude,center,target_offset);
        if (rotation.valid) return rotation;
        auto wide = match_wide(reference,current,center,target_offset);
        if (wide.valid) return wide;
        return fallback;
    }
    combined = refine_match(reference,current,combined,center,target_offset);
    if (combined.valid) combined.patch_mode = "hf_consensus";
    else {
        auto fallback = match_legacy(reference,current,center,target_offset,"fallback_texture");
        fallback.hf_mean = combined.hf_mean;
        fallback.candidate_count = candidate_count;
        fallback.selected_count = static_cast<int>(selected.size());
        if (fallback.valid) return fallback;
        auto rotation = match_rotation(reference,current,reference_magnitude,center,target_offset);
        if (rotation.valid) return rotation;
        auto wide = match_wide(reference,current,center,target_offset);
        if (wide.valid) return wide;
    }
    return combined;
}
struct CaptureCloser {
    ICapture* capture = nullptr;
    ~CaptureCloser() { if (capture) capture->close(); }
};
class SharedCapture final : public ICapture {
public:
    explicit SharedCapture(std::function<CaptureStatus(CapturedFrame&)> grab):grab_(std::move(grab)) {}
    bool open() noexcept override { return true; }
    CaptureStatus grab(CapturedFrame& frame) noexcept override {
        try { return grab_(frame); } catch (...) { return CaptureStatus::FAILURE; }
    }
    void close() noexcept override {}
    CaptureStatus status() const noexcept override { return CaptureStatus::READY; }
    std::string last_error() const override { return "Runtime画面借用已结束"; }
private:
    std::function<CaptureStatus(CapturedFrame&)> grab_;
};
}

Result detail::run_with_dependencies(const Reference& reference, const AppConfig& config,
    std::shared_ptr<IMouseController> device, std::atomic_bool& canceled, bool verify_only,
    std::function<bool()> permitted, const Dependencies& dependencies) noexcept {
    Result result;
    Clock::time_point started{};
    std::uint64_t frames = 0, commands = 0, clock_rejections = 0;
    bool physical_motion_observed = false;
    try {
        if (!dependencies.create_capture || !dependencies.now || !dependencies.sleep || !dependencies.source)
            throw std::runtime_error("对齐运行依赖不完整");
        started = dependencies.now();
        const auto deadline = started + kRunDuration;
        result.evidence = {{"reference_revision",reference.revision},{"verify_only",verify_only},
            {"samples",nlohmann::json::array()},{"command_log",nlohmann::json::array()}};
        if (!device || !device->output_owner_exclusive() || device->status() != MouseStatus::READY ||
            config.mouse.backend != MouseBackend::KMBOX_NET || !config.mouse.allow_send_input)
            throw std::runtime_error("对齐需要现有独占KMBOX设备及有效输出许可");
        if (!verify_only && !permitted) throw std::runtime_error("缺少对齐任务输出许可回调");
        if (!std::isfinite(config.aim.counts_per_pixel_x) || config.aim.counts_per_pixel_x <= 0 ||
            !std::isfinite(config.aim.counts_per_pixel_y) || config.aim.counts_per_pixel_y <= 0 ||
            !std::isfinite(config.aim.max_counts_per_frame) || config.aim.max_counts_per_frame < 1 ||
            !std::isfinite(config.aim.control_delay_ms) || config.aim.control_delay_ms < 0 ||
            config.aim.control_delay_ms > 1000 || config.mouse.kmbox_command_timeout_ms <= 0 ||
            config.mouse.kmbox_command_timeout_ms > 1000)
            throw std::runtime_error("对齐所需的像素换算、限幅或延时参数无效");
        if (!std::isfinite(config.grenade_alignment.max_error_px) ||
            config.grenade_alignment.max_error_px <= 0 || config.grenade_alignment.max_error_px > 64 ||
            !std::isfinite(config.grenade_alignment.comfort_error_px) ||
            config.grenade_alignment.comfort_error_px <= 0 ||
            config.grenade_alignment.comfort_error_px > config.grenade_alignment.max_error_px)
            throw std::runtime_error("对齐误差容限配置无效");
        const double alignedRatio = config.grenade_alignment.max_error_px / 320.0;
        const double comfortableAlignedRatio = config.grenade_alignment.comfort_error_px / 320.0;
        const auto reference_gray = reference_roi(reference);
        const auto wide_reference = prepare_wide_reference(reference);
        const auto& g = reference.geometry;
        const cv::Point2d center((g.source_width*0.5-g.roi_x)/g.scale_x,
                                 (g.source_height*0.5-g.roi_y)/g.scale_y);
        if (!std::isfinite(reference.target.x) || !std::isfinite(reference.target.y) ||
            center.x < 0 || center.y < 0 || center.x >= 320 || center.y >= 320 ||
            reference.target.x < 0 || reference.target.y < 0 || reference.target.x >= 320 || reference.target.y >= 320)
            throw std::runtime_error("当前ROI没有包含有效视轴或参考目标点");
        source_context::SourceContextSnapshot initial_source;
        InputReportCursor motion_cursor;
        InputReportBatch baseline;
        const bool reports_available = device->read_movement_reports(motion_cursor,baseline) && baseline.subscribed;
        if (reports_available) motion_cursor = {baseline.epoch,baseline.final_sequence};
        const auto check_permission = [&]() {
            if (canceled.load() || (permitted && !permitted())) {
                result.canceled = true; throw std::runtime_error("对齐已取消或方案许可已撤回");
            }
            InputSnapshot input;
            if (!device->poll_input(input) || !input.state_valid || !device->output_owner_exclusive() ||
                device->status() != MouseStatus::READY)
                throw std::runtime_error("对齐期间设备输入失效");
            for (int key : config.keyboard.emergency_virtual_keys)
                if (key > 0 && key < 256 && input.virtual_keys[static_cast<std::size_t>(key)]) {
                    result.canceled = true;result.emergency_stop=true;
                    throw std::runtime_error("急停键取消对齐");
                }
            if (config.keyboard.grenade_assist_enabled)
                for (int key : config.keyboard.grenade_cancel_virtual_keys)
                    if (key>0 && key<256 && input.virtual_keys[static_cast<std::size_t>(key)]) {
                        result.canceled=true;throw std::runtime_error("道具取消键已停止本次对齐");
                    }
            for (int key : {0x57,0x41,0x53,0x44,0x20,0x01,0x02})
                if (input.virtual_keys[static_cast<std::size_t>(key)]) {
                    result.canceled = true; throw std::runtime_error("检测到手动移动或按钮输入，对齐已取消");
                }
            if (reports_available) {
                InputReportBatch events;
                if (!device->read_movement_reports(motion_cursor,events) || !events.subscribed || events.gap || events.dropped_count)
                    throw std::runtime_error("物理鼠标监听发生缺口，对齐已停止");
                for (std::size_t index=0;index<events.count;++index) {
                    const auto& event=events.events[index];
                    if (event.physical_source_verified && event.motion_semantics==InputMotionSemantics::RELATIVE_COUNTS) {
                        physical_motion_observed = true;
                        if (event.raw_x || event.raw_y || event.raw_wheel || event.wasd_mask || event.mouse_buttons) {
                            result.canceled=true; throw std::runtime_error("手动键鼠输入取消对齐");
                        }
                    }
                }
            }
            const auto source = dependencies.source ? dependencies.source() : source_context::disabled_focused_snapshot();
            if (!source.available || !source.focused || source.session_id == 0)
                throw std::runtime_error("焦点状态已失效");
            if (initial_source.session_id == 0) initial_source = source;
            if (source.session_id != initial_source.session_id ||
                source.control_safety_epoch != initial_source.control_safety_epoch)
                throw std::runtime_error("焦点会话已变化，对齐已停止");
        };
        check_permission();
        auto capture_config=config.capture;
        if (capture_config.enable_d3d11_cuda_interop || capture_config.enable_d3d11_directml_interop)
            throw std::runtime_error("道具对齐需要CPU图像，当前GPU专用采集配置不适用");
        // NDI发现和首次连接是异步过程；沿用源配置，由整次任务期限限制等待。
        capture_config.ndi_receive_timeout_ms=std::min(capture_config.ndi_receive_timeout_ms,50);
        capture_config.acquire_timeout_ms=std::min(capture_config.acquire_timeout_ms,50);
        capture_config.udp_read_timeout_ms=std::min(capture_config.udp_read_timeout_ms,50);
        auto capture=dependencies.create_capture(capture_config);
        if (!capture) throw std::runtime_error("无法创建道具采集器");
        CaptureCloser closer{capture.get()};
        if (!capture->open()) throw std::runtime_error("道具采集启动失败："+capture->last_error());
        std::uint64_t last_sequence=0, receiver_generation=0, source_session=0;
        std::int64_t last_source_timestamp=0;
        auto last_source_time=Clock::time_point{}, last_fresh=dependencies.now(), stable_since=Clock::time_point{};
        auto initial_frame_wait=Clock::time_point{};
        bool using_source_clock=false;
        auto observe_after=started;
        // 在对齐开始前一次性加载实测人手 10-bin 速度包络（缺失/非法自动回退默认包络），零热路径 I/O。
        const auto active_human_envelope = detail::load_human_velocity_envelope();
        double best_error=std::numeric_limits<double>::infinity();
        auto last_progress=dependencies.now();
        const auto in_flight_wait_limit = config.capture.backend != CaptureBackend::DESKTOP_DUPLICATION
            ? kNetworkInFlightWaitLimit : kLocalInFlightWaitLimit;
        bool awaiting_move_effect = false;
        bool wide_reference_used = false;
        bool cliff_probe_attempted = false;
        cv::Point2d move_origin_error{};
        Clock::time_point move_sent_at{};
        // 物理鼠标换算基线：优先采用已标定的 plant_source_pixels_per_count_y（如 0.5215 px/count -> 1.92 counts/px），
        // 避免误用 Aim 比例增益 counts_per_pixel（~0.40）导致每步仅收敛 15% 而呈现“一段一段走”；
        // 并在首次观测到有效画面位移后在线平滑自校准（有界夹紧至 [0.5x, 5.0x]），兼容未标定场景。
        const bool has_plant_scale = std::isfinite(config.aim.plant_source_pixels_per_count_y) &&
            config.aim.plant_source_pixels_per_count_y > 0.05f &&
            config.aim.plant_source_pixels_per_count_y < 10.0f;
        const double base_cpp_y = has_plant_scale
            ? (1.0 / static_cast<double>(config.aim.plant_source_pixels_per_count_y))
            : static_cast<double>(config.aim.counts_per_pixel_y);
        const double base_cpp_x = has_plant_scale
            ? (base_cpp_y * (static_cast<double>(config.aim.counts_per_pixel_x) /
                             static_cast<double>(config.aim.counts_per_pixel_y)))
            : static_cast<double>(config.aim.counts_per_pixel_x);
        double eff_cpp_x = base_cpp_x;
        double eff_cpp_y = base_cpp_y;
        int last_sent_x = 0, last_sent_y = 0;
        bool has_last_sent = false;
        std::string last_cmd_patch_mode;
        int mode_flip_skips = 0;
        int stable_frames=0;
        bool settling=dependencies.settle_before_alignment&&!verify_only;
        int settling_frames=0;
        auto settling_since=Clock::time_point{};
        cv::Point2d settling_min{},settling_max{};
        while (dependencies.now()<deadline) {
            check_permission();
            CapturedFrame frame;
            const auto status=capture->grab(frame);
            if (status!=CaptureStatus::FRAME && status!=CaptureStatus::NO_FRAME && status!=CaptureStatus::READY)
                throw std::runtime_error("道具采集断流或失败："+capture->last_error());
            const auto now=dependencies.now();
            if (status!=CaptureStatus::FRAME || frame.timing.sequence<=last_sequence) {
                const auto wait_since=frames?last_fresh:initial_frame_wait;
                if (last_sequence && wait_since!=Clock::time_point{} && now-wait_since>kNoFrameDuration)
                    throw std::runtime_error("未收到新的道具画面，对齐已停止");
                dependencies.sleep(2ms); continue;
            }
            if (!geometry_matches(reference,frame)) throw std::runtime_error("当前画面与参考图的ROI或分辨率不一致");
            const auto& timing=frame.timing;
            if (frames && timing.receiver_generation!=receiver_generation)
                throw std::runtime_error("采集器已重连，对齐已停止");
            receiver_generation=timing.receiver_generation;
            last_sequence=timing.sequence;
            if (initial_frame_wait==Clock::time_point{}) initial_frame_wait=now;
            const bool network=config.capture.backend!=CaptureBackend::DESKTOP_DUPLICATION;
            // 已确认的源会话不能被暂时缺失的ID覆盖；换代也不能借暖机帧继续。
            if (network && source_session && timing.source_clock_session_id &&
                source_session!=timing.source_clock_session_id)
                throw std::runtime_error("画面源时钟会话已变化");
            const bool source_clock_valid = network && !config.capture.ndi_clock_sync_url.empty() &&
                timing.source_time_timing_valid && timing.source_clock_status==SourceClockStatus::VALID &&
                timing.source_timestamp_valid && timing.source_clock_session_id!=0 &&
                std::isfinite(timing.source_clock_uncertainty_ms) && timing.source_clock_uncertainty_ms>=0 &&
                timing.source_clock_uncertainty_ms<=50;
            // 未配置源时钟或源时钟当前无效时，统一与 Aim/CameraMotion 对齐回退到本地接收时间戳。
            if (frames && source_clock_valid != using_source_clock) {
                stable_frames=0;stable_since={};
                settling_frames=0;settling_since={};
                last_source_time={};
                last_source_timestamp=0;
            }
            using_source_clock=source_clock_valid;
            const auto observed_at=source_clock_valid?timing.source_time_at:timing.captured_at;
            const auto uncertainty=source_clock_valid?std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double,std::milli>(timing.source_clock_uncertainty_ms)):Clock::duration::zero();
            if (timing.captured_at==Clock::time_point{} || timing.captured_at>now || now-timing.captured_at>kFrameAge ||
                observed_at==Clock::time_point{} || observed_at>now || now-observed_at+uncertainty>kFrameAge)
                throw std::runtime_error("道具画面已陈旧，不能用于鼠标输出");
            if (source_clock_valid) source_session=timing.source_clock_session_id;
            if (observed_at<=last_source_time || observed_at-uncertainty<=observe_after ||
                (source_clock_valid && timing.source_timestamp<=last_source_timestamp)) {
                if (now-last_fresh>kNoFrameDuration) throw std::runtime_error("源画面没有推进，对齐已停止");
                dependencies.sleep(2ms);continue;
            }
            last_source_time=observed_at;
            if (source_clock_valid) last_source_timestamp=timing.source_timestamp;
            last_fresh=now;++frames;
            Match measured;
            try {
                measured=match(reference_gray,frame.bgr,center,reference.target-center,
                    config.grenade_alignment.hf_consensus);
                if (!measured.valid && !measured.motion_conflict && !wide_reference.empty()) {
                    auto wide=match_wide_reference(wide_reference,reference,frame.bgr);
                    if (wide.valid) {
                        measured=std::move(wide);
                        if (!wide_reference_used) {
                            wide_reference_used=true;
                            LOG_INFO("grenade_alignment",
                                "宽参考匹配接管 shift=({},{}) score={} patches={}",
                                measured.shift.x,measured.shift.y,measured.score,measured.inlier_count);
                        }
                    }
                }
            }
            catch (const cv::Exception&) {
                if (!settling) throw;
                settling_frames=0;settling_since={};dependencies.sleep(2ms);continue;
            }
            result.evidence["match"]={{"patch_mode",measured.patch_mode},
                {"candidate_count",measured.candidate_count},{"selected_count",measured.selected_count},
                {"patch_count",measured.patch_count},{"inlier_count",measured.inlier_count},
                {"inlier_ratio",measured.inlier_ratio},{"hf_mean",measured.hf_mean},
                {"cluster_residual",measured.cluster_residual},{"score",measured.score},
                {"valid",measured.valid}};
            if (!measured.valid) {
                if (!settling) throw std::runtime_error(measured.error);
                settling_frames=0;settling_since={};dependencies.sleep(2ms);continue;
            }
            if (settling) {
                const cv::Point2d minimum(std::min(settling_min.x,measured.shift.x),
                    std::min(settling_min.y,measured.shift.y));
                const cv::Point2d maximum(std::max(settling_max.x,measured.shift.x),
                    std::max(settling_max.y,measured.shift.y));
                // 姿态起步只观察共同纹理，沿用原精度与稳定时段；窗口内缓慢漂移也不能提前移动。
                if (!settling_frames || maximum.x-minimum.x>320*alignedRatio || maximum.y-minimum.y>320*alignedRatio) {
                    settling_min=settling_max=measured.shift;settling_frames=1;settling_since=observed_at;
                } else {
                    settling_min=minimum;settling_max=maximum;++settling_frames;
                }
                if (settling_frames<3 || observed_at-settling_since<kStableDuration) {
                    dependencies.sleep(2ms);continue;
                }
                settling=false;
            }
            const auto error=reference.target+measured.shift-center;
            const double normalized=std::max(std::abs(error.x)/320.0,std::abs(error.y)/320.0);
            auto& samples=result.evidence["samples"];
            if (samples.size()<128) samples.push_back({{"sequence",timing.sequence},{"error_x",error.x},
                {"error_y",error.y},{"error_roi_ratio",normalized},{"score",measured.score},
                {"patches",measured.patches},{"patch_mode",measured.patch_mode},
                {"inlier_count",measured.inlier_count},
                {"source_timing_valid",timing.source_time_timing_valid}});
            check_permission();
            if (dependencies.now()>=deadline) break;
            if (normalized<=alignedRatio && !measured.coarse_only) {
                if (verify_only || normalized<=comfortableAlignedRatio || cliff_probe_attempted ||
                    commands>=kMaximumAlignmentCommands-1) {
                    awaiting_move_effect = false;
                    if (stable_frames++==0) stable_since=observed_at;
                    if (stable_frames>=3 && observed_at-stable_since>=kStableDuration) {
                        result.aligned=true;result.verified_at=observed_at;break;
                    }
                    dependencies.sleep(2ms);continue;
                }
                // 处于 (0.28, 0.35] 悬崖带：待上一条在途指令落定后，只允许主动试探一次 1-count 步进。
                if (awaiting_move_effect) {
                    const double moved = std::max(std::abs(error.x - move_origin_error.x),
                                                  std::abs(error.y - move_origin_error.y));
                    if (moved >= kObservedMoveThresholdPixels) {
                        awaiting_move_effect = false;
                    } else if (now - move_sent_at < in_flight_wait_limit) {
                        dependencies.sleep(2ms);continue;
                    } else {
                        awaiting_move_effect = false;
                    }
                }
                cliff_probe_attempted = true;
            }
            stable_frames=0;stable_since={};
            if (verify_only) throw std::runtime_error("画面已离开参考瞄点，请再次按上键对齐");
            if (awaiting_move_effect) {
                const double moved = std::max(std::abs(error.x - move_origin_error.x),
                                              std::abs(error.y - move_origin_error.y));
                if (moved >= kObservedMoveThresholdPixels) {
                    awaiting_move_effect = false;
                    // 在线物理灵敏度自校准：仅在同模式、同向有效位移 >= 0.5px 时更新，避免模式跳变污染增益。
                    if (has_last_sent && !measured.coarse_only && measured.patch_mode == last_cmd_patch_mode) {
                        const double dpx_x = move_origin_error.x - error.x;
                        const double dpx_y = move_origin_error.y - error.y;
                        if (std::abs(last_sent_x) >= 2 && dpx_x * last_sent_x > 0.0 && std::abs(dpx_x) >= 0.5) {
                            const double measured_cpp_x = std::clamp(
                                std::abs(static_cast<double>(last_sent_x)) / (std::abs(dpx_x) * g.scale_x),
                                base_cpp_x * 0.5, base_cpp_x * 5.0);
                            eff_cpp_x = eff_cpp_x * 0.30 + measured_cpp_x * 0.70;
                        }
                        if (std::abs(last_sent_y) >= 2 && dpx_y * last_sent_y > 0.0 && std::abs(dpx_y) >= 0.5) {
                            const double measured_cpp_y = std::clamp(
                                std::abs(static_cast<double>(last_sent_y)) / (std::abs(dpx_y) * g.scale_y),
                                base_cpp_y * 0.5, base_cpp_y * 5.0);
                            eff_cpp_y = eff_cpp_y * 0.30 + measured_cpp_y * 0.70;
                        }
                        has_last_sent = false;
                    }
                } else if (now - move_sent_at < in_flight_wait_limit) {
                    // 上一条鼠标指令尚未经“设备→游戏→采集/NDI”闭环回传到画面，
                    // 等待在途响应落定而不补发第二条重复指令，消除末段 2-count 过冲与乒乓震荡。
                    dependencies.sleep(2ms);
                    continue;
                } else {
                    awaiting_move_effect = false;
                }
            }
            // 防止 hf_consensus 与 fallback_texture 边界交替闪烁导致 ±1 count 反向乒乓：
            // 当上一步为 hf_consensus、本帧短暂回落至 fallback_texture 且误差反向跳变 > 2px 时，最多等待 2 帧复稳。
            if (commands && last_cmd_patch_mode == "hf_consensus" &&
                measured.patch_mode == "fallback_texture" && mode_flip_skips < 2) {
                const bool flip_x = (last_sent_x != 0) && (error.x * move_origin_error.x < 0.0) &&
                    (std::abs(error.x - move_origin_error.x) > 2.0);
                const bool flip_y = (last_sent_y != 0) && (error.y * move_origin_error.y < 0.0) &&
                    (std::abs(error.y - move_origin_error.y) > 2.0);
                if (flip_x || flip_y) {
                    ++mode_flip_skips;
                    dependencies.sleep(2ms);
                    continue;
                }
            }
            mode_flip_skips = 0;
            // 同一反向增大门按轴复核，防止原来较大的另一轴掩盖视角突变。
            const double increased=std::max(std::abs(error.x)-std::abs(move_origin_error.x),
                                            std::abs(error.y)-std::abs(move_origin_error.y));
            if (commands && increased/320.0>0.025)
                throw std::runtime_error("对齐误差反向增大，请核对鼠标换算或手动移动");
            if (normalized<best_error-0.5/320.0) {best_error=normalized;last_progress=now;}
            if (commands && now-last_progress>500ms)
                throw std::runtime_error("鼠标输出后未观察到持续接近瞄点，已停止");
            if (commands>=kMaximumAlignmentCommands) throw std::runtime_error("本次对齐已达到步数上限");
            const auto remaining=deadline-dependencies.now();
            if (remaining<std::chrono::milliseconds(config.mouse.kmbox_command_timeout_ms+100)) break;
            const double max_axis_px = std::max(std::abs(error.x), std::abs(error.y));
            const double limit = std::floor(config.aim.max_counts_per_frame);
            const bool use_human_stroke = (limit >= 6.0) ? (normalized > kSmoothMoveThreshold) : (normalized > 0.06);
            const double gain = use_human_stroke ? 0.86 : (max_axis_px > 3.0 ? 0.75 : 0.60);
            double dx = error.x * g.scale_x * eff_cpp_x * gain;
            double dy = error.y * g.scale_y * eff_cpp_y * gain;
            const double stroke_limit = (use_human_stroke && limit >= 6.0) ? (limit * 6.0) : limit;
            const double norm = std::hypot(dx, dy);
            if (norm > stroke_limit) { dx *= stroke_limit / norm; dy *= stroke_limit / norm; }
            if (!std::isfinite(dx) || !std::isfinite(dy) ||
                std::abs(dx) > std::numeric_limits<int>::max() - 1.0 ||
                std::abs(dy) > std::numeric_limits<int>::max() - 1.0)
                throw std::runtime_error("对齐鼠标换算超出整数范围");
            int ix = static_cast<int>(std::round(dx)), iy = static_cast<int>(std::round(dy));
            if (ix == 0 && iy == 0) {
                if (std::abs(error.x) >= std::abs(error.y)) ix = error.x > 0 ? 1 : -1;
                else iy = error.y > 0 ? 1 : -1;
            }
            while (std::hypot(ix, iy) > stroke_limit) {
                if (std::abs(ix) >= std::abs(iy)) ix += ix > 0 ? -1 : 1;
                else iy += iy > 0 ? -1 : 1;
            }
            check_permission();
            const double stroke_norm = std::hypot(ix, iy);
            const int max_axis_counts = std::max(std::abs(ix), std::abs(iy));
            if (use_human_stroke && max_axis_counts > 1) {
                // 按实测人手 10-bin 速度包络积分分配微步，每微步严格 <= limit 且以 4ms 节拍发包，
                // 既保留人手加速-峰值-减速丝滑手感，又把大/中偏移一次连贯收敛到位。
                const int min_steps_for_limit = std::max(2, static_cast<int>(std::ceil(stroke_norm / std::max(1.0, limit * 0.65))));
                const int chunk_count = std::min(max_axis_counts,
                    std::clamp(std::max(min_steps_for_limit, static_cast<int>(std::ceil(stroke_norm / std::max(2.0, limit * 0.45)))), 3, 16));
                int sent_x = 0, sent_y = 0;
                for (int step = 1; step <= chunk_count; ++step) {
                    const double frac = (step == chunk_count)
                        ? 1.0
                        : detail::human_envelope_cdf(
                              static_cast<double>(step) / static_cast<double>(chunk_count),
                              active_human_envelope);
                    int target_x = static_cast<int>(std::llround(static_cast<double>(ix) * frac));
                    int target_y = static_cast<int>(std::llround(static_cast<double>(iy) * frac));
                    int chunk_x = target_x - sent_x, chunk_y = target_y - sent_y;
                    while (std::hypot(chunk_x, chunk_y) > limit) {
                        if (std::abs(chunk_x) >= std::abs(chunk_y)) chunk_x += chunk_x > 0 ? -1 : 1;
                        else chunk_y += chunk_y > 0 ? -1 : 1;
                    }
                    if (step > 1) {
                        detail::wait_high_resolution(kSmoothMoveChunkInterval);
                        check_permission();
                    }
                    if (chunk_x || chunk_y) {
                        const auto receipt = device->move({chunk_x, chunk_y});
                        if (!receipt.succeeded) throw std::runtime_error("对齐鼠标命令未确认，已停止重试");
                        sent_x += chunk_x; sent_y += chunk_y;
                    }
                }
                // 若末步因单包限幅留有残余，按单包 <= limit 补齐，保证总位移精确一致。
                while (sent_x != ix || sent_y != iy) {
                    int chunk_x = ix - sent_x, chunk_y = iy - sent_y;
                    while (std::hypot(chunk_x, chunk_y) > limit) {
                        if (std::abs(chunk_x) >= std::abs(chunk_y)) chunk_x += chunk_x > 0 ? -1 : 1;
                        else chunk_y += chunk_y > 0 ? -1 : 1;
                    }
                    detail::wait_high_resolution(kSmoothMoveChunkInterval);
                    check_permission();
                    const auto receipt = device->move({chunk_x, chunk_y});
                    if (!receipt.succeeded) throw std::runtime_error("对齐鼠标命令未确认，已停止重试");
                    sent_x += chunk_x; sent_y += chunk_y;
                }
            } else {
                const auto receipt = device->move({ix, iy});
                if (!receipt.succeeded) throw std::runtime_error("对齐鼠标命令未确认，已停止重试");
            }
            ++commands;
            auto& command_log=result.evidence["command_log"];
            if (command_log.size()<64) command_log.push_back({
                {"sequence",timing.sequence},{"error_x",error.x},{"error_y",error.y},
                {"command_x",ix},{"command_y",iy},{"patch_mode",measured.patch_mode},
                {"inlier_count",measured.inlier_count}});
            awaiting_move_effect = true;
            move_origin_error = error;
            move_sent_at = dependencies.now();
            last_sent_x = ix;
            last_sent_y = iy;
            has_last_sent = true;
            last_cmd_patch_mode = measured.patch_mode;
            // ACK不是屏幕效果；后续只能消费命令完成及配置响应延时之后的新源帧。
            observe_after=move_sent_at+std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double,std::milli>(config.aim.control_delay_ms));
            dependencies.sleep(2ms);
        }
        if (!result.aligned) result.error="本次对齐超时，请手动靠近参考瞄点后重试";
    } catch (const cv::Exception&) { result.error="道具图像匹配失败，未继续输出"; }
      catch (const std::exception& error) { result.error=error.what(); }
      catch (...) { result.error="道具对齐发生未知错误，已停止"; }
    try {
        result.evidence["aligned"]=result.aligned;result.evidence["canceled"]=result.canceled;
        result.evidence["emergency_stop"]=result.emergency_stop;
        result.evidence["error"]=result.error;result.evidence["frames"]=frames;
        result.evidence["commands"]=commands;
        result.evidence["clock_rejections"]=clock_rejections;
        if (result.aligned) result.evidence["verified_at_steady_ns"]=
            std::chrono::duration_cast<std::chrono::nanoseconds>(result.verified_at.time_since_epoch()).count();
        result.evidence["physical_motion_monitor_verified"]=physical_motion_observed;
        if (dependencies.now) result.evidence["elapsed_ms"]=std::chrono::duration<double,std::milli>(dependencies.now()-started).count();
    } catch (...) {}
    return result;
}
namespace {
// 粗捕获：局部 96px 搜索失败时，用 4 块 128px 建筑纹理在更大范围内找
// 唯一一致位移。它只负责把视角带到可精修范围，输出仍受唯一峰、多块一致
// 和位移上限约束；进入范围后由原有 ECC/局部相关接管，不替代精瞄。
Match match_wide(const cv::Mat& reference, const cv::Mat& current, cv::Point2d center,
                 cv::Point2d target_offset) {
    const int side = reference.cols, width = side * 2 / 5;
    if (width < 32) return {};
    struct Coarse { cv::Point2d shift; double score = 0; };
    std::vector<Coarse> found;
    for (const auto origin : {cv::Point(16,16),cv::Point(176,16),cv::Point(16,144),cv::Point(176,144)}) {
        const cv::Rect patch(origin.x,origin.y,width,width);
        if (!safe_patch(patch,center,side)) continue;
        cv::Scalar mean, deviation;
        cv::meanStdDev(reference(patch),mean,deviation);
        if (deviation[0] < 6.0) continue;
        const int radius = static_cast<int>(side * 0.45);
        const int min_x = std::max(0,patch.x - radius), min_y = std::max(0,patch.y - radius);
        const int max_x = std::min(side - width,patch.x + radius);
        const int max_y = std::min(side - width,patch.y + radius);
        cv::Mat scores;
        cv::matchTemplate(current(cv::Rect(min_x,min_y,max_x-min_x+width,max_y-min_y+width)),
            reference(patch),scores,cv::TM_CCOEFF_NORMED);
        double best = -1, second = -1; cv::Point best_at;
        for (int y = 0; y < scores.rows; ++y)
            for (int x = 0; x < scores.cols; ++x) {
                const auto value = scores.at<float>(y,x);
                if (!std::isfinite(value) || !safe_patch({min_x+x,min_y+y,width,width},center,side)) continue;
                if (value > best) { second = best; best = value; best_at = {x,y}; }
                else if (value > second) second = value;
            }
        if (best < 0.60 || best - second < 0.06) continue;
        const cv::Point2d shift(min_x + best_at.x - patch.x, min_y + best_at.y - patch.y);
        if (std::abs(shift.x) >= side * 0.45 || std::abs(shift.y) >= side * 0.45) continue;
        found.push_back({shift,best});
    }
    if (found.size() < 2) return {};
    std::vector<Coarse> best_cluster;
    for (std::size_t seed = 0; seed < found.size(); ++seed) {
        std::vector<Coarse> cluster;
        for (const auto& value : found)
            if (std::max(std::abs(value.shift.x - found[seed].shift.x),
                         std::abs(value.shift.y - found[seed].shift.y)) <= 6.0)
                cluster.push_back(value);
        if (cluster.size() > best_cluster.size()) best_cluster = std::move(cluster);
    }
    if (best_cluster.size() < 2) return {};
    Match result;
    result.valid = true;
    result.shift = {};
    result.score = 0;
    for (const auto& value : best_cluster) {
        result.shift += value.shift;
        result.score += value.score;
    }
    result.shift *= 1.0 / static_cast<double>(best_cluster.size());
    result.score /= static_cast<double>(best_cluster.size());
    result.patch_mode = "wide_coarse";
    result.patch_count = static_cast<int>(found.size());
    result.inlier_count = static_cast<int>(best_cluster.size());
    result.inlier_ratio = static_cast<double>(best_cluster.size()) / static_cast<double>(found.size());
    result.patches = static_cast<int>(best_cluster.size());
    (void)target_offset;
    return result;
}
// 纵向大偏差回退：用已保存的全屏瞄点图做当前320 ROI的宽范围定位。
// 只扩大搜索范围，不扩大实时截图；当前帧仍来自现有320×320采集。
cv::Mat prepare_wide_reference(const Reference& reference) {
    cv::Mat result;
    const auto& g = reference.geometry;
    if (g.roi_width != 320 || g.roi_height != 320 ||
        !near(g.scale_x,1.0) || !near(g.scale_y,1.0) ||
        g.source_width < g.roi_width * 2 || g.source_height < g.roi_height * 2 ||
        reference.aim_image.empty() || reference.aim_image.type() != CV_8UC3 ||
        reference.aim_image.cols != g.source_width || reference.aim_image.rows != g.source_height)
        return {};
    cv::Mat gray;
    cv::cvtColor(reference.aim_image,gray,cv::COLOR_BGR2GRAY);
    cv::GaussianBlur(gray,gray,{5,5},1.0);
    const cv::Size small(std::max(1,gray.cols/4),std::max(1,gray.rows/4));
    if (small.width < 80 || small.height < 80) return {};
    cv::resize(gray,result,small,0,0,cv::INTER_AREA);
    return result;
}
Match match_wide_reference(const cv::Mat& wide,const Reference& reference,
                           const cv::Mat& current_bgr) {
    Match failure;
    if (wide.empty() || current_bgr.empty() || current_bgr.type() != CV_8UC3 ||
        current_bgr.cols != 320 || current_bgr.rows != 320) return failure;
    const auto& g = reference.geometry;
    cv::Mat gray, small;
    cv::cvtColor(current_bgr,gray,cv::COLOR_BGR2GRAY);
    cv::GaussianBlur(gray,gray,{5,5},1.0);
    cv::resize(gray,small,{80,80},0,0,cv::INTER_AREA);
    constexpr int kScale = 4, kPatchSide = 64;
    const std::array<cv::Point,4> origins = {cv::Point{16,16},cv::Point{240,16},
                                             cv::Point{16,200},cv::Point{240,200}};
    struct Found { cv::Point2d shift; double score; };
    std::vector<Found> found;
    for (const auto& origin : origins) {
        const cv::Rect patch(origin.x/kScale,origin.y/kScale,kPatchSide/kScale,kPatchSide/kScale);
        cv::Scalar mean, deviation;
        cv::meanStdDev(small(patch),mean,deviation);
        if (!std::isfinite(deviation[0]) || deviation[0] < 3.0) continue;
        cv::Mat scores;
        cv::matchTemplate(wide,small(patch),scores,cv::TM_CCOEFF_NORMED);
        if (scores.empty()) continue;
        double best = -1, second = -1; cv::Point best_at;
        for (int y = 0; y < scores.rows; ++y)
            for (int x = 0; x < scores.cols; ++x) {
                const auto value = scores.at<float>(y,x);
                if (std::isfinite(value) && value > best) { best = value; best_at = {x,y}; }
            }
        if (best < 0.60) continue;
        constexpr int kExclusion = 6;
        for (int y = 0; y < scores.rows; ++y)
            for (int x = 0; x < scores.cols; ++x) {
                if (std::abs(x-best_at.x) <= kExclusion && std::abs(y-best_at.y) <= kExclusion) continue;
                const auto value = scores.at<float>(y,x);
                if (std::isfinite(value) && value > second) second = value;
            }
        if (best - second < 0.06) continue;
        const double found_x = static_cast<double>(best_at.x * kScale);
        const double found_y = static_cast<double>(best_at.y * kScale);
        found.push_back({cv::Point2d(static_cast<double>(origin.x)+g.roi_x-found_x,
                                     static_cast<double>(origin.y)+g.roi_y-found_y),best});
    }
    if (found.size() < 2) return failure;
    std::vector<Found> best_cluster;
    for (std::size_t seed = 0; seed < found.size(); ++seed) {
        std::vector<Found> cluster;
        for (const auto& value : found)
            if (std::max(std::abs(value.shift.x-found[seed].shift.x),
                         std::abs(value.shift.y-found[seed].shift.y)) <= 8.0)
                cluster.push_back(value);
        if (cluster.size() > best_cluster.size()) best_cluster = std::move(cluster);
    }
    if (best_cluster.size() < 2) return failure;
    Match result;
    result.valid = true;
    result.score = 0;
    for (const auto& value : best_cluster) { result.shift += value.shift; result.score += value.score; }
    result.shift *= 1.0/static_cast<double>(best_cluster.size());
    result.score /= static_cast<double>(best_cluster.size());
    double residual = 0;
    for (const auto& value : best_cluster)
        residual += (value.shift-result.shift).dot(value.shift-result.shift);
    result.cluster_residual = residual/static_cast<double>(best_cluster.size());
    result.patch_mode = "wide_reference";
    result.candidate_count = static_cast<int>(origins.size());
    result.selected_count = static_cast<int>(found.size());
    result.patch_count = static_cast<int>(found.size());
    result.inlier_count = static_cast<int>(best_cluster.size());
    result.inlier_ratio = static_cast<double>(best_cluster.size())/static_cast<double>(found.size());
    result.patches = static_cast<int>(best_cluster.size());
    return result;
}
}

Result run(const Reference& reference, const AppConfig& config,
           std::shared_ptr<IMouseController> device,std::atomic_bool& canceled,
           bool verify_only,std::function<bool()> permitted,SharedStream stream) noexcept {
    try {
        Log::register_module("grenade_alignment",LogLevel::INFO);
        const auto log_result = [&](const Result& result) {
            const auto match = result.evidence.contains("match") && result.evidence["match"].is_object()
                ? result.evidence["match"] : nlohmann::json::object();
            LOG_INFO("grenade_alignment",
                "道具对齐结束 aligned={} canceled={} verify_only={} patch_mode={} candidates={} selected={} inliers={}",
                result.aligned,result.canceled,verify_only,match.value("patch_mode",std::string{}),
                match.value("candidate_count",0),match.value("selected_count",0),match.value("inlier_count",0));
        };
        if (stream.grab) {
            detail::Dependencies dependencies{
                [&](const CaptureConfig&){return std::make_unique<SharedCapture>(stream.grab);},
                []{return Clock::now();},
                [](std::chrono::milliseconds duration){
                    detail::wait_high_resolution(std::chrono::duration_cast<std::chrono::microseconds>(duration));
                },
                stream.source ? stream.source : []{return source_context::disabled_focused_snapshot();},
                stream.settle_before_alignment};
            auto result = detail::run_with_dependencies(reference,config,std::move(device),canceled,
                verify_only,std::move(permitted),dependencies);
            log_result(result);
            return result;
        }
        detail::Dependencies dependencies{
            [](const CaptureConfig& value){return create_capture(value);},
            []{return Clock::now();},
            [](std::chrono::milliseconds duration){
                detail::wait_high_resolution(std::chrono::duration_cast<std::chrono::microseconds>(duration));
            },
            []{return source_context::disabled_focused_snapshot();},
            stream.settle_before_alignment};
        auto result=detail::run_with_dependencies(reference,config,std::move(device),canceled,
            verify_only,std::move(permitted),dependencies);
        log_result(result);
        return result;
    } catch (...) { return {false,false,"道具对齐初始化失败",nlohmann::json::object()}; }
}
ImageProbe probe_image(const Reference& reference,const AppConfig& config,
                       SharedStream stream) noexcept {
    ImageProbe result;
    try {
        if (!stream.grab) return result;
        const auto reference_gray = reference_roi(reference);
        const auto wide_reference = prepare_wide_reference(reference);
        const auto& g = reference.geometry;
        const cv::Point2d center((g.source_width*0.5-g.roi_x)/g.scale_x,
                                 (g.source_height*0.5-g.roi_y)/g.scale_y);
        if (!std::isfinite(center.x) || !std::isfinite(center.y) ||
            center.x < 0 || center.y < 0 || center.x >= 320 || center.y >= 320)
            return result;
        // 先丢弃调用时已存在的旧帧，再等一帧新的：用户/姿态刚改变画面时，
        // 不能拿上一帧的位移判断当前画面是否有可用纹理。
        { CapturedFrame ignored; (void)stream.grab(ignored); }
        const auto wait_until=Clock::now()+kFrameAge;
        CapturedFrame frame;
        bool got=false;
        while (Clock::now()<wait_until) {
            CapturedFrame candidate;
            if (stream.grab(candidate)==CaptureStatus::FRAME) {
                frame=std::move(candidate);got=true;break;
            }
            detail::wait_high_resolution(std::chrono::milliseconds(2));
        }
        if (!got || !geometry_matches(reference,frame)) return result;
        const auto now=Clock::now();
        const auto& timing=frame.timing;
        const bool network=config.capture.backend!=CaptureBackend::DESKTOP_DUPLICATION;
        const bool source_clock_valid=network && !config.capture.ndi_clock_sync_url.empty() &&
            timing.source_time_timing_valid && timing.source_clock_status==SourceClockStatus::VALID &&
            timing.source_timestamp_valid && timing.source_clock_session_id!=0 &&
            std::isfinite(timing.source_clock_uncertainty_ms) &&
            timing.source_clock_uncertainty_ms>=0 && timing.source_clock_uncertainty_ms<=50;
        const auto observed_at=source_clock_valid?timing.source_time_at:timing.captured_at;
        const auto uncertainty=source_clock_valid?
            std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double,std::milli>(timing.source_clock_uncertainty_ms)):
            Clock::duration::zero();
        if (timing.captured_at==Clock::time_point{} || timing.captured_at>now ||
            now-timing.captured_at>kFrameAge || observed_at==Clock::time_point{} ||
            observed_at>now || now-observed_at+uncertainty>kFrameAge)
            return result;
        Match measured=match(reference_gray,frame.bgr,center,reference.target-center,
            config.grenade_alignment.hf_consensus);
        if (!measured.valid && !measured.motion_conflict && !wide_reference.empty()) {
            auto wide=match_wide_reference(wide_reference,reference,frame.bgr);
            if (wide.valid) measured=std::move(wide);
        }
        if (!measured.valid) return result;
        result.valid=true;
        result.shift=measured.shift;
        result.error=reference.target+measured.shift-center;
        result.patch_mode=measured.patch_mode;
        result.score=measured.score;
    } catch (...) {}
    return result;
}
}
