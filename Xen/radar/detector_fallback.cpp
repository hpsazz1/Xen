#include "radar/detector_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace radar {
namespace detail {

TipGeometry tip_geometry(const cv::Mat& frame, const cv::Mat& white_labels,
                         const Blob& tip, double base_distance) {
    TipGeometry result;
    std::vector<cv::Point2f> pixels;
    for (int y = tip.box.y; y < tip.box.y + tip.box.height; ++y) {
        if (y < 0 || y >= white_labels.rows) continue;
        const auto* row = white_labels.ptr<int>(y);
        for (int x = tip.box.x; x < tip.box.x + tip.box.width; ++x) {
            if (x < 0 || x >= white_labels.cols || row[x] != tip.label) continue;
            pixels.emplace_back(static_cast<float>(x) + 0.5f,
                                static_cast<float>(y) + 0.5f);
        }
    }
    if (pixels.size() < 4) return result;
    std::vector<cv::Point2f> hull;
    cv::convexHull(pixels, hull);
    if (hull.size() < 3) return result;
    // 三角形底边是三条边中最长的一条；用凸包直径（最远两点）找底边，避免
    // 二值/抗锯齿边界把同一条底边拆成多个近似共线的凸包短边而误选侧边。
    double best_length = -1;
    cv::Point2f base_a{}, base_b{};
    for (std::size_t i = 0; i < hull.size(); ++i) {
        for (std::size_t j = i + 1; j < hull.size(); ++j) {
            const double length = cv::norm(hull[j] - hull[i]);
            if (length > best_length) {
                best_length = length;
                base_a = hull[i];
                base_b = hull[j];
            }
        }
    }
    if (best_length < 3.0) return result;
    const cv::Point2f base_mid = (base_a + base_b) * 0.5f;
    const cv::Point2f base_dir = (base_b - base_a) / static_cast<float>(best_length);
    const cv::Point2f normal(-base_dir.y, base_dir.x);
    double farthest = -1;
    cv::Point2f apex{};
    for (const auto& point : hull) {
        const double distance = std::abs(
            double(point.x - base_mid.x) * normal.x + double(point.y - base_mid.y) * normal.y);
        if (distance > farthest) { farthest = distance; apex = point; }
    }
    if (farthest < 2.0) return result;
    cv::Point2f arrow = apex - base_mid;
    const double arrow_length = cv::norm(arrow);
    if (arrow_length < 1e-6) return result;
    arrow *= static_cast<float>(1.0 / arrow_length);
    const cv::Point2d predicted(base_mid.x - arrow.x * base_distance,
                                base_mid.y - arrow.y * base_distance);
    std::vector<cv::Vec3d> samples;
    const int cx = std::clamp(static_cast<int>(std::lround(predicted.x)), 0, frame.cols - 1);
    const int cy = std::clamp(static_cast<int>(std::lround(predicted.y)), 0, frame.rows - 1);
    result.sample_center = {cx,cy};
    for (int dy = -5; dy <= 5; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= frame.rows) continue;
        const auto* row = frame.ptr<cv::Vec3b>(y);
        for (int dx = -5; dx <= 5; ++dx) {
            if (dx * dx + dy * dy > 25) continue;
            const int x = cx + dx;
            if (x < 0 || x >= frame.cols) continue;
            const auto pixel = row[x];
            const int low = std::min({pixel[0], pixel[1], pixel[2]});
            const int high = std::max({pixel[0], pixel[1], pixel[2]});
            if (high - low <= 45 || high <= 90) continue;
            samples.push_back({double(pixel[0]), double(pixel[1]), double(pixel[2])});
        }
    }
    if (samples.size() < 4) return result;
    for (int channel = 0; channel < 3; ++channel) {
        std::vector<double> values;
        values.reserve(samples.size());
        for (const auto& sample : samples) values.push_back(sample[channel]);
        std::sort(values.begin(), values.end());
        result.marker_seed[channel] = values[values.size() / 2];
    }
    result.valid = true;
    return result;
}
double bgr_distance(const cv::Vec3d& a, const cv::Vec3d& b) noexcept {
    const double db = a[0] - b[0], dg = a[1] - b[1], dr = a[2] - b[2];
    return std::sqrt(db * db + dg * dg + dr * dr);
}

