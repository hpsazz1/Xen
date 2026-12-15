#include "radar/detector.h"
#include "radar/radar.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace radar {
namespace {
// 自身图标会随朝向绕玩家锚点旋转，黄色可见色块质心相对锚点有固定偏移。
// 偏移在图标坐标系（朝向 0° 时 x 向右、y 向下）中按“彩色质心到白尖质心的距离”
// 归一化；数值来自 2560x1440/240fps 实录同一站位多角度帧（2252 帧）的刚体拟合。
// 标定文件以旧版彩色质心在朝向≈0°时的位置为基准，因此这里把位置还原到该 0° 参考，
// 保持既有标定、5u 站位门禁和自动选择数据不变。
constexpr double kSelfMarkerOffsetPerPairX = -0.03759;
constexpr double kSelfMarkerOffsetPerPairY = -0.02072;
struct Blob {
    int label = 0;
    int area = 0;
    cv::Rect box;
    cv::Point2d center;
    cv::Point2d enclosing_center;
};
std::vector<Blob> components(const cv::Mat& mask, cv::Mat& labels) {
    cv::Mat stats, centroids;
    const int count = cv::connectedComponentsWithStats(mask,labels,stats,centroids,8,CV_32S);
    std::vector<Blob> result;
    std::vector<std::vector<cv::Point>> pixels(static_cast<std::size_t>(count));
    for (int y = 0; y < labels.rows; ++y) {
        const auto* row = labels.ptr<int>(y);
        for (int x = 0; x < labels.cols; ++x)
            if (row[x] > 0) pixels[static_cast<std::size_t>(row[x])].push_back({x,y});
    }
    for (int label = 1; label < count; ++label) {
        cv::Point2f enclosing{};
        float radius = 0;
        if (!pixels[static_cast<std::size_t>(label)].empty())
            cv::minEnclosingCircle(pixels[static_cast<std::size_t>(label)],enclosing,radius);
        else
            enclosing = {static_cast<float>(centroids.at<double>(label,0)),
                         static_cast<float>(centroids.at<double>(label,1))};
        result.push_back({label,stats.at<int>(label,cv::CC_STAT_AREA),
            {stats.at<int>(label,cv::CC_STAT_LEFT),stats.at<int>(label,cv::CC_STAT_TOP),
             stats.at<int>(label,cv::CC_STAT_WIDTH),stats.at<int>(label,cv::CC_STAT_HEIGHT)},
            {centroids.at<double>(label,0),centroids.at<double>(label,1)},
            {enclosing.x,enclosing.y}});
    }
    return result;
}
cv::Point2d farthest_point(const cv::Mat& labels, int label, const cv::Point2d& origin) {
    cv::Point2d best = origin;
    double best_distance = -1;
    for (int y = 0; y < labels.rows; ++y) {
        const auto* row = labels.ptr<int>(y);
        for (int x = 0; x < labels.cols; ++x) {
            if (row[x] != label) continue;
            const double dx = x + 0.5 - origin.x, dy = y + 0.5 - origin.y;
            const double distance = dx*dx + dy*dy;
            if (distance > best_distance) {
                best_distance = distance;
                best = {x + 0.5, y + 0.5};
            }
        }
    }
    return best;
}
}

