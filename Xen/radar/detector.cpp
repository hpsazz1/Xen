#include "radar/detector.h"
#include "radar/radar.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace radar {
namespace {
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
    cv::Mat color(frame.size(),CV_8U,cv::Scalar(0));
    const auto denoise = cv::getStructuringElement(cv::MORPH_RECT,{3,3});
    for (int y = 0; y < frame.rows; ++y) {
        const auto* source = frame.ptr<cv::Vec3b>(y);
        auto* white_row = white.ptr<unsigned char>(y);
        auto* color_row = color.ptr<unsigned char>(y);
        for (int x = 0; x < frame.cols; ++x) {
            const auto pixel = source[x];
            const int low = std::min({pixel[0],pixel[1],pixel[2]});
            const int high = std::max({pixel[0],pixel[1],pixel[2]});
            if (low >= 225 && high - low <= 18) white_row[x] = 255;
            if (high - low > 70 && high > 120) color_row[x] = 255;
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
    result.valid = true;
    result.circle_x = pair.circle->enclosing_center.x;
    result.circle_y = pair.circle->enclosing_center.y;
    result.tip_x = tip.x;
    result.tip_y = tip.y;
    result.pair_distance = pair.distance;
    result.circle_area = pair.circle->area;
    result.white_area = pair.tip->area;
    result.yaw_screen_deg = wrap_degrees(std::atan2(tip.x - center.x,
        -(tip.y - center.y)) * kDegreesPerRadian);
    return result;
}
}