// 静态底图差分下的 90° FOV 视野光锥净增亮得分（全地图仅自身图标前方恒定射出该半透明白锥）。
double compute_diff_fov_cone_score(const cv::Mat& frame, const cv::Mat& bg_gray,
                                   const cv::Point2d& circle_center,
                                   const cv::Point2d& tip_point) {
    if (frame.empty() || bg_gray.empty() || bg_gray.type() != CV_8U ||
        bg_gray.size() != frame.size()) return 0.0;
    const double vx = tip_point.x - circle_center.x;
    const double vy = tip_point.y - circle_center.y;
    const double vn = std::hypot(vx, vy);
    if (vn < 1e-6) return 0.0;
    const double ux = vx / vn, uy = vy / vn;
    constexpr int kRadius = 78;
    const int cx = static_cast<int>(std::lround(circle_center.x));
    const int cy = static_cast<int>(std::lround(circle_center.y));
    const int x0 = std::max(0, cx - kRadius);
    const int x1 = std::min(frame.cols - 1, cx + kRadius);
    const int y0 = std::max(0, cy - kRadius);
    const int y1 = std::min(frame.rows - 1, cy + kRadius);
    std::vector<double> cone_diffs;
    std::vector<double> wing_diffs;
    cone_diffs.reserve(1024);
    wing_diffs.reserve(2048);
    // 2px 步长下采样保持中位数几乎无损且单候选耗时 <0.1ms。
    for (int y = y0; y <= y1; y += 2) {
        const auto* src_row = frame.ptr<cv::Vec3b>(y);
        const auto* bg_row = bg_gray.ptr<unsigned char>(y);
        const double dy = static_cast<double>(y) - circle_center.y;
        for (int x = x0; x <= x1; x += 2) {
            const double dx = static_cast<double>(x) - circle_center.x;
            const double rr2 = dx * dx + dy * dy;
            if (rr2 < 22.0 * 22.0 || rr2 > 75.0 * 75.0) continue;
            const auto& px = src_row[x];
            const int low = std::min({px[0], px[1], px[2]});
            const int high = std::max({px[0], px[1], px[2]});
            if (high - low > 45) continue; // 排除彩色玩家圆盘与黄色脚步圈
            const double rr = std::sqrt(rr2);
            const double cos_a = (dx * ux + dy * uy) / rr;
            const double luma = (static_cast<double>(px[0]) + px[1] + px[2]) / 3.0;
            const double diff = luma - static_cast<double>(bg_row[x]);
            if (cos_a >= 0.78) cone_diffs.push_back(diff);
            else if (cos_a <= 0.45) wing_diffs.push_back(diff);
        }
    }
    if (cone_diffs.size() < 20 || wing_diffs.size() < 20) return 0.0;
    return median(std::move(cone_diffs)) - median(std::move(wing_diffs));
}

// 在单个白尖附近的 64x64 局部窗口内按指定颜色种子分割独立圆盘；
// 同时解决：淡青蓝擦边、背 C4 残月圆盘、以及两名不同颜色玩家贴身粘连成大色块的问题。
LocalColorMatch extract_local_color_circle(const cv::Mat& frame, const Blob& tip,
                                           const cv::Vec3d& seed, double color_tol,
                                           bool allow_partial_c4, const cv::Mat& denoise) {
    LocalColorMatch out;
    constexpr int kHalf = 34;
    const int tx = static_cast<int>(std::lround(tip.center.x));
    const int ty = static_cast<int>(std::lround(tip.center.y));
    const int x0 = std::max(0, tx - kHalf);
    const int y0 = std::max(0, ty - kHalf);
    const int x1 = std::min(frame.cols, tx + kHalf + 1);
    const int y1 = std::min(frame.rows, ty + kHalf + 1);
    const int rw = x1 - x0, rh = y1 - y0;
    if (rw < 12 || rh < 12) return out;
    cv::Mat raw_roi(rh, rw, CV_8U, cv::Scalar(0));
    for (int y = 0; y < rh; ++y) {
        const auto* src = frame.ptr<cv::Vec3b>(y0 + y);
        auto* dst = raw_roi.ptr<unsigned char>(y);
        for (int x = 0; x < rw; ++x) {
            const auto& px = src[x0 + x];
            const int low = std::min({px[0], px[1], px[2]});
            const int high = std::max({px[0], px[1], px[2]});
            if (low >= 225 && high - low <= 18) continue;
            if (high - low <= 40 || high <= 95) continue;
            const double db = double(px[0]) - seed[0];
            const double dg = double(px[1]) - seed[1];
            const double dr = double(px[2]) - seed[2];
            if (std::sqrt(db * db + dg * dg + dr * dr) <= color_tol) dst[x] = 255;
        }
    }
    const auto try_mask = [&](const cv::Mat& mask) -> bool {
        cv::Mat roi_labels;
        const auto blobs = components(mask, roi_labels);
        const int min_area = allow_partial_c4 ? 42 : 70;
        const double min_fill = allow_partial_c4 ? 0.25 : 0.48;
        const double min_aspect = allow_partial_c4 ? 0.50 : 0.62;
        const double max_aspect = allow_partial_c4 ? 2.00 : 1.60;
        double best_dist = 1e9;
        const Blob* best = nullptr;
        for (const auto& b : blobs) {
            if (b.area < min_area || b.area > 520) continue;
            if (b.box.width < 7 || b.box.width > 32 || b.box.height < 7 || b.box.height > 32) continue;
            const double fill = static_cast<double>(b.area) /
                static_cast<double>(std::max(1, b.box.width * b.box.height));
            if (fill < min_fill) continue;
            const double aspect = static_cast<double>(b.box.width) / static_cast<double>(b.box.height);
            if (aspect < min_aspect || aspect > max_aspect) continue;
            const cv::Point2d global_center(b.center.x + x0, b.center.y + y0);
            const double dist = cv::norm(global_center - tip.center);
            if (dist < 6.5 || dist > 19.0) continue;
            if (dist < best_dist) { best_dist = dist; best = &b; }
        }
        if (!best) return false;
        cv::Mat full_labels(frame.size(), CV_32S, cv::Scalar(0));
        for (int y = 0; y < rh; ++y) {
            const auto* src = roi_labels.ptr<int>(y);
            auto* dst = full_labels.ptr<int>(y0 + y);
            for (int x = 0; x < rw; ++x)
                if (src[x] == best->label) dst[x0 + x] = 1;
        }
        Blob global = *best;
        global.label = 1;
        global.box.x += x0;
        global.box.y += y0;
        global.center.x += x0;
        global.center.y += y0;
        global.enclosing_center.x += x0;
        global.enclosing_center.y += y0;
        cv::Vec3d core;
        if (!marker_core_color(frame, full_labels, 1, global.box, core)) core = seed;
        out.valid = true;
        out.circle = global;
        out.labels = std::move(full_labels);
        out.color = core;
        return true;
    };
    cv::Mat opened;
    cv::morphologyEx(raw_roi, opened, cv::MORPH_OPEN, denoise);
    if (try_mask(opened)) return out;
    if (allow_partial_c4) (void)try_mask(raw_roi);
    return out;
}