Detection detect_self(const cv::Mat& bgr) {
    Detection result;
    if (bgr.empty() || (bgr.type() != CV_8UC3 && bgr.type() != CV_8UC4)) {
        result.reason = "雷达帧格式不受支持"; return result;
    }
    cv::Mat frame;
    if (bgr.type() == CV_8UC4) cv::cvtColor(bgr,frame,cv::COLOR_BGRA2BGR);
    else frame = bgr;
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
    const auto whites = components(white,white_labels);
    const auto colors = components(color,color_labels);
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
    // 只有原始高饱和色块路径建立过历史标定；绿色覆盖/箭头色域补检是后来的
    // 兼容路径，没有朝向 0° 参考点约定，保持几何中心输出，不套用本补偿。
    bool primary_path = true;
    result.circle_count = static_cast<int>(circles.size());
    result.white_count = static_cast<int>(tips.size());
    result.pair_count = static_cast<int>(pairs.size());
    if (pairs.size() != 1) {
        // 练习图在雷达上可能画绿色区域边框；它贴着黄色或蓝色自身圆时，
        // 通用饱和度掩码会把两者合并，导致原本存在的唯一配对消失。仅在
        // 原检测找不到配对时排除绿边再试一次，原始检测路径仍优先。
        if (pairs.empty()) {
            cv::Mat greenless(frame.size(),CV_8U,cv::Scalar(0));
            for (int y = 0; y < frame.rows; ++y) {
                const auto* source = frame.ptr<cv::Vec3b>(y);
                auto* row = greenless.ptr<unsigned char>(y);
                for (int x = 0; x < frame.cols; ++x) {
                    const auto pixel = source[x];
                    const int low = std::min({pixel[0],pixel[1],pixel[2]});
                    const int high = std::max({pixel[0],pixel[1],pixel[2]});
                    if (high - low <= 70 || high <= 120) continue;
                    const int green = pixel[1];
                    if (green * 4 > pixel[2] * 5 && green * 4 > pixel[0] * 5) continue;
                    row[x] = 255;
                }
            }
            cv::Mat greenless_labels;
            cv::morphologyEx(greenless,greenless,cv::MORPH_OPEN,denoise);
            const auto greenless_colors = components(greenless,greenless_labels);
            auto greenless_circles = circles_from(greenless_colors);
            auto greenless_pairs = pairs_from(greenless_circles,tips);
            if (greenless_pairs.size() == 1) {
                circles = std::move(greenless_circles);
                pairs = std::move(greenless_pairs);
                primary_path = false;
                result.circle_count = static_cast<int>(circles.size());
                result.pair_count = 1;
            }
        }
        if (pairs.size() != 1) {
            // 有些地图的雷达底图本身就是高饱和彩色（如 Anubis 的黄褐/青绿），
            // 通用色块会和自身箭头连成大面积区域。再按自身箭头常见的黄/蓝
            // 高饱和窄色域补检一次；仍要求唯一的白尖+彩色圆配对。
            if (pairs.empty()) {
                cv::Mat arrow_colors(frame.size(),CV_8U,cv::Scalar(0));
                cv::Mat hsv;
                cv::cvtColor(frame,hsv,cv::COLOR_BGR2HSV);
                for (int y = 0; y < hsv.rows; ++y) {
                    const auto* source = hsv.ptr<cv::Vec3b>(y);
                    auto* row = arrow_colors.ptr<unsigned char>(y);
                    for (int x = 0; x < hsv.cols; ++x) {
                        const auto pixel = source[x];
                        const bool yellow = pixel[0] >= 15 && pixel[0] <= 40;
                        const bool blue = pixel[0] >= 90 && pixel[0] <= 140;
                        if (pixel[1] > 150 && pixel[2] > 150 && (yellow || blue)) row[x] = 255;
                    }
                }
                cv::Mat arrow_labels;
                cv::morphologyEx(arrow_colors,arrow_colors,cv::MORPH_OPEN,denoise);
                const auto arrow_blobs = components(arrow_colors,arrow_labels);
                auto arrow_circles = circles_from(arrow_blobs);
                auto arrow_pairs = pairs_from(arrow_circles,tips);
                if (arrow_pairs.size() == 1) {
                    circles = std::move(arrow_circles);
                    pairs = std::move(arrow_pairs);
                    primary_path = false;
                    result.circle_count = static_cast<int>(circles.size());
                    result.pair_count = 1;
                }
            }
            if (pairs.size() != 1) {
                result.reason = pairs.empty() ? "未找到唯一的自身白尖+彩色圆配对" :
                    "存在多个白尖+彩色圆配对，无法唯一锁定自身";
                return result;
            }
        }
    }
    const auto& pair = pairs.front();
    const auto center = pair.circle->enclosing_center;
    const auto tip = farthest_point(white_labels,pair.tip->label,center);
    result.yaw_screen_deg = wrap_degrees(std::atan2(tip.x - center.x,
        -(tip.y - center.y)) * kDegreesPerRadian);
    cv::Point2d position = center;
    cv::Point2d raw_center = pair.circle->center;
    bool anchor_corrected = false;
    if (primary_path) {
        // 以打开后的圆质心定位原始色块：原始色块包含白尖外沿的细描边，
        // 正是历史标定使用的点；打开运算只用于稳定圆/白尖配对和 yaw。
        cv::Mat raw_labels, raw_stats, raw_centroids;
        const int raw_count = cv::connectedComponentsWithStats(
            raw_color,raw_labels,raw_stats,raw_centroids,8,CV_32S);
        const int sx = std::clamp(static_cast<int>(std::lround(pair.circle->center.x)),
            0,raw_color.cols - 1);
        const int sy = std::clamp(static_cast<int>(std::lround(pair.circle->center.y)),
            0,raw_color.rows - 1);
        const int label = raw_count > 0 ? raw_labels.at<int>(sy,sx) : 0;
        if (label > 0) {
            const int raw_area = raw_stats.at<int>(label,cv::CC_STAT_AREA);
            const cv::Point2d found(raw_centroids.at<double>(label,0),
                raw_centroids.at<double>(label,1));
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
    result.valid = true;
    result.circle_x = position.x;
    result.circle_y = position.y;
    result.raw_circle_x = raw_center.x;
    result.raw_circle_y = raw_center.y;
    result.anchor_corrected = anchor_corrected;
    result.tip_x = tip.x;
    result.tip_y = tip.y;
    result.pair_distance = pair.distance;
    result.circle_area = pair.circle->area;
    result.white_area = pair.tip->area;
    {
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
    return result;
}
}
