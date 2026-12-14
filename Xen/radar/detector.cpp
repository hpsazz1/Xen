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
};
std::vector<Blob> components(const cv::Mat& mask, cv::Mat& labels) {
    cv::Mat stats, centroids;
    const int count = cv::connectedComponentsWithStats(mask,labels,stats,centroids,8,CV_32S);
    std::vector<Blob> result;
    for (int label = 1; label < count; ++label) {
        result.push_back({label,stats.at<int>(label,cv::CC_STAT_AREA),
            {stats.at<int>(label,cv::CC_STAT_LEFT),stats.at<int>(label,cv::CC_STAT_TOP),
             stats.at<int>(label,cv::CC_STAT_WIDTH),stats.at<int>(label,cv::CC_STAT_HEIGHT)},
            {centroids.at<double>(label,0),centroids.at<double>(label,1)}});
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
    const auto whites = components(white,white_labels);
    const auto colors = components(color,color_labels);
    std::vector<Blob> tips;
    for (const auto& blob : whites)
        if (blob.area >= 8 && blob.area <= 120 && blob.box.width >= 2 && blob.box.width <= 20 &&
            blob.box.height >= 2 && blob.box.height <= 20)
            tips.push_back(blob);
    std::vector<Blob> circles;
    for (const auto& blob : colors) {
        if (blob.area < 80 || blob.area > 500) continue;
        if (blob.box.width < 8 || blob.box.width > 30 || blob.box.height < 8 || blob.box.height > 30) continue;
        const double fill = static_cast<double>(blob.area) /
            static_cast<double>(std::max(1,blob.box.width * blob.box.height));
        if (fill < 0.55 || fill > 1.0) continue;
        const double aspect = static_cast<double>(blob.box.width) / static_cast<double>(blob.box.height);
        if (aspect < 0.65 || aspect > 1.55) continue;
        circles.push_back(blob);
    }
    struct Pair { const Blob* circle = nullptr; const Blob* tip = nullptr; double distance = 0; };
    std::vector<Pair> pairs;
    for (const auto& circle : circles)
        for (const auto& tip : tips) {
            const double distance = cv::norm(circle.center - tip.center);
            if (distance < 26) pairs.push_back({&circle,&tip,distance});
        }
    result.circle_count = static_cast<int>(circles.size());
    result.white_count = static_cast<int>(tips.size());
    result.pair_count = static_cast<int>(pairs.size());
    if (pairs.size() != 1) {
        result.reason = pairs.empty() ? "未找到唯一的自身白尖+彩色圆配对" :
            "存在多个白尖+彩色圆配对，无法唯一锁定自身";
        return result;
    }
    const auto& pair = pairs.front();
    const auto tip = farthest_point(white_labels,pair.tip->label,pair.circle->center);
    result.valid = true;
    result.circle_x = pair.circle->center.x;
    result.circle_y = pair.circle->center.y;
    result.tip_x = tip.x;
    result.tip_y = tip.y;
    result.pair_distance = pair.distance;
    result.circle_area = pair.circle->area;
    result.white_area = pair.tip->area;
    result.yaw_screen_deg = wrap_degrees(std::atan2(tip.x - pair.circle->center.x,
        -(tip.y - pair.circle->center.y)) * kDegreesPerRadian);
    return result;
}
}