MultiCandidateSelection select_multi_candidate(
        const cv::Mat& frame,
        const cv::Mat& white_labels,
        const cv::Mat& color_labels,
        const cv::Mat& denoise,
        const std::vector<Blob>& tips,
        const std::vector<Blob>& circles,
        const DetectOptions& options,
        Detection& result) {
    MultiCandidateSelection sel;
    sel.handled = true;
        struct PlayerCandidate {
            Blob circle;
            Blob tip;
            cv::Mat labels;
            cv::Vec3d color{};
            double pair_dist = 0;
            double fov_score = 0;
            double cone_edge_score = 0;
            bool primary = false;
        };
        const bool has_bg = options.background_gray != nullptr &&
            !options.background_gray->empty() &&
            options.background_gray->type() == CV_8U &&
            options.background_gray->size() == frame.size();
        const cv::Vec3d locked_bgr(options.self_color_b, options.self_color_g, options.self_color_r);

        // 锁色补检允许圆盘残缺，但不能借用另一枚完整图标的白尖。
        // 反推取色若与锁色冲突，还须确认采样点属于一个独立、完整的异色圆盘。
        const auto locked_circle = [&](const Blob& tip) {
            auto local = extract_local_color_circle(frame, tip, locked_bgr, 62.0, true, denoise);
            if (local.valid) {
                const auto geometry = tip_geometry(frame, white_labels, tip, kAdaptiveMarkerBaseDistance);
                if (geometry.valid && bgr_distance(geometry.marker_seed, locked_bgr) > kAdaptiveMarkerColorThreshold) {
                    const auto other = extract_local_color_circle(
                        frame, tip, geometry.marker_seed, 62.0, false, denoise);
                    if (other.valid && other.labels.at<int>(geometry.sample_center) == other.circle.label)
                        return LocalColorMatch{};
                }
            }
            return local;
        };

        // 1. 构建 1-to-1 全部玩家候选（每个白尖至多匹配一个独立彩色圆盘）。
        std::vector<PlayerCandidate> candidates;
        candidates.reserve(tips.size());
        for (const auto& tip : tips) {
            // 同一白尖也可能靠近地图色块。只有多个合格圆盘争用时才反推圆心，
            // 不用最近质心代替图标身份。无法消歧时不把冲突圆盘交给后续精修。
            const Blob* best_c = nullptr;
            double best_d = 0;
            int matches = 0;
            for (const auto& c : circles) {
                const double d = cv::norm(c.center - tip.center);
                if (d < 7.5 || d > 18.5) continue;
                best_c = &c;
                best_d = d;
                ++matches;
            }
            if (matches > 1) {
                const auto geometry = tip_geometry(frame, white_labels, tip, kAdaptiveMarkerBaseDistance);
                if (!geometry.valid) continue;
                const int label = color_labels.at<int>(geometry.sample_center);
                const auto chosen = std::find_if(circles.begin(), circles.end(),
                    [label](const Blob& circle) { return circle.label == label; });
                if (chosen == circles.end()) continue;
                best_c = &*chosen;
                best_d = cv::norm(best_c->center - tip.center);
                if (best_d < 7.5 || best_d > 18.5) continue;
            }
            PlayerCandidate cand;
            bool found_cand = false;
            if (best_c) {
                cv::Vec3d core;
                if (marker_core_color(frame, color_labels, best_c->label, best_c->box, core)) {
                    cand.circle = *best_c;
                    cand.tip = tip;
                    cand.labels = color_labels;
                    cand.color = core;
                    cand.pair_dist = best_d;
                    cand.primary = true;
                    found_cand = true;
                }
            }
            // 若通用色块未命中（例如淡青蓝饱和度擦边、背 C4 残缺或与队友贴身粘连成大片），
            // 则先尝试已锁自身色局部切分，再走白尖反向几何采样通用局部切分。
            if (!found_cand && options.has_self_color) {
                auto loc = locked_circle(tip);
                if (loc.valid) {
                    cand.circle = loc.circle;
                    cand.tip = tip;
                    cand.labels = std::move(loc.labels);
                    cand.color = loc.color;
                    cand.pair_dist = cv::norm(cand.circle.center - tip.center);
                    cand.primary = false;
                    found_cand = true;
                }
            }
            if (!found_cand) {
                const TipGeometry geo = tip_geometry(frame, white_labels, tip, kAdaptiveMarkerBaseDistance);
                if (geo.valid) {
                    auto loc = extract_local_color_circle(frame, tip, geo.marker_seed, 62.0, true, denoise);
                    if (loc.valid) {
                        cand.circle = loc.circle;
                        cand.tip = tip;
                        cand.labels = std::move(loc.labels);
                        cand.color = loc.color;
                        cand.pair_dist = cv::norm(cand.circle.center - tip.center);
                        cand.primary = false;
                        found_cand = true;
                    }
                }
            }
            if (!found_cand) continue;
            // 按圆心去重（同一玩家若附近出现噪声小白点，只保留配对距离最接近标称 13px 的那一对）
            bool merged = false;
            for (auto& existing : candidates) {
                if (cv::norm(existing.circle.center - cand.circle.center) <= 7.0) {
                    if (std::abs(cand.pair_dist - 13.0) < std::abs(existing.pair_dist - 13.0))
                        existing = std::move(cand);
                    merged = true;
                    break;
                }
            }
            if (!merged) candidates.push_back(std::move(cand));
        }

        // 若已锁定自身色但通用路径把自身圆和队友粘在了一起导致上面没单独切出，再按自身色扫描全部白尖兜底一次。
        if (options.has_self_color) {
            bool has_self_in_cands = false;
            for (const auto& c : candidates) {
                if (bgr_distance(c.color, locked_bgr) <= 65.0) { has_self_in_cands = true; break; }
            }
            if (!has_self_in_cands) {
                for (const auto& tip : tips) {
                    auto loc = locked_circle(tip);
                    if (!loc.valid) continue;
                    PlayerCandidate cand;
                    cand.circle = loc.circle;
                    cand.tip = tip;
                    cand.labels = std::move(loc.labels);
                    cand.color = loc.color;
                    cand.pair_dist = cv::norm(cand.circle.center - tip.center);
                    cand.primary = false;
                    candidates.push_back(std::move(cand));
                    break;
                }
            }
        }

        result.candidate_players = static_cast<int>(candidates.size());

        // 2. 若有静态底图，对全部候选计算 FOV 视野光锥得分与双侧 102° 锥边几何得分。
        int best_fov_idx = -1, second_fov_idx = -1;
        int best_edge_idx = -1, second_edge_idx = -1;
        if (has_bg && !candidates.empty()) {
            for (std::size_t i = 0; i < candidates.size(); ++i) {
                const auto far_tip = farthest_point(
                    white_labels, candidates[i].tip.label, candidates[i].circle.enclosing_center,
                    candidates[i].tip.box);
                candidates[i].fov_score = compute_diff_fov_cone_score(
                    frame, *options.background_gray, candidates[i].circle.enclosing_center, far_tip);
                candidates[i].cone_edge_score = detail::spawn_cone_score(
                    frame, *options.background_gray, candidates[i].circle.enclosing_center);
            }
            for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
                if (best_fov_idx < 0 || candidates[i].fov_score > candidates[best_fov_idx].fov_score) {
                    second_fov_idx = best_fov_idx;
                    best_fov_idx = i;
                } else if (second_fov_idx < 0 || candidates[i].fov_score > candidates[second_fov_idx].fov_score) {
                    second_fov_idx = i;
                }
                if (best_edge_idx < 0 || candidates[i].cone_edge_score > candidates[best_edge_idx].cone_edge_score) {
                    second_edge_idx = best_edge_idx;
                    best_edge_idx = i;
                } else if (second_edge_idx < 0 || candidates[i].cone_edge_score > candidates[second_edge_idx].cone_edge_score) {
                    second_edge_idx = i;
                }
            }
        }
        // 双侧锐利明暗锥边只属于本人视野光锥；单靠前向中值亮度易被地图亮区或自身光锥穿过队友欺骗。
        constexpr double kMinConeEdgeLock = 10.0;
        constexpr double kMinConeEdgeMargin = 3.5;
        constexpr double kMinAltConeEdge = 12.0;
        constexpr double kMinAltConeEdgeMargin = 4.5;

        // 3. 决策锁定唯一自身：
        int chosen_idx = -1;
        if (options.has_self_color) {
            // 优先匹配已锁定的本局自身颜色（CS2 5v5 队友颜色互不相同）
            int color_matches = 0;
            int best_color_idx = -1;
            double best_color_dist = 1e9;
            for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
                const double cd = bgr_distance(candidates[i].color, locked_bgr);
                if (cd <= 68.0) {
                    ++color_matches;
                    if (cd < best_color_dist) { best_color_dist = cd; best_color_idx = i; }
                }
            }
            if (color_matches == 1) {
                chosen_idx = best_color_idx;
                result.self_color_matched = true;
                if (has_bg) {
                    result.fov_cone_score = candidates[chosen_idx].fov_score;
                    double best_other = 0.0;
                    int best_other_idx = -1;
                    for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
                        if (i == chosen_idx) continue;
                        if (best_other_idx < 0 || candidates[i].fov_score > best_other) {
                            best_other = candidates[i].fov_score;
                            best_other_idx = i;
                        }
                    }
                    result.fov_cone_margin = candidates[chosen_idx].fov_score - best_other;
                    const double chosen_edge = candidates[chosen_idx].cone_edge_score;
                    double best_other_edge = 0.0;
                    int best_other_edge_idx = -1;
                    for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
                        if (i == chosen_idx) continue;
                        if (best_other_edge_idx < 0 || candidates[i].cone_edge_score > best_other_edge) {
                            best_other_edge = candidates[i].cone_edge_score;
                            best_other_edge_idx = i;
                        }
                    }
                    const bool chosen_edge_ok = chosen_edge >= kMinConeEdgeLock &&
                        (candidates.size() == 1 || (chosen_edge - best_other_edge) >= kMinConeEdgeMargin);
                    if (chosen_edge_ok && candidates[chosen_idx].fov_score >= 8.0 &&
                        (candidates.size() == 1 || result.fov_cone_margin >= 5.0)) {
                        result.fov_cone_confident = true;
                    } else if (best_other_idx >= 0 && best_other >= 12.0 &&
                               (best_other - candidates[chosen_idx].fov_score) >= 8.0 &&
                               candidates[best_other_idx].cone_edge_score >= kMinAltConeEdge &&
                               (candidates[best_other_idx].cone_edge_score - chosen_edge) >= kMinAltConeEdgeMargin &&
                               bgr_distance(candidates[best_other_idx].color, locked_bgr) > 80.0) {
                        result.alt_cone_detected = true;
                        result.alt_cone_b = static_cast<int>(std::lround(candidates[best_other_idx].color[0]));
                        result.alt_cone_g = static_cast<int>(std::lround(candidates[best_other_idx].color[1]));
                        result.alt_cone_r = static_cast<int>(std::lround(candidates[best_other_idx].color[2]));
                    }
                }
            } else {
                // 未见到已锁自身色：绝不误锁队友，仅检查是否存在持续强异色光锥（同图换局换色解锁信号）
                if (has_bg && best_fov_idx >= 0) {
                    const double top1 = candidates[best_fov_idx].fov_score;
                    const double top2 = second_fov_idx >= 0 ? candidates[second_fov_idx].fov_score : 0.0;
                    const double top1_edge = candidates[best_fov_idx].cone_edge_score;
                    const double top2_edge = (best_edge_idx == best_fov_idx)
                        ? (second_edge_idx >= 0 ? candidates[second_edge_idx].cone_edge_score : 0.0)
                        : (best_edge_idx >= 0 ? candidates[best_edge_idx].cone_edge_score : 0.0);
                    if (top1 >= 10.0 && (candidates.size() == 1 || top1 - top2 >= 6.0) &&
                        top1_edge >= kMinAltConeEdge &&
                        (candidates.size() == 1 || top1_edge - top2_edge >= kMinAltConeEdgeMargin) &&
                        bgr_distance(candidates[best_fov_idx].color, locked_bgr) > 80.0) {
                        result.alt_cone_detected = true;
                        result.alt_cone_b = static_cast<int>(std::lround(candidates[best_fov_idx].color[0]));
                        result.alt_cone_g = static_cast<int>(std::lround(candidates[best_fov_idx].color[1]));
                        result.alt_cone_r = static_cast<int>(std::lround(candidates[best_fov_idx].color[2]));
                    }
                }
                result.reason = color_matches == 0
                    ? "未检测到已锁定颜色的自身图标（防止误锁队友）"
                    : "存在多个与已锁自身色相近的图标，安全跳过";
                sel.matched = false;
                return sel;
            }
        } else if (candidates.size() == 1) {
            // 未锁色且画面只有 1 名玩家（如单人跑图或残局）：放行，并只在双侧锥边与净增亮均达标时标 confident 供锁色。
            chosen_idx = 0;
            if (has_bg) {
                result.fov_cone_score = candidates[0].fov_score;
                result.fov_cone_margin = candidates[0].fov_score;
                if (candidates[0].fov_score >= 8.0 && candidates[0].cone_edge_score >= kMinConeEdgeLock)
                    result.fov_cone_confident = true;
            }
        } else if (candidates.size() >= 2) {
            if (!has_bg) {
                result.reason = "存在多个玩家图标，等待静态底图就绪以通过视野光锥锁定自身";
                sel.matched = false;
                return sel;
            }
            const double top1 = candidates[best_fov_idx].fov_score;
            const double top2 = second_fov_idx >= 0 ? candidates[second_fov_idx].fov_score : 0.0;
            const double edge1 = best_edge_idx >= 0 ? candidates[best_edge_idx].cone_edge_score : 0.0;
            const double edge2 = second_edge_idx >= 0 ? candidates[second_edge_idx].cone_edge_score : 0.0;
            result.fov_cone_score = top1;
            result.fov_cone_margin = top1 - top2;
            if (best_edge_idx >= 0 && edge1 >= kMinConeEdgeLock && (edge1 - edge2) >= kMinConeEdgeMargin &&
                candidates[best_edge_idx].fov_score >= 6.0) {
                chosen_idx = best_edge_idx;
                result.fov_cone_score = candidates[best_edge_idx].fov_score;
                result.fov_cone_margin = edge1 - edge2;
                result.fov_cone_confident = true;
            } else if (best_fov_idx >= 0 && top1 >= 8.0 && (top1 - top2) >= 5.0 &&
                       candidates[best_fov_idx].cone_edge_score >= kMinConeEdgeLock) {
                chosen_idx = best_fov_idx;
                result.fov_cone_confident = true;
            } else {
                result.reason = "存在多个玩家图标且视野光锥未明确区分自身";
                sel.matched = false;
                return sel;
            }
        }

        if (chosen_idx >= 0) {
            sel.matched = true;
            sel.circle = candidates[chosen_idx].circle;
            sel.tip = candidates[chosen_idx].tip;
            sel.labels = std::move(candidates[chosen_idx].labels);
            sel.primary = candidates[chosen_idx].primary;
            sel.pair_dist = candidates[chosen_idx].pair_dist;

            const auto self_center = sel.circle.enclosing_center;
            const auto self_tip = farthest_point(white_labels, sel.tip.label, self_center, sel.tip.box);
            const double self_yaw_deg = wrap_degrees(
                std::atan2(self_tip.x - self_center.x, -(self_tip.y - self_center.y)) *
                kDegreesPerRadian);
            result.teammates.clear();
            result.teammate_in_front_cone = false;
            constexpr double kFrontConeMaxDistPx = 95.0;
            constexpr double kFrontConeHalfAngleDeg = 22.0;
            for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
                if (i == chosen_idx) continue;
                const auto& other = candidates[i];
                const double dx = other.circle.enclosing_center.x - self_center.x;
                const double dy = other.circle.enclosing_center.y - self_center.y;
                const double dist = std::hypot(dx, dy);
                const double bearing_deg = wrap_degrees(std::atan2(dx, -dy) * kDegreesPerRadian);
                double rel_deg = bearing_deg - self_yaw_deg;
                while (rel_deg > 180.0) rel_deg -= 360.0;
                while (rel_deg <= -180.0) rel_deg += 360.0;
                TeammateMarker marker;
                marker.radar_x = other.circle.enclosing_center.x;
                marker.radar_y = other.circle.enclosing_center.y;
                marker.distance_px = dist;
                marker.relative_bearing_deg = rel_deg;
                marker.marker_b = static_cast<int>(std::lround(other.color[0]));
                marker.marker_g = static_cast<int>(std::lround(other.color[1]));
                marker.marker_r = static_cast<int>(std::lround(other.color[2]));
                result.teammates.push_back(marker);
                if (dist <= kFrontConeMaxDistPx && std::fabs(rel_deg) <= kFrontConeHalfAngleDeg) {
                    result.teammate_in_front_cone = true;
                }
            }
        }

    return sel;
}

