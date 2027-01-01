#include "radar/detector_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace radar::detail {

namespace {
constexpr double kSelfWhiteTipYawOffsetScreenDeg = 1.73;

bool bilinear_bgr(const cv::Mat& bgr, double x, double y, cv::Vec3d& value) {
    if (bgr.empty() || bgr.type() != CV_8UC3) return false;
    x = std::clamp(x, 0.0, static_cast<double>(bgr.cols) - 1.000001);
    y = std::clamp(y, 0.0, static_cast<double>(bgr.rows) - 1.000001);
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    x0 = std::clamp(x0, 0, std::max(0, bgr.cols - 2));
    y0 = std::clamp(y0, 0, std::max(0, bgr.rows - 2));
    const double fx = x - x0, fy = y - y0;
    const auto& p00 = bgr.at<cv::Vec3b>(y0, x0);
    const auto& p10 = bgr.at<cv::Vec3b>(y0, x0 + 1);
    const auto& p01 = bgr.at<cv::Vec3b>(y0 + 1, x0);
    const auto& p11 = bgr.at<cv::Vec3b>(y0 + 1, x0 + 1);
    for (int c = 0; c < 3; ++c)
        value[c] = (1.0 - fx) * (1.0 - fy) * p00[c] + fx * (1.0 - fy) * p10[c] +
            (1.0 - fx) * fy * p01[c] + fx * fy * p11[c];
    return true;
}

double white_score(const cv::Vec3d& bgr) {
    const double low = std::min({bgr[0], bgr[1], bgr[2]});
    const double high = std::max({bgr[0], bgr[1], bgr[2]});
    const double spread = high - low;
    return std::clamp((low - 190.0) / 60.0, 0.0, 1.0) *
        std::clamp((40.0 - spread) / 30.0, 0.0, 1.0);
}

double bilinear_score(const cv::Mat& score, double x, double y) {
    if (score.empty() || score.type() != CV_32F) return 0;
    x = std::clamp(x, 0.0, static_cast<double>(score.cols) - 1.000001);
    y = std::clamp(y, 0.0, static_cast<double>(score.rows) - 1.000001);
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    x0 = std::clamp(x0, 0, std::max(0, score.cols - 2));
    y0 = std::clamp(y0, 0, std::max(0, score.rows - 2));
    const double fx = x - x0, fy = y - y0;
    const auto* row0 = score.ptr<float>(y0);
    const auto* row1 = score.ptr<float>(y0 + 1);
    return (1.0 - fx) * (1.0 - fy) * row0[x0] + fx * (1.0 - fy) * row0[x0 + 1] +
        (1.0 - fx) * fy * row1[x0] + fx * fy * row1[x0 + 1];
}
} // namespace

std::vector<Blob> components(const cv::Mat& mask, cv::Mat& labels, int min_area) {
    cv::Mat stats, centroids;
    const int count = cv::connectedComponentsWithStats(mask,labels,stats,centroids,8,CV_32S);
    std::vector<Blob> result;
    const int area_floor = std::max(1, min_area);
    std::vector<std::vector<cv::Point>> pixels(static_cast<std::size_t>(count));
    std::vector<bool> keep(static_cast<std::size_t>(count), false);
    for (int label = 1; label < count; ++label) {
        if (stats.at<int>(label, cv::CC_STAT_AREA) >= area_floor) {
            keep[static_cast<std::size_t>(label)] = true;
        }
    }
    for (int y = 0; y < labels.rows; ++y) {
        const auto* row = labels.ptr<int>(y);
        for (int x = 0; x < labels.cols; ++x) {
            const int lbl = row[x];
            if (lbl > 0 && keep[static_cast<std::size_t>(lbl)]) {
                pixels[static_cast<std::size_t>(lbl)].push_back({x,y});
            }
        }
    }
    for (int label = 1; label < count; ++label) {
        if (!keep[static_cast<std::size_t>(label)]) continue;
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
cv::Point2d farthest_point(const cv::Mat& labels, int label, const cv::Point2d& origin,
                           const cv::Rect& roi) {
    cv::Point2d best = origin;
    double best_distance = -1;
    const cv::Rect bounds(0, 0, labels.cols, labels.rows);
    const cv::Rect scan = roi.empty() ? bounds : (roi & bounds);
    if (scan.empty()) return best;
    for (int y = scan.y; y < scan.y + scan.height; ++y) {
        const auto* row = labels.ptr<int>(y);
        for (int x = scan.x; x < scan.x + scan.width; ++x) {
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


} // namespace radar::detail
