#include "radar/detector.h"
#include "radar/radar.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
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
// 亚像素圆边缘拟合得到的是图标彩色圆的当前帧中心，它相对玩家锚点仍有一圈
// 与朝向相关的几何偏移。下面两个常数按拟合半径归一化，分别描述“圆中心相对
// 锚点的偏移”和“既有标定使用的朝向 0° 彩色质心参考偏移”。中心偏移由本轮
// 10 图 × T/CT × 3 点真实旋转帧（白尖亚像素 yaw、颜色无关自适应回退）重新
// 标定；参考偏移保持既有朝向 0° 彩色质心约定，供只读诊断对照。
constexpr double kSelfMarkerCenterOffsetPerRadiusX = -0.060011392;
constexpr double kSelfMarkerCenterOffsetPerRadiusY = -0.051676181;
// CS2 雷达自身白尖三角形软质心相对拟合圆心的固有局部角偏置（屏幕顺时针为正）；
// 由 52 帧 360° 实机旋转标定（forward=12.50px, right=+0.378px -> +1.73°，std=0.30°），
// 与地图/朝向/颜色无关。
constexpr double kSelfWhiteTipYawOffsetScreenDeg = 1.73;
constexpr double kSelfMarkerReferenceOffsetPerRadiusX = -0.050106;
constexpr double kSelfMarkerReferenceOffsetPerRadiusY = -0.032557;
// 通用回退：白尖三角形几何预测圆盘中心、自适应采样 marker 色，再按色差与
// 配对距离（圆盘中心到白尖质心约 13px）唯一锁定。阈值不含任何固定色相。
constexpr double kAdaptiveMarkerBaseDistance = 10.0;
constexpr double kAdaptiveMarkerColorThreshold = 90.0;
constexpr double kAdaptiveMarkerPairMin = 8.0;
constexpr double kAdaptiveMarkerPairMax = 17.5;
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
double median(std::vector<double> values) {
    if (values.empty()) return 0;
    std::sort(values.begin(),values.end());
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : 0.5 * (values[middle - 1] + values[middle]);
}
bool bilinear_bgr(const cv::Mat& bgr,double x,double y,cv::Vec3d& value) {
    if (bgr.empty() || bgr.type() != CV_8UC3) return false;
    x = std::clamp(x,0.0,static_cast<double>(bgr.cols) - 1.000001);
    y = std::clamp(y,0.0,static_cast<double>(bgr.rows) - 1.000001);
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    x0 = std::clamp(x0,0,std::max(0,bgr.cols - 2));
    y0 = std::clamp(y0,0,std::max(0,bgr.rows - 2));
    const double fx = x - x0, fy = y - y0;
    const auto& p00 = bgr.at<cv::Vec3b>(y0,x0);
    const auto& p10 = bgr.at<cv::Vec3b>(y0,x0 + 1);
    const auto& p01 = bgr.at<cv::Vec3b>(y0 + 1,x0);
    const auto& p11 = bgr.at<cv::Vec3b>(y0 + 1,x0 + 1);
    for (int c = 0; c < 3; ++c)
        value[c] = (1.0 - fx) * (1.0 - fy) * p00[c] + fx * (1.0 - fy) * p10[c] +
            (1.0 - fx) * fy * p01[c] + fx * fy * p11[c];
    return true;
}
double white_score(const cv::Vec3d& bgr) {
    const double low = std::min({bgr[0],bgr[1],bgr[2]});
    const double high = std::max({bgr[0],bgr[1],bgr[2]});
    const double spread = high - low;
    return std::clamp((low - 190.0) / 60.0,0.0,1.0) *
        std::clamp((40.0 - spread) / 30.0,0.0,1.0);
}
double bilinear_score(const cv::Mat& score,double x,double y) {
    if (score.empty() || score.type() != CV_32F) return 0;
    x = std::clamp(x,0.0,static_cast<double>(score.cols) - 1.000001);
    y = std::clamp(y,0.0,static_cast<double>(score.rows) - 1.000001);
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    x0 = std::clamp(x0,0,std::max(0,score.cols - 2));
    y0 = std::clamp(y0,0,std::max(0,score.rows - 2));
    const double fx = x - x0, fy = y - y0;
    const auto* row0 = score.ptr<float>(y0);
    const auto* row1 = score.ptr<float>(y0 + 1);
    return (1.0 - fx) * (1.0 - fy) * row0[x0] + fx * (1.0 - fy) * row0[x0 + 1] +
        (1.0 - fx) * fy * row1[x0] + fx * fy * row1[x0 + 1];
}
struct CircleFit {
    bool valid = false;
    cv::Point2d center{};
    double radius = 0;
    double residual = 0;
    int edges = 0;
};
bool fit_circle_points(const std::vector<cv::Point2d>& points,cv::Point2d& center,
                       double& radius,double& residual) {
    if (points.size() < 5) return false;
    double sxx = 0, syy = 0, sxy = 0, sx = 0, sy = 0, s1 = 0;
    double sxq = 0, syq = 0, sq = 0;
    for (const auto& point : points) {
        const double x = point.x, y = point.y;
        const double q = x * x + y * y;
        sxx += 4.0 * x * x; syy += 4.0 * y * y; sxy += 4.0 * x * y;
        sx += 2.0 * x; sy += 2.0 * y; s1 += 1.0;
        sxq += 2.0 * x * q; syq += 2.0 * y * q; sq += q;
    }
    const cv::Matx33d normal(sxx,sxy,sx,sxy,syy,sy,sx,sy,s1);
    const cv::Vec3d rhs(sxq,syq,sq);
    cv::Vec3d solution;
    if (!cv::solve(normal,rhs,solution,cv::DECOMP_SVD)) return false;
    double cx = solution[0], cy = solution[1];
    const double squared = solution[2] + cx * cx + cy * cy;
    if (!(squared > 0) || !std::isfinite(squared)) return false;
    double r = std::sqrt(squared);
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(r) || r <= 0) return false;
    // 对亚像素边缘做加权 Gauss-Newton，抑制地图高饱和边或白尖残留点。
    for (int iteration = 0; iteration < 20; ++iteration) {
        std::vector<double> errors;
        errors.reserve(points.size());
        for (const auto& point : points) {
            const double dx = point.x - cx, dy = point.y - cy;
            errors.push_back(std::hypot(dx,dy) - r);
        }
        const double medianError = median(errors);
        std::vector<double> deviations;
        deviations.reserve(errors.size());
        for (const double error : errors) deviations.push_back(std::abs(error - medianError));
        const double scale = std::max(0.05,1.4826 * median(deviations));
        cv::Matx33d matrix(0,0,0,0,0,0,0,0,0);
        cv::Vec3d vector(0,0,0);
        for (std::size_t i = 0; i < points.size(); ++i) {
            const double dx = points[i].x - cx, dy = points[i].y - cy;
            const double distance = std::hypot(dx,dy);
            if (distance < 1e-9) continue;
            const double error = distance - r;
            const double weight = std::abs(error) <= 1e-9 ? 1.0 :
                std::min(1.0,2.0 * scale / std::abs(error));
            const double w2 = weight * weight;
            const double j0 = -dx / distance, j1 = -dy / distance, j2 = -1.0;
            const double jac[3] = {j0,j1,j2};
            for (int row = 0; row < 3; ++row) {
                vector[row] += w2 * jac[row] * error;
                for (int col = 0; col < 3; ++col)
                    matrix(row,col) += w2 * jac[row] * jac[col];
            }
        }
        cv::Vec3d step;
        if (!cv::solve(matrix,vector,step,cv::DECOMP_SVD)) return false;
        cx -= step[0]; cy -= step[1]; r -= step[2];
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(r) || r <= 0) return false;
        if (cv::norm(step) < 1e-9) break;
    }
    std::vector<double> absolute;
    absolute.reserve(points.size());
    for (const auto& point : points)
        absolute.push_back(std::abs(std::hypot(point.x - cx,point.y - cy) - r));
    const double errorMedian = median(absolute);
    double sum = 0;
    for (const double error : absolute) sum += error;
    center = {cx,cy};
    radius = r;
    residual = sum / static_cast<double>(absolute.size());
    return true;
}
bool fit_robust_circle(const std::vector<cv::Point2d>& points,CircleFit& fit) {
    if (points.size() < 15) return false;
    cv::Point2d center;
    double radius = 0, residual = 0;
    if (!fit_circle_points(points,center,radius,residual)) return false;
    std::vector<double> errors;
    errors.reserve(points.size());
    for (const auto& point : points)
        errors.push_back(std::abs(std::hypot(point.x - center.x,point.y - center.y) - radius));
    const double threshold = std::max(0.35,3.0 * median(errors));
    std::vector<cv::Point2d> filtered;
    filtered.reserve(points.size());
    for (std::size_t i = 0; i < points.size(); ++i)
        if (errors[i] <= threshold) filtered.push_back(points[i]);
    if (filtered.size() >= 15 && filtered.size() < points.size()) {
        if (!fit_circle_points(filtered,center,radius,residual)) return false;
        errors.clear();
        for (const auto& point : filtered)
            errors.push_back(std::abs(std::hypot(point.x - center.x,point.y - center.y) - radius));
        double sum = 0;
        for (const double error : errors) sum += error;
        residual = sum / static_cast<double>(errors.size());
        fit.edges = static_cast<int>(filtered.size());
    } else {
        fit.edges = static_cast<int>(points.size());
    }
    fit.valid = true;
    fit.center = center;
    fit.radius = radius;
    fit.residual = residual;
    return true;
}
bool marker_core_color(const cv::Mat& frame,const cv::Mat& color_labels,int label,
                       const cv::Rect& box,cv::Vec3d& color) {
    if (frame.empty() || frame.type() != CV_8UC3 || color_labels.empty() ||
        box.width <= 0 || box.height <= 0) return false;
    cv::Mat mask(box.height,box.width,CV_8U,cv::Scalar(0));
    int count = 0;
    for (int y = 0; y < box.height; ++y) {
        const int source_y = box.y + y;
        if (source_y < 0 || source_y >= color_labels.rows) continue;
        const auto* row = color_labels.ptr<int>(source_y);
        auto* target = mask.ptr<unsigned char>(y);
        for (int x = 0; x < box.width; ++x) {
            const int source_x = box.x + x;
            if (source_x < 0 || source_x >= color_labels.cols) continue;
            if (row[source_x] == label) { target[x] = 255; ++count; }
        }
    }
    if (count == 0) return false;
    static const cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE,{5,5});
    cv::Mat eroded;
    cv::erode(mask,eroded,kernel);
    cv::Mat use = cv::countNonZero(eroded) >= 8 ? eroded : mask;
    const cv::Scalar mean = cv::mean(frame(box),use);
    color = {mean[0],mean[1],mean[2]};
    return true;
}
bool fit_subpixel_circle(const cv::Mat& frame,const cv::Mat& color_labels,int label,
                         const cv::Rect& label_box,const cv::Point2d& initial_center,
                         double yaw_deg,double estimated_radius,CircleFit& fit) {
    cv::Vec3d marker;
    if (!marker_core_color(frame,color_labels,label,label_box,marker)) return false;
    // 局部白尖软掩码只建在图标周围，避免整帧额外扫描；软权重来自抗锯齿白度。
    const int radius_window = 26;
    const int roi_x = std::max(0,static_cast<int>(std::floor(initial_center.x)) - radius_window);
    const int roi_y = std::max(0,static_cast<int>(std::floor(initial_center.y)) - radius_window);
    const int roi_w = std::min(frame.cols,static_cast<int>(std::ceil(initial_center.x)) +
        radius_window + 1) - roi_x;
    const int roi_h = std::min(frame.rows,static_cast<int>(std::ceil(initial_center.y)) +
        radius_window + 1) - roi_y;
    if (roi_w <= 0 || roi_h <= 0) return false;
    cv::Mat white_score_map(roi_h,roi_w,CV_32F,cv::Scalar(0));
    for (int y = 0; y < roi_h; ++y) {
        const auto* source = frame.ptr<cv::Vec3b>(roi_y + y);
        auto* target = white_score_map.ptr<float>(y);
        for (int x = 0; x < roi_w; ++x) {
            const auto& pixel = source[roi_x + x];
            target[x] = static_cast<float>(white_score(
                cv::Vec3d(pixel[0],pixel[1],pixel[2])));
        }
    }
    constexpr int kRayCount = 120; // 每 3° 一条射线，兼顾亚像素精度与 ~1ms 热路径
    static const auto kRayDirs = []() {
        std::array<cv::Point2d, kRayCount> dirs{};
        for (int i = 0; i < kRayCount; ++i) {
            const double angle = (i * 3) / kDegreesPerRadian;
            dirs[static_cast<std::size_t>(i)] = {std::cos(angle), std::sin(angle)};
        }
        return dirs;
    }();
    const auto median7 = [](std::array<double, 7>& v) -> double {
        std::nth_element(v.begin(), v.begin() + 3, v.end());
        return v[3];
    };
    struct Ray {
        double dx = 0, dy = 0;
        cv::Vec3d local{};
        cv::Vec3d contrast{};
        double denominator = 0;
    };
    std::vector<cv::Point2d> edges;
    edges.reserve(kRayCount);
    std::vector<Ray> rays;
    rays.reserve(kRayCount);
    std::vector<Ray> consistent_rays;
    consistent_rays.reserve(kRayCount);
    std::vector<double> bg_values;
    bg_values.reserve(kRayCount);
    std::array<double, 101> alphas{};
    cv::Point2d last_bg_center = initial_center;
    bool has_bg = false;

    const double yaw_radians = yaw_deg / kDegreesPerRadian;
    const cv::Point2d arrow(std::sin(yaw_radians),-std::cos(yaw_radians));
    cv::Point2d current = initial_center;
    CircleFit result;
    for (int iteration = 0; iteration < 3; ++iteration) {
        edges.clear();
        // 外环/内环背景仅在首轮或圆心漂移超过 0.75px 时重新采样，避免每轮重复 14×N 次双线性插值。
        if (!has_bg || cv::norm(current - last_bg_center) > 0.75) {
            rays.clear();
            for (int i = 0; i < kRayCount; ++i) {
                const cv::Point2d& direction = kRayDirs[static_cast<std::size_t>(i)];
                if (direction.dot(arrow) > 0.8) continue;
                std::array<std::array<double,7>,3> inner{};
                std::array<std::array<double,7>,3> outer{};
                for (int sample = 0; sample < 7; ++sample) {
                    const double inner_radius = estimated_radius + 1.5 + sample * 0.25;
                    const double outer_radius = estimated_radius + 4.0 + sample * 1.0;
                    cv::Vec3d inner_value,outer_value;
                    bilinear_bgr(frame,current.x + inner_radius * direction.x,
                        current.y + inner_radius * direction.y,inner_value);
                    bilinear_bgr(frame,current.x + outer_radius * direction.x,
                        current.y + outer_radius * direction.y,outer_value);
                    for (int channel = 0; channel < 3; ++channel) {
                        inner[channel][sample] = inner_value[channel];
                        outer[channel][sample] = outer_value[channel];
                    }
                }
                double inner_local[3] = {}, outer_local[3] = {};
                for (int channel = 0; channel < 3; ++channel) {
                    inner_local[channel] = median7(inner[channel]);
                    outer_local[channel] = median7(outer[channel]);
                }
                const cv::Vec3d ring_difference(
                    inner_local[0] - outer_local[0],inner_local[1] - outer_local[1],
                    inner_local[2] - outer_local[2]);
                const double* local = std::sqrt(ring_difference.dot(ring_difference)) > 25.0
                    ? inner_local : outer_local;
                const cv::Vec3d contrast(marker[0] - local[0],marker[1] - local[1],marker[2] - local[2]);
                const double denominator = contrast.dot(contrast);
                if (denominator < 900.0) continue;
                rays.push_back({direction.x,direction.y,{local[0],local[1],local[2]},contrast,denominator});
            }
            if (rays.size() < 12) return false;
            cv::Vec3d median_background{};
            for (int channel = 0; channel < 3; ++channel) {
                bg_values.clear();
                for (const auto& ray : rays) bg_values.push_back(ray.local[channel]);
                const std::size_t mid = bg_values.size() / 2;
                std::nth_element(bg_values.begin(), bg_values.begin() + static_cast<std::ptrdiff_t>(mid), bg_values.end());
                median_background[channel] = bg_values[mid];
            }
            consistent_rays.clear();
            for (const auto& ray : rays) {
                const cv::Vec3d difference = ray.local - median_background;
                if (std::sqrt(difference.dot(difference)) <= 40.0)
                    consistent_rays.push_back(ray);
            }
            if (consistent_rays.size() * 10 >= rays.size() * 6 && consistent_rays.size() >= 20)
                rays.swap(consistent_rays);
            last_bg_center = current;
            has_bg = true;
        }
        for (const auto& ray : rays) {
            const double direction_x = ray.dx, direction_y = ray.dy;
            const double local[3] = {ray.local[0],ray.local[1],ray.local[2]};
            const cv::Vec3d contrast = ray.contrast;
            const double denominator = ray.denominator;
            for (int sample = 0; sample < 101; ++sample) {
                const double radius = 5.0 + sample * 0.1;
                cv::Vec3d value;
                bilinear_bgr(frame,current.x + radius * direction_x,
                    current.y + radius * direction_y,value);
                const cv::Vec3d pixel(value[0] - local[0],value[1] - local[1],value[2] - local[2]);
                alphas[sample] = pixel.dot(contrast) / denominator;
            }
            bool white_near = false;
            for (int sample = 10; sample <= 80; ++sample) {
                const double radius = 5.0 + sample * 0.1;
                const double x = current.x + radius * direction_x - roi_x;
                const double y = current.y + radius * direction_y - roi_y;
                if (bilinear_score(white_score_map,x,y) > 0.35) { white_near = true; break; }
            }
            if (white_near) continue;
            if (alphas[0] < 0.3 || alphas[100] > 0.3) continue;
            double crossing = 0;
            bool found = false;
            for (int sample = 0; sample < 100; ++sample) {
                if (alphas[sample] >= 0.5 && alphas[sample + 1] < 0.5) {
                    const double fraction = (alphas[sample] - 0.5) /
                        (alphas[sample] - alphas[sample + 1]);
                    crossing = 5.0 + (sample + fraction) * 0.1;
                    found = true;
                    break;
                }
            }
            if (!found || crossing <= 7.0 || crossing >= 12.5) continue;
            {
                const int crossing_index = std::clamp(
                    static_cast<int>((crossing - 5.0) / 0.1),0,100);
                double sum_r = 0, sum_a = 0, sum_rr = 0, sum_ra = 0;
                int count = 0;
                for (int sample = std::max(0,crossing_index - 15);
                     sample <= std::min(100,crossing_index + 15); ++sample) {
                    if (alphas[sample] < 0.15 || alphas[sample] > 0.85) continue;
                    const double radius = 5.0 + sample * 0.1;
                    sum_r += radius;
                    sum_a += alphas[sample];
                    sum_rr += radius * radius;
                    sum_ra += radius * alphas[sample];
                    ++count;
                }
                const double slope_denom = count * sum_rr - sum_r * sum_r;
                if (count < 3 || std::abs(slope_denom) < 1e-12) continue;
                const double slope = (count * sum_ra - sum_r * sum_a) / slope_denom;
                const double intercept = (sum_a - slope * sum_r) / count;
                if (slope >= -0.05) continue;
                crossing = (0.5 - intercept) / slope;
                if (crossing <= 7.0 || crossing >= 12.5) continue;
            }
            const int crossing_index = std::clamp(
                static_cast<int>((crossing - 5.0) / 0.1),0,100);
            double before_min = 1.0, after_max = 0.0;
            const int before_begin = std::max(0, crossing_index - 18);
            const int before_end = std::max(before_begin, crossing_index - 4);
            for (int sample = before_begin; sample <= before_end; ++sample)
                before_min = std::min(before_min,alphas[sample]);
            for (int sample = std::min(100,crossing_index + 4); sample <= 100; ++sample)
                after_max = std::max(after_max,alphas[sample]);
            if (before_min < 0.3 || after_max > 0.5) continue;
            edges.emplace_back(current.x + crossing * direction_x,
                current.y + crossing * direction_y);
        }
        if (edges.size() < 15) return false;
        if (!fit_robust_circle(edges,result)) return false;
        const double shift = cv::norm(result.center - current);
        current = result.center;
        if (shift < 1e-4) break;
    }
    if (!result.valid || !std::isfinite(result.radius) || result.radius < 6.0 ||
        result.radius > 16.0 || result.residual > 0.5 || result.edges < 15) return false;
    fit = result;
    return true;
}
bool fit_tip_from_white(const cv::Mat& white_labels,int label,const cv::Rect& box,
                        const cv::Point2d& center,double radius,cv::Point2d& tip,double& yaw_deg) {
    if (box.width <= 0 || box.height <= 0) return false;
    std::vector<cv::Point2d> boundary;
    for (int y = 0; y < box.height; ++y) {
        const int source_y = box.y + y;
        if (source_y < 0 || source_y >= white_labels.rows) continue;
        const auto* row = white_labels.ptr<int>(source_y);
        for (int x = 0; x < box.width; ++x) {
            const int source_x = box.x + x;
            if (source_x < 0 || source_x >= white_labels.cols || row[source_x] != label) continue;
            bool edge = false;
            for (int dy = -1; dy <= 1 && !edge; ++dy) {
                const int ny = source_y + dy;
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = source_x + dx;
                    if (ny < 0 || ny >= white_labels.rows || nx < 0 || nx >= white_labels.cols ||
                        white_labels.at<int>(ny,nx) != label) {
                        edge = true; break;
                    }
                }
            }
            if (!edge) continue;
            // 统一使用像素索引坐标系，与 bilinear_bgr / fit.center 保持一致，避免 (+0.5,+0.5) 错位引入 1 次谐波角误差。
            const cv::Point2d point(static_cast<double>(source_x),static_cast<double>(source_y));
            if (std::abs(cv::norm(point - center) - radius) <= 1.2) continue;
            boundary.push_back(point);
        }
    }
    if (boundary.size() < 4) return false;
    std::size_t apex_index = 0;
    double farthest = -1;
    for (std::size_t i = 0; i < boundary.size(); ++i) {
        const double distance = cv::norm(boundary[i] - center);
        if (distance > farthest) { farthest = distance; apex_index = i; }
    }
    const cv::Point2d apex0 = boundary[apex_index];
    cv::Point2d axis = apex0 - center;
    const double axis_length = cv::norm(axis);
    if (axis_length < 1e-6) return false;
    axis *= 1.0 / axis_length;
    std::vector<cv::Point2d> left, right;
    for (const auto& point : boundary) {
        const cv::Point2d offset = point - center;
        const double cross = axis.x * offset.y - axis.y * offset.x;
        if (cross > 0.2) left.push_back(point);
        else if (cross < -0.2) right.push_back(point);
    }
    if (left.size() < 2 || right.size() < 2) return false;
    left.push_back(apex0);
    right.push_back(apex0);
    cv::Mat left_mat(static_cast<int>(left.size()),2,CV_32F);
    cv::Mat right_mat(static_cast<int>(right.size()),2,CV_32F);
    for (std::size_t i = 0; i < left.size(); ++i) {
        left_mat.at<float>(static_cast<int>(i),0) = static_cast<float>(left[i].x);
        left_mat.at<float>(static_cast<int>(i),1) = static_cast<float>(left[i].y);
    }
    for (std::size_t i = 0; i < right.size(); ++i) {
        right_mat.at<float>(static_cast<int>(i),0) = static_cast<float>(right[i].x);
        right_mat.at<float>(static_cast<int>(i),1) = static_cast<float>(right[i].y);
    }
    cv::Vec4f left_line, right_line;
    cv::fitLine(left_mat,left_line,cv::DIST_L2,0,0.01,0.01);
    cv::fitLine(right_mat,right_line,cv::DIST_L2,0,0.01,0.01);
    const cv::Point2d l0(left_line[2],left_line[3]), ld(left_line[0],left_line[1]);
    const cv::Point2d r0(right_line[2],right_line[3]), rd(right_line[0],right_line[1]);
    const double determinant = ld.x * (-rd.y) - ld.y * (-rd.x);
    if (std::abs(determinant) < 1e-9) return false;
    const cv::Point2d rhs = r0 - l0;
    const double step = (rhs.x * (-rd.y) - rhs.y * (-rd.x)) / determinant;
    const cv::Point2d refined = l0 + step * ld;
    if (!std::isfinite(refined.x) || !std::isfinite(refined.y) ||
        cv::norm(refined - center) > 20.0 || cv::norm(refined - apex0) > 6.0) return false;
    tip = refined;
    yaw_deg = wrap_degrees(std::atan2(refined.x - center.x,
        -(refined.y - center.y)) * kDegreesPerRadian);
    return std::isfinite(yaw_deg);
}
// 连续抗锯齿白度软质心：利用 CS2 自身白尖等腰三角形的左右对称性，
// 在拟合圆心外侧扇区内对连续白度积分，避免二值单像素边界跳变引起的 2°～4° 甩动。
bool fit_tip_soft_centroid(const cv::Mat& frame,const cv::Point2d& center,double radius,
                           double coarse_yaw_deg,cv::Point2d& tip,double& yaw_deg) {
    if (frame.empty() || !std::isfinite(center.x) || !std::isfinite(center.y) ||
        !std::isfinite(radius) || radius < 5.0 || !std::isfinite(coarse_yaw_deg)) return false;
    const int win = static_cast<int>(std::ceil(radius + 10.0));
    const int x0 = std::max(0,static_cast<int>(std::floor(center.x)) - win);
    const int y0 = std::max(0,static_cast<int>(std::floor(center.y)) - win);
    const int x1 = std::min(frame.cols - 1,static_cast<int>(std::ceil(center.x)) + win);
    const int y1 = std::min(frame.rows - 1,static_cast<int>(std::ceil(center.y)) + win);
    const double coarse_rad = coarse_yaw_deg / kDegreesPerRadian;
    const double ax = std::sin(coarse_rad), ay = -std::cos(coarse_rad);
    const double r_min = std::max(5.0,radius - 1.0);
    const double r_max = radius + 9.0;
    double sum_w = 0, sum_wx = 0, sum_wy = 0;
    for (int y = y0; y <= y1; ++y) {
        const auto* row = frame.ptr<cv::Vec3b>(y);
        for (int x = x0; x <= x1; ++x) {
            const double dx = static_cast<double>(x) - center.x;
            const double dy = static_cast<double>(y) - center.y;
            const double dist = std::hypot(dx,dy);
            if (dist < r_min || dist > r_max) continue;
            const double cos_ang = (dx * ax + dy * ay) / dist;
            if (cos_ang < 0.45) continue;
            const auto& px = row[x];
            const double low = static_cast<double>(std::min({px[0],px[1],px[2]}));
            const double high = static_cast<double>(std::max({px[0],px[1],px[2]}));
            const double spread = high - low;
            const double w = std::clamp((low - 170.0) / 80.0,0.0,1.0) *
                std::clamp((45.0 - spread) / 35.0,0.0,1.0);
            if (w <= 0.0) continue;
            sum_w += w;
            sum_wx += w * dx;
            sum_wy += w * dy;
        }
    }
    if (sum_w < 3.5) return false;
    const double mx = sum_wx / sum_w;
    const double my = sum_wy / sum_w;
    if (std::hypot(mx,my) < 4.0) return false;
    tip = {center.x + mx, center.y + my};
    const double raw_yaw = std::atan2(mx,-my) * kDegreesPerRadian;
    yaw_deg = wrap_degrees(raw_yaw - kSelfWhiteTipYawOffsetScreenDeg);
    return std::isfinite(yaw_deg);
}
cv::Point2d farthest_point(const cv::Mat& labels, int label, const cv::Point2d& origin) {
    cv::Point2d best = origin;
    double best_distance = -1;
    for (int y = 0; y < labels.rows; ++y) {
        const auto* row = labels.ptr<int>(y);
        for (int x = 0; x < labels.cols; ++x) {
            if (row[x] != label) continue;
            const double dx = static_cast<double>(x) - origin.x, dy = static_cast<double>(y) - origin.y;
            const double distance = dx*dx + dy*dy;
            if (distance > best_distance) {
                best_distance = distance;
                best = {static_cast<double>(x), static_cast<double>(y)};
            }
        }
    }
    return best;
}