bool find_adaptive_pair(
        const cv::Mat& frame,
        const cv::Mat& white_labels,
        const cv::Mat& denoise,
        const std::vector<Blob>& tips,
        Blob& adaptive_circle,
        int& adaptive_tip_index,
        cv::Mat& adaptive_labels) {
    const auto circles_from = [](const std::vector<Blob>& color_blobs) {
        std::vector<Blob> circles;
        for (const auto& blob : color_blobs) {
            if (blob.area < 80 || blob.area > 500) continue;
            if (blob.box.width < 8 || blob.box.width > 30 || blob.box.height < 8 || blob.box.height > 30) continue;
            const double fill = static_cast<double>(blob.area) /
                static_cast<double>(std::max(1, blob.box.width * blob.box.height));
            if (fill < 0.55 || fill > 1.0) continue;
            const double aspect = static_cast<double>(blob.box.width) / static_cast<double>(blob.box.height);
            if (aspect < 0.65 || aspect > 1.55) continue;
            circles.push_back(blob);
        }
        return circles;
    };
    bool found = false;
    bool ambiguous = false;
    adaptive_tip_index = -1;
            // 以给定 marker 颜色种子构建自适应色差掩码，并要求与白尖唯一配对。
            const auto collect_from_seed = [&](const cv::Vec3d& seed, int tip_index) {
                cv::Mat adaptive_mask(frame.size(),CV_8U,cv::Scalar(0));
                for (int y = 0; y < frame.rows; ++y) {
                    const auto* source = frame.ptr<cv::Vec3b>(y);
                    auto* row = adaptive_mask.ptr<unsigned char>(y);
                    for (int x = 0; x < frame.cols; ++x) {
                        const auto pixel = source[x];
                        const int low = std::min({pixel[0],pixel[1],pixel[2]});
                        const int high = std::max({pixel[0],pixel[1],pixel[2]});
                        if (high - low <= 45 || high <= 90) continue;
                        const double dr = double(pixel[0]) - seed[0];
                        const double dg = double(pixel[1]) - seed[1];
                        const double db = double(pixel[2]) - seed[2];
                        if (std::sqrt(dr * dr + dg * dg + db * db) <=
                            kAdaptiveMarkerColorThreshold) row[x] = 255;
                    }
                }
                cv::Mat labels;
                cv::morphologyEx(adaptive_mask,adaptive_mask,cv::MORPH_OPEN,denoise);
                const auto blobs = components(adaptive_mask,labels);
                const auto adaptive_circles = circles_from(blobs);
                const auto& tip = tips[static_cast<std::size_t>(tip_index)];
                int matches = 0;
                Blob match;
                for (const auto& circle : adaptive_circles) {
                    const double distance = cv::norm(circle.center - tip.center);
                    if (distance < kAdaptiveMarkerPairMin ||
                        distance > kAdaptiveMarkerPairMax) continue;
                    ++matches;
                    match = circle;
                }
                if (matches == 0) return;
                if (matches > 1) { ambiguous = true; return; }
                if (found) {
                    if (adaptive_tip_index == tip_index &&
                        cv::norm(adaptive_circle.center - match.center) <= 1.5) return;
                    ambiguous = true;
                    return;
                }
                found = true;
                adaptive_labels = labels;
                adaptive_circle = match;
                adaptive_tip_index = tip_index;
            };
            // 首选：白尖三角形几何预测圆盘中心，从预测中心附近自适应取 marker 色。
            for (std::size_t tip_index = 0; tip_index < tips.size() && !ambiguous &&
                 !found; ++tip_index) {
                const TipGeometry geometry = tip_geometry(
                    frame,white_labels,tips[tip_index],kAdaptiveMarkerBaseDistance);
                if (!geometry.valid) continue;
                collect_from_seed(geometry.marker_seed, static_cast<int>(tip_index));
            }
            // 次选：白尖附近局部中值背景对比找到候选圆，取候选圆核心色作 seed 后再做
            // 自适应色差分割，仍要求唯一配对；用于白尖被彩色圆盘遮挡、三角形不完整时。
            if (!found && !ambiguous) {
                cv::Mat background;
                cv::medianBlur(frame,background,31);
                cv::Mat local_mask(frame.size(),CV_8U,cv::Scalar(0));
                for (int y = 0; y < frame.rows; ++y) {
                    const auto* source = frame.ptr<cv::Vec3b>(y);
                    const auto* bg_row = background.ptr<cv::Vec3b>(y);
                    auto* row = local_mask.ptr<unsigned char>(y);
                    for (int x = 0; x < frame.cols; ++x) {
                        const auto pixel = source[x];
                        const auto background_pixel = bg_row[x];
                        const int low = std::min({pixel[0],pixel[1],pixel[2]});
                        const int high = std::max({pixel[0],pixel[1],pixel[2]});
                        if (high - low <= 45 || high <= 90) continue;
                        if (low >= 225 && high - low <= 18) continue;
                        const int db = int(pixel[0]) - int(background_pixel[0]);
                        const int dg = int(pixel[1]) - int(background_pixel[1]);
                        const int dr = int(pixel[2]) - int(background_pixel[2]);
                        if (std::sqrt(double(db) * db + double(dg) * dg + double(dr) * dr) >
                            40.0) row[x] = 255;
                    }
                }
                cv::Mat local_labels;
                cv::morphologyEx(local_mask,local_mask,cv::MORPH_OPEN,denoise);
                const auto local_blobs = components(local_mask,local_labels);
                const auto local_circles = circles_from(local_blobs);
                for (std::size_t tip_index = 0; tip_index < tips.size() && !ambiguous &&
                     !found; ++tip_index) {
                    for (const auto& circle : local_circles) {
                        const double distance = cv::norm(circle.center - tips[tip_index].center);
                        if (distance < kAdaptiveMarkerPairMin ||
                            distance > kAdaptiveMarkerPairMax) continue;
                        cv::Vec3d seed;
                        if (!marker_core_color(frame,local_labels,circle.label,circle.box,seed))
                            continue;
                        collect_from_seed(seed, static_cast<int>(tip_index));
                        if (ambiguous || found) break;
                    }
                }
            }

    return found && !ambiguous;
}

} // namespace detail

