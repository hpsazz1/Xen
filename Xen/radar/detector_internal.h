#ifndef XEN_RADAR_DETECTOR_INTERNAL_H
#define XEN_RADAR_DETECTOR_INTERNAL_H

#include "radar/detector.h"
#include "radar/radar.h"

#include <vector>
#include <opencv2/core.hpp>

namespace radar::detail {

inline constexpr double kAdaptiveMarkerBaseDistance = 10.0;
inline constexpr double kAdaptiveMarkerColorThreshold = 90.0;
inline constexpr double kAdaptiveMarkerPairMin = 8.0;
inline constexpr double kAdaptiveMarkerPairMax = 17.5;

struct Blob {
    int label = 0;
    int area = 0;
    cv::Rect box;
    cv::Point2d center;
    cv::Point2d enclosing_center;
};

struct CircleFit {
    bool valid = false;
    cv::Point2d center{};
    double radius = 0;
    double residual = 0;
    int edges = 0;
};

struct TipGeometry {
    bool valid = false;
    cv::Point sample_center{};
    cv::Vec3d marker_seed{};
};

struct LocalColorMatch {
    bool valid = false;
    Blob circle;
    cv::Mat labels;
    cv::Vec3d color{};
};

std::vector<Blob> components(const cv::Mat& mask, cv::Mat& labels, int min_area = 1);
double median(std::vector<double> values);
bool marker_core_color(const cv::Mat& frame, const cv::Mat& color_labels, int label,
                       const cv::Rect& box, cv::Vec3d& color);
bool fit_subpixel_circle(const cv::Mat& frame, const cv::Mat& color_labels, int label,
                         const cv::Rect& label_box, const cv::Point2d& initial_center,
                         double yaw_deg, double estimated_radius, CircleFit& fit);
bool fit_tip_from_white(const cv::Mat& white_labels, int label, const cv::Rect& box,
                        const cv::Point2d& center, double radius, cv::Point2d& tip, double& yaw_deg);
bool fit_tip_soft_centroid(const cv::Mat& frame, const cv::Point2d& center, double radius,
                           double coarse_yaw_deg, cv::Point2d& tip, double& yaw_deg);
cv::Point2d farthest_point(const cv::Mat& labels, int label, const cv::Point2d& origin,
                           const cv::Rect& roi = {});

TipGeometry tip_geometry(const cv::Mat& frame, const cv::Mat& white_labels,
                         const Blob& tip, double base_distance);
double bgr_distance(const cv::Vec3d& a, const cv::Vec3d& b) noexcept;
double compute_diff_fov_cone_score(const cv::Mat& frame, const cv::Mat& bg_gray,
                                   const cv::Point2d& circle_center,
                                   const cv::Point2d& tip_point);
LocalColorMatch extract_local_color_circle(const cv::Mat& frame, const Blob& tip,
                                           const cv::Vec3d& seed, double color_tol,
                                           bool allow_partial_c4, const cv::Mat& denoise);

struct MultiCandidateSelection {
    bool handled = false;
    bool matched = false;
    Blob circle;
    Blob tip;
    cv::Mat labels;
    double pair_dist = 0;
    bool primary = true;
};

MultiCandidateSelection select_multi_candidate(
    const cv::Mat& frame,
    const cv::Mat& white_labels,
    const cv::Mat& color_labels,
    const cv::Mat& denoise,
    const std::vector<Blob>& tips,
    const std::vector<Blob>& circles,
    const DetectOptions& options,
    Detection& result);

bool find_adaptive_pair(
    const cv::Mat& frame,
    const cv::Mat& white_labels,
    const cv::Mat& denoise,
    const std::vector<Blob>& tips,
    Blob& adaptive_circle,
    int& adaptive_tip_index,
    cv::Mat& adaptive_labels);

} // namespace radar::detail

#endif // XEN_RADAR_DETECTOR_INTERNAL_H