struct TipGeometry {
    bool valid = false;
    cv::Point sample_center{};
    cv::Vec3d marker_seed{};
};

// 颜色无关的回退定位：白尖三角形以最长边为底、对角顶点为尖，箭头方向指向尖顶。
// 圆盘中心位于底边中点沿箭头反方向约一个图标半径处；从该预测中心附近采样
// 高饱和像素得到 marker 颜色种子，用于后续自适应色差分割，不依赖黄/蓝等固定色域。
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

struct LocalColorMatch {
    bool valid = false;
    Blob circle;
    cv::Mat labels;
    cv::Vec3d color{};
};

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
}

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
                    white_labels, candidates[i].tip.label, candidates[i].circle.enclosing_center);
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
                return result;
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
                return result;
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
                return result;
            }
        }

        if (chosen_idx >= 0) {
            owned_circle = candidates[chosen_idx].circle;
            owned_tip = candidates[chosen_idx].tip;
            chosen_labels = std::move(candidates[chosen_idx].labels);
            primary_path = candidates[chosen_idx].primary;
            pairs.clear();
            pairs.push_back({&owned_circle, &owned_tip, candidates[chosen_idx].pair_dist});
            use_owned_pair = true;
            result.pair_count = 1;
        }
    }

    if (!use_owned_pair && pairs.size() != 1) {
        // 有些地图的雷达底图本身就是高饱和彩色（如 Anubis 的黄褐/青绿），
        // 通用高饱和掩码会和自身圆连成大片区域，导致唯一配对消失。回退时从
        // 白尖三角形几何预测圆盘中心，并在预测中心附近自适应采样 marker 色，
        // 再用色差与几何唯一配对；整条路径不依赖具体颜色、站位、相位或 yaw。
        if (pairs.empty()) {
            bool found = false;
            bool ambiguous = false;
            cv::Mat adaptive_labels;
            Blob adaptive_circle;
            int adaptive_tip_index = -1;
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
            if (found && !ambiguous) {
                circles.clear();
                circles.push_back(adaptive_circle);
                pairs.clear();
                const double distance = cv::norm(circles.back().center -
                    tips[adaptive_tip_index].center);
                pairs.push_back({&circles.back(),&tips[adaptive_tip_index],distance});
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
    const auto tip = farthest_point(white_labels,pair.tip->label,center);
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