double detail::spawn_cone_score(const cv::Mat& frame, const cv::Mat& background, cv::Point2d center) {
    if (background.empty() || background.size()!=frame.size() || background.type()!=CV_8U ||
        frame.type()!=CV_8UC3 || !(center.x>=0 && center.x<frame.cols && center.y>=0 && center.y<frame.rows))
        return 0;
    // 不从可能属于邻居的白尖推朝向。在每个投影点上寻找两条同时经过这里的
    // 明暗分界。两局 479px 面板的两边夹角约 102°，每 2° 采一条射线。
    static const auto directions = [] {
        std::array<cv::Point2d,180> result{};
        for (std::size_t i=0; i<result.size(); ++i) {
            const double angle = 2.0*i/kDegreesPerRadian;
            result[i]={std::cos(angle),std::sin(angle)};
        }
        return result;
    }();
    const auto light = [&](cv::Point2d point, double& value) {
        const int x=cvRound(point.x), y=cvRound(point.y);
        if (x<0 || y<0 || x>=frame.cols || y>=frame.rows) return false;
        const auto& px=frame.at<cv::Vec3b>(y,x);
        if (std::max({px[0],px[1],px[2]})-std::min({px[0],px[1],px[2]})>45) return false;
        const double delta=(px[0]+px[1]+px[2])/3.0-background.at<uchar>(y,x);
        if (delta>=85) return false; // 白尖、背包和环线不充当锥边。
        value=std::clamp(delta,-5.0,45.0);
        return true;
    };
    std::array<double,180> edges{};
    for (std::size_t i=0; i<directions.size(); ++i) {
        const auto dir=directions[i];
        const cv::Point2d normal(2*dir.y,-2*dir.x);
        // 越过圆盘、白尖和贴身标记，对比射线两侧，缺失的样本不增加置信度。
        for (int r=25; r<=64; r+=3) {
            const auto p=center+dir*r;
            double a=0,b=0;
            if (light(p-normal,a) && light(p+normal,b))
                edges[i]+=std::clamp(a-b,-35.0,35.0)/14;
        }
    }
    double best=0;
    // CS2 真实视锥在 16:9 下约 102° (sep=51)，4:3/合成夹具约 88–96° (sep=44–48)；
    // 只接受双侧同时过圆心的锐利明暗边，杜绝前向矩形亮区或文字误触发。
    for (int sep : {44, 45, 48, 51, 52}) {
        for (std::size_t i=0; i<edges.size(); ++i) {
            const double left=edges[i], right=-edges[(i+sep)%edges.size()];
            // 单条高亮墙边不足以定位，弱边占主要权重。
            best=std::max(best,0.65*std::min(left,right)+0.175*(left+right));
        }
    }
    return best;
}


} // namespace radar
