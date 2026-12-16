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
// 锚点的偏移”和“既有标定使用的朝向 0° 彩色质心参考偏移”。中心偏移在全部
// 10 图真实旋转帧上用 1° 射线、±37° 白尖锥、内/外环差 25 与过渡带线性拟合
// 重新标定；参考偏移保持既有朝向 0° 彩色质心约定，供只读诊断对照。
constexpr double kSelfMarkerCenterOffsetPerRadiusX = -0.059684641;
constexpr double kSelfMarkerCenterOffsetPerRadiusY = -0.051411045;
constexpr double kSelfMarkerReferenceOffsetPerRadiusX = -0.050106;
constexpr double kSelfMarkerReferenceOffsetPerRadiusY = -0.032557;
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
    if (points.size() < 20) return false;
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
    if (filtered.size() >= 20 && filtered.size() < points.size()) {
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
    cv::Mat eroded;
    cv::erode(mask,eroded,cv::getStructuringElement(cv::MORPH_ELLIPSE,{5,5}));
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
    const double yaw_radians = yaw_deg / kDegreesPerRadian;
    const cv::Point2d arrow(std::sin(yaw_radians),-std::cos(yaw_radians));
    cv::Point2d current = initial_center;
    CircleFit result;
    for (int iteration = 0; iteration < 3; ++iteration) {
        std::vector<cv::Point2d> edges;
        edges.reserve(220);
        struct Ray {
            int degree = 0;
            double dx = 0, dy = 0;
            cv::Vec3d local{};
            cv::Vec3d contrast{};
            double denominator = 0;
        };
        std::vector<Ray> rays;
        rays.reserve(180);
        for (int degree = 0; degree < 360; ++degree) {
            const double angle = degree / kDegreesPerRadian;
            const cv::Point2d direction(std::cos(angle),std::sin(angle));
            // 白尖真实像素由 white_near 排除；固定锥只保留紧贴白尖的保守范围，
            // 避免把其余干净圆弧一起丢掉而放大非圆图标形状的拟合偏差。
            if (direction.dot(arrow) > 0.8) continue;
            // 背景同时取贴近图标的内环和较远的外环：两者一致时用外环抑制
            // 抗锯齿/压缩拖尾；外环跨入地图边界或装饰线时退回内环。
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
                std::array<double,7> inner_values = inner[channel];
                std::array<double,7> outer_values = outer[channel];
                std::sort(inner_values.begin(),inner_values.end());
                std::sort(outer_values.begin(),outer_values.end());
                inner_local[channel] = inner_values[3];
                outer_local[channel] = outer_values[3];
            }
            const cv::Vec3d ring_difference(
                inner_local[0] - outer_local[0],inner_local[1] - outer_local[1],
                inner_local[2] - outer_local[2]);
            const double* local = std::sqrt(ring_difference.dot(ring_difference)) > 25.0
                ? inner_local : outer_local;
            const cv::Vec3d contrast(marker[0] - local[0],marker[1] - local[1],marker[2] - local[2]);
            const double denominator = contrast.dot(contrast);
            if (denominator < 900.0) continue;
            rays.push_back({degree,direction.x,direction.y,{local[0],local[1],local[2]},contrast,denominator});
        }
        if (rays.size() < 20) return false;
        // 底图若存在与多数环带颜色显著不同的局部结构（绿框、墙体边缘等），
        // 其 alpha 投影会污染圆心；仅当多数背景一致时才按中位背景剔除离群方向，
        // 背景本身分成两大片时保留全部方向，避免只剩局部弧段导致拟合病态。
        cv::Vec3d median_background{};
        for (int channel = 0; channel < 3; ++channel) {
            std::vector<double> values;
            values.reserve(rays.size());
            for (const auto& ray : rays) values.push_back(ray.local[channel]);
            std::sort(values.begin(),values.end());
            median_background[channel] = values[values.size() / 2];
        }
        std::vector<Ray> consistent_rays;
        consistent_rays.reserve(rays.size());
        for (const auto& ray : rays) {
            const cv::Vec3d difference = ray.local - median_background;
            if (std::sqrt(difference.dot(difference)) <= 40.0)
                consistent_rays.push_back(ray);
        }
        if (consistent_rays.size() * 10 >= rays.size() * 6 && consistent_rays.size() >= 50)
            rays = std::move(consistent_rays);
        for (const auto& ray : rays) {
            const double direction_x = ray.dx, direction_y = ray.dy;
            const double local[3] = {ray.local[0],ray.local[1],ray.local[2]};
            const cv::Vec3d contrast = ray.contrast;
            const double denominator = ray.denominator;
            std::array<double,101> alphas{};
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
            // 只用 0.5 交点时，单点量化会把亚像素边缘噪声带入圆心；在过渡带
            // （alpha 0.15..0.85）做线性拟合再取 0.5，平均掉两侧采样噪声。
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
                const double denominator = count * sum_rr - sum_r * sum_r;
                if (count < 3 || std::abs(denominator) < 1e-12) continue;
                const double slope = (count * sum_ra - sum_r * sum_a) / denominator;
                const double intercept = (sum_a - slope * sum_r) / count;
                if (slope >= -0.05) continue;
                crossing = (0.5 - intercept) / slope;
                if (crossing <= 7.0 || crossing >= 12.5) continue;
            }
            // 过渡前后也必须是干净的实心/背景，避免把相邻色块边缘算进圆拟合。
            const int crossing_index = std::clamp(
                static_cast<int>((crossing - 5.0) / 0.1),0,100);
            double before_min = 1.0, after_max = 0.0;
            for (int sample = 0; sample <= std::max(0,crossing_index - 4); ++sample)
                before_min = std::min(before_min,alphas[sample]);
            for (int sample = std::min(100,crossing_index + 4); sample <= 100; ++sample)
                after_max = std::max(after_max,alphas[sample]);
            if (before_min < 0.3 || after_max > 0.5) continue;
            edges.emplace_back(current.x + crossing * direction_x,
                current.y + crossing * direction_y);
        }
        if (edges.size() < 20) return false;
        if (!fit_robust_circle(edges,result)) return false;
        const double shift = cv::norm(result.center - current);
        current = result.center;
        if (shift < 1e-4) break;
    }
    if (!result.valid || !std::isfinite(result.radius) || result.radius < 6.0 ||
        result.radius > 16.0 || result.residual > 0.5 || result.edges < 20) return false;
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
            const cv::Point2d point(source_x + 0.5,source_y + 0.5);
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
    // 只有原始高饱和色块路径建立过旧朝向 0° 彩色质心参考补偿；绿色覆盖/
    // 箭头色域补检是后来的兼容路径，旧参考仅保留诊断，正式输出统一走下面的
    // 亚像素玩家锚点拟合。
    bool primary_path = true;
    // 记录当前配对所用的彩色掩码标签；绿色排除/窄色域补检也要在同一掩码上
    // 做亚像素圆拟合，否则这些地图只能停留在旧彩色质心参考。
    cv::Mat chosen_labels = color_labels;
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
                chosen_labels = greenless_labels;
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
                    chosen_labels = arrow_labels;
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
    // 所有唯一配对路径（原始色块、去绿边、窄色域补检）都用同一套抗锯齿
    // 圆边缘拟合估计真实玩家锚点；拟合质量门禁仍沿用半径/残差/边缘点约束。
    {
        CircleFit fit;
        if (fit_subpixel_circle(frame,chosen_labels,pair.circle->label,pair.circle->box,
                center,result.yaw_screen_deg,pair.distance * 0.75,fit) &&
            cv::norm(fit.center - center) <= 8.0) {
            const double radians = result.yaw_screen_deg / kDegreesPerRadian;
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
            result.refined = true;
            result.fit_circle_x = fit.center.x;
            result.fit_circle_y = fit.center.y;
            result.fit_radius = fit.radius;
            result.fit_residual = fit.residual;
            result.fit_edges = fit.edges;
            result.fit_anchor_x = anchor.x;
            result.fit_anchor_y = anchor.y;
            result.fit_reference_x = refined_position.x;
            result.fit_reference_y = refined_position.y;
            cv::Point2d refined_tip;
            double refined_yaw = 0;
            if (fit_tip_from_white(white_labels,pair.tip->label,pair.tip->box,
                    fit.center,fit.radius,refined_tip,refined_yaw)) {
                result.fit_tip_valid = true;
                result.fit_tip_x = refined_tip.x;
                result.fit_tip_y = refined_tip.y;
                result.fit_yaw_screen_deg = refined_yaw;
            }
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
