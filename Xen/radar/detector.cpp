#include "radar/detector_internal.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace radar {
namespace {
using detail::Blob;
using detail::CircleFit;
using detail::components;
using detail::farthest_point;
using detail::fit_subpixel_circle;
using detail::fit_tip_from_white;
using detail::fit_tip_soft_centroid;
using detail::marker_core_color;

constexpr double kSelfMarkerOffsetPerPairX = -0.03759;
constexpr double kSelfMarkerOffsetPerPairY = -0.02072;
constexpr double kSelfMarkerCenterOffsetPerRadiusX = -0.060011392;
constexpr double kSelfMarkerCenterOffsetPerRadiusY = -0.051676181;
constexpr double kSelfMarkerReferenceOffsetPerRadiusX = -0.050106;
constexpr double kSelfMarkerReferenceOffsetPerRadiusY = -0.032557;
} // namespace

Detection detect_self(const cv::Mat& bgr) {
    return detect_self(bgr, DetectOptions{});
}

Detection detect_self(const cv::Mat& bgr, const DetectOptions& options) {
    Detection result;
    if (bgr.empty() || (bgr.type() != CV_8UC3 && bgr.type() != CV_8UC4)) {
        result.reason = "雷达帧格式不受支持"; return result;
    }
    cv::Mat frame;
    if (bgr.type() == CV_8UC4) cv::cvtColor(bgr,frame,cv::COLOR_BGRA2BGR);
    else frame = bgr;
    if (options.has_roi_hint && options.roi_size >= 64 &&
        frame.cols > options.roi_size && frame.rows > options.roi_size) {
        const int sz = options.roi_size;
        const int half = sz / 2;
        const int x0 = std::clamp(static_cast<int>(std::lround(options.roi_center_x)) - half,
            0, frame.cols - sz);
        const int y0 = std::clamp(static_cast<int>(std::lround(options.roi_center_y)) - half,
            0, frame.rows - sz);
        const cv::Rect roi(x0, y0, sz, sz);
        DetectOptions roi_opts = options;
        roi_opts.has_roi_hint = false;
        cv::Mat bg_roi;
        if (options.background_gray != nullptr && !options.background_gray->empty() &&
            options.background_gray->type() == CV_8U &&
            options.background_gray->size() == frame.size()) {
            bg_roi = (*options.background_gray)(roi);
            roi_opts.background_gray = &bg_roi;
        } else {
            roi_opts.background_gray = nullptr;
        }
        Detection roi_res = detect_self(frame(roi), roi_opts);
        constexpr double kEdgeMargin = 20.0;
        const bool near_left = (x0 > 0) && (roi_res.circle_x < kEdgeMargin);
        const bool near_right = (x0 + sz < frame.cols) && (roi_res.circle_x > sz - kEdgeMargin);
        const bool near_top = (y0 > 0) && (roi_res.circle_y < kEdgeMargin);
        const bool near_bottom = (y0 + sz < frame.rows) && (roi_res.circle_y > sz - kEdgeMargin);
        const bool multi_unlocked = !options.has_self_color && roi_res.candidate_players > 1;
        if (roi_res.valid && roi_res.refined && !multi_unlocked &&
            !near_left && !near_right && !near_top && !near_bottom) {
            const double ox = static_cast<double>(x0);
            const double oy = static_cast<double>(y0);
            roi_res.circle_x += ox; roi_res.circle_y += oy;
            roi_res.raw_circle_x += ox; roi_res.raw_circle_y += oy;
            roi_res.tip_x += ox; roi_res.tip_y += oy;
            roi_res.fit_circle_x += ox; roi_res.fit_circle_y += oy;
            roi_res.fit_anchor_x += ox; roi_res.fit_anchor_y += oy;
            roi_res.fit_reference_x += ox; roi_res.fit_reference_y += oy;
            if (roi_res.fit_tip_valid) {
                roi_res.fit_tip_x += ox; roi_res.fit_tip_y += oy;
            }
            for (auto& tm : roi_res.teammates) {
                tm.radar_x += ox;
                tm.radar_y += oy;
            }
            return roi_res;
        }
    }
    cv::Mat white(frame.size(),CV_8U,cv::Scalar(0));
    cv::Mat raw_color(frame.size(),CV_8U,cv::Scalar(0));
    cv::Mat color(frame.size(),CV_8U,cv::Scalar(0));
    const auto denoise = cv::getStructuringElement(cv::MORPH_RECT,{3,3});
    for (int y = 0; y < frame.rows; ++y) {
        const auto* source = frame.ptr<cv::Vec3b>(y);
        auto* white_row = white.ptr<unsigned char>(y);
        auto* raw_color_row = raw_color.ptr<unsigned char>(y);
        auto* color_row = color.ptr<unsigned char>(y);
        for (int x = 0; x < frame.cols; ++x) {
            const auto pixel = source[x];
            const int low = std::min({pixel[0],pixel[1],pixel[2]});
            const int high = std::max({pixel[0],pixel[1],pixel[2]});
            if (low >= 225 && high - low <= 18) white_row[x] = 255;
            if (high - low > 70 && high > 120) {
                raw_color_row[x] = 255;
                color_row[x] = 255;
            }
        }
    }
    cv::Mat white_labels, color_labels;
    // 白尖的外沿会带一圈高饱和描边；先去掉细描边，避免它改变自身圆的可见质心。
    cv::morphologyEx(color,color,cv::MORPH_OPEN,denoise);
    const auto whites = components(white,white_labels,4);
    const auto colors = components(color,color_labels,20);
    std::vector<Blob> tips;
    for (const auto& blob : whites)
        if (blob.area >= 8 && blob.area <= 120 && blob.box.width >= 2 && blob.box.width <= 20 &&
            blob.box.height >= 2 && blob.box.height <= 20)
            tips.push_back(blob);
    const auto circles_from = [](const std::vector<Blob>& color_blobs) {
        std::vector<Blob> circles;
        for (const auto& blob : color_blobs) {
            if (blob.area < 80 || blob.area > 500) continue;
            if (blob.box.width < 8 || blob.box.width > 30 || blob.box.height < 8 || blob.box.height > 30) continue;
            const double fill = static_cast<double>(blob.area) /
                static_cast<double>(std::max(1,blob.box.width * blob.box.height));
            if (fill < 0.55 || fill > 1.0) continue;
            const double aspect = static_cast<double>(blob.box.width) / static_cast<double>(blob.box.height);
            if (aspect < 0.65 || aspect > 1.55) continue;
            circles.push_back(blob);
        }
        return circles;
    };
    auto circles = circles_from(colors);
    struct Pair { const Blob* circle = nullptr; const Blob* tip = nullptr; double distance = 0; };
    const auto pairs_from = [](const std::vector<Blob>& candidate_circles,
                              const std::vector<Blob>& candidate_tips) {
        std::vector<Pair> pairs;
        for (const auto& circle : candidate_circles)
            for (const auto& tip : candidate_tips) {
                const double distance = cv::norm(circle.center - tip.center);
                if (distance < 26) pairs.push_back({&circle,&tip,distance});
            }
        return pairs;
    };
    auto pairs = pairs_from(circles,tips);
    // 只有原始高饱和色块路径建立过旧朝向 0° 彩色质心参考补偿；颜色无关
    // 自适应回退只保留诊断，正式输出统一走下面的亚像素玩家锚点拟合。
    bool primary_path = true;
    // 记录当前配对所用的彩色掩码标签；自适应回退也要在同一掩码上做亚像素
    // 圆拟合，否则这些地图只能停留在旧彩色质心参考。
    cv::Mat chosen_labels = color_labels;
    Blob owned_circle;
    Blob owned_tip;
    bool use_owned_pair = false;
    result.circle_count = static_cast<int>(circles.size());
    result.white_count = static_cast<int>(tips.size());
    result.pair_count = static_cast<int>(pairs.size());

    // --- 5v5 多玩家图标路径（仅在 Service 显式开启 allow_multi_candidate 时启用） ---
    // 不破坏单人唯一配对旧语义；当出现多个队友图标、淡青蓝擦边、背 C4 或贴身粘连时，
    // 优先用已锁定的本局自身颜色隔离追踪，未锁色或需纠偏时通过底图差分 FOV 视野光锥锁定唯一自身。

    if (options.allow_multi_candidate) {
        auto sel = detail::select_multi_candidate(
            frame, white_labels, color_labels, denoise, tips, circles, options, result);
        if (!sel.matched) return result;
        owned_circle = std::move(sel.circle);
        owned_tip = std::move(sel.tip);
        chosen_labels = std::move(sel.labels);
        primary_path = sel.primary;
        pairs.clear();
        pairs.push_back({&owned_circle, &owned_tip, sel.pair_dist});
        use_owned_pair = true;
        result.pair_count = 1;
    }

    if (!use_owned_pair && pairs.size() != 1) {
        if (pairs.empty()) {
            cv::Mat adaptive_labels;
            Blob adaptive_circle;
            int adaptive_tip_index = -1;
            if (detail::find_adaptive_pair(frame, white_labels, denoise, tips,
                    adaptive_circle, adaptive_tip_index, adaptive_labels)) {
                circles.clear();
                circles.push_back(adaptive_circle);
                pairs.clear();
                const double distance = cv::norm(circles.back().center -
                    tips[adaptive_tip_index].center);
                pairs.push_back({&circles.back(), &tips[adaptive_tip_index], distance});
                primary_path = false;
                chosen_labels = adaptive_labels;
                result.circle_count = 1;
                result.white_count = static_cast<int>(tips.size());
                result.pair_count = 1;
            }
        }
        if (pairs.size() != 1) {
            result.reason = pairs.empty() ? "未找到唯一的自身白尖+彩色圆配对" :
                "存在多个白尖+彩色圆配对，无法唯一锁定自身";
            return result;
        }
    }
    const auto& pair = pairs.front();
    const auto center = pair.circle->enclosing_center;
    const auto tip = farthest_point(white_labels,pair.tip->label,center,pair.tip->box);
    result.yaw_screen_deg = wrap_degrees(std::atan2(tip.x - center.x,
        -(tip.y - center.y)) * kDegreesPerRadian);
    cv::Point2d position = center;
    cv::Point2d raw_center = pair.circle->center;
    bool anchor_corrected = false;
    if (primary_path) {
        // 以打开后的圆质心定位原始色块：仅在候选圆附近局部窗口做连通域，
        // 与全图结果等价且省去全图 479x479 二次连通域扫描。
        constexpr int kRawPad = 24;
        const int rx0 = std::max(0, pair.circle->box.x - kRawPad);
        const int ry0 = std::max(0, pair.circle->box.y - kRawPad);
        const int rx1 = std::min(raw_color.cols, pair.circle->box.x + pair.circle->box.width + kRawPad);
        const int ry1 = std::min(raw_color.rows, pair.circle->box.y + pair.circle->box.height + kRawPad);
        const cv::Rect raw_roi(rx0, ry0, rx1 - rx0, ry1 - ry0);
        cv::Mat raw_labels, raw_stats, raw_centroids;
        const int raw_count = cv::connectedComponentsWithStats(
            raw_color(raw_roi),raw_labels,raw_stats,raw_centroids,8,CV_32S);
        const int sx = std::clamp(static_cast<int>(std::lround(pair.circle->center.x)) - rx0,
            0,raw_roi.width - 1);
        const int sy = std::clamp(static_cast<int>(std::lround(pair.circle->center.y)) - ry0,
            0,raw_roi.height - 1);
        const int label = raw_count > 0 ? raw_labels.at<int>(sy,sx) : 0;
        if (label > 0) {
            const int raw_area = raw_stats.at<int>(label,cv::CC_STAT_AREA);
            const cv::Point2d found(raw_centroids.at<double>(label,0) + rx0,
                raw_centroids.at<double>(label,1) + ry0);
            if (raw_area >= 40 && raw_area <= 700 &&
                cv::norm(found - pair.circle->center) <= 6.0) {
                raw_center = found;
                const double pair_distance = cv::norm(raw_center - pair.tip->center);
                if (pair_distance > 1.0) {
                    const double radians = result.yaw_screen_deg / kDegreesPerRadian;
                    const double cosine = std::cos(radians), sine = std::sin(radians);
                    const double vx = kSelfMarkerOffsetPerPairX * pair_distance;
                    const double vy = kSelfMarkerOffsetPerPairY * pair_distance;
                    // 图标在朝向 yaw 时绕玩家锚点旋转；减去 (R-I)v 得到 0° 参考位置。
                    const double dx = (cosine - 1.0) * vx - sine * vy;
                    const double dy = sine * vx + (cosine - 1.0) * vy;
                    position = {raw_center.x - dx,raw_center.y - dy};
                    anchor_corrected = true;
                }
            }
        }
    }
    // 所有唯一配对路径（原始色块、自适应色差回退）都用同一套抗锯齿
    // 圆边缘拟合估计真实玩家锚点；拟合质量门禁仍沿用半径/残差/边缘点约束。
    {
        CircleFit fit;
        if (fit_subpixel_circle(frame,chosen_labels,pair.circle->label,pair.circle->box,
                center,result.yaw_screen_deg,pair.distance * 0.75,fit) &&
            cv::norm(fit.center - center) <= 8.0) {
            result.refined = true;
            result.fit_circle_x = fit.center.x;
            result.fit_circle_y = fit.center.y;
            result.fit_radius = fit.radius;
            result.fit_residual = fit.residual;
            result.fit_edges = fit.edges;
            cv::Point2d refined_tip;
            double refined_yaw = 0;
            if (fit_tip_soft_centroid(frame,fit.center,fit.radius,result.yaw_screen_deg,
                    refined_tip,refined_yaw) ||
                fit_tip_from_white(white_labels,pair.tip->label,pair.tip->box,
                    fit.center,fit.radius,refined_tip,refined_yaw)) {
                result.fit_tip_valid = true;
                result.fit_tip_x = refined_tip.x;
                result.fit_tip_y = refined_tip.y;
                result.fit_yaw_screen_deg = refined_yaw;
            }
            // 锚点旋转使用亚像素白尖 yaw（无效时退回白尖最远点 yaw），减少白尖
            // 量化对图标几何偏移的污染；常量与参考点均与标定文件保持一致。
            const double anchor_yaw_deg = result.fit_tip_valid ? result.fit_yaw_screen_deg :
                result.yaw_screen_deg;
            const double radians = anchor_yaw_deg / kDegreesPerRadian;
            const double cosine = std::cos(radians), sine = std::sin(radians);
            const cv::Point2d rotated_center_offset(
                cosine * kSelfMarkerCenterOffsetPerRadiusX * fit.radius -
                    sine * kSelfMarkerCenterOffsetPerRadiusY * fit.radius,
                sine * kSelfMarkerCenterOffsetPerRadiusX * fit.radius +
                    cosine * kSelfMarkerCenterOffsetPerRadiusY * fit.radius);
            const cv::Point2d anchor = fit.center - rotated_center_offset;
            const cv::Point2d reference_offset(
                kSelfMarkerReferenceOffsetPerRadiusX * fit.radius,
                kSelfMarkerReferenceOffsetPerRadiusY * fit.radius);
            const cv::Point2d refined_position = anchor + reference_offset;
            result.fit_anchor_x = anchor.x;
            result.fit_anchor_y = anchor.y;
            result.fit_reference_x = refined_position.x;
            result.fit_reference_y = refined_position.y;
        }
    }
    result.valid = true;
    // 正式位置统一使用朝向无关的亚像素玩家锚点；未通过拟合门禁的帧只保留
    // 旧彩色质心参考作诊断，由服务层明确拒绝输出，不能与新标定混用。
    result.circle_x = result.refined ? result.fit_anchor_x : position.x;
    result.circle_y = result.refined ? result.fit_anchor_y : position.y;
    result.raw_circle_x = raw_center.x;
    result.raw_circle_y = raw_center.y;
    result.anchor_corrected = anchor_corrected;
    result.tip_x = tip.x;
    result.tip_y = tip.y;
    result.pair_distance = pair.distance;
    result.circle_area = pair.circle->area;
    result.white_area = pair.tip->area;
    {
        cv::Vec3d core{};
        if (marker_core_color(frame, chosen_labels, pair.circle->label, pair.circle->box, core)) {
            result.marker_b = static_cast<int>(std::lround(core[0]));
            result.marker_g = static_cast<int>(std::lround(core[1]));
            result.marker_r = static_cast<int>(std::lround(core[2]));
        } else {
            double sum_b = 0, sum_g = 0, sum_r = 0;
            int count = 0;
            const int cx = std::clamp(static_cast<int>(std::lround(center.x)),0,frame.cols - 1);
            const int cy = std::clamp(static_cast<int>(std::lround(center.y)),0,frame.rows - 1);
            for (int dy = -2; dy <= 2; ++dy) {
                const int y = std::clamp(cy + dy,0,frame.rows - 1);
                const auto* row = frame.ptr<cv::Vec3b>(y);
                for (int dx = -2; dx <= 2; ++dx) {
                    const int x = std::clamp(cx + dx,0,frame.cols - 1);
                    const auto pixel = row[x];
                    const int low = std::min({pixel[0],pixel[1],pixel[2]});
                    const int high = std::max({pixel[0],pixel[1],pixel[2]});
                    if (high - low <= 70 || high <= 120) continue;
                    sum_b += pixel[0]; sum_g += pixel[1]; sum_r += pixel[2];
                    ++count;
                }
            }
            if (count == 0) {
                const auto pixel = frame.at<cv::Vec3b>(cy,cx);
                sum_b = pixel[0]; sum_g = pixel[1]; sum_r = pixel[2]; count = 1;
            }
            result.marker_b = static_cast<int>(std::lround(sum_b / count));
            result.marker_g = static_cast<int>(std::lround(sum_g / count));
            result.marker_r = static_cast<int>(std::lround(sum_r / count));
        }
    }
    return result;
}
}
