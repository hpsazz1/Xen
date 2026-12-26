#ifndef XEN_DETECTOR_POSTPROCESS_INTERNAL_H
#define XEN_DETECTOR_POSTPROCESS_INTERNAL_H

#include "detector/postprocess.h"

namespace detector::detail {

bool valid_shape(const std::vector<int64_t>& shape) noexcept;
int bounded_pixel_index(double rounded, int low, int high) noexcept;
bool finite_box(float x1, float y1, float x2, float y2) noexcept;
bool make_xywh_detection(float cx, float cy, float width, float height,
                         float confidence, int class_id,
                         Detection& detection) noexcept;
float intersection_over_union(const Detection& a,
                              const Detection& b) noexcept;
bool valid_letterbox(const LetterBoxInfo& info) noexcept;
bool scale_detection(const Detection& input,
                     const LetterBoxInfo& info,
                     Detection& output) noexcept;
float bilinear_sample(const std::vector<float>& values,
                      int width, int height,
                      float x, float y) noexcept;
float bilinear_sample_binary_roi(
    const std::vector<std::uint8_t>& values,
    int full_width,
    int left,
    int top,
    int width,
    int height,
    float x,
    float y) noexcept;

} // namespace detector::detail

#endif // XEN_DETECTOR_POSTPROCESS_INTERNAL_H
