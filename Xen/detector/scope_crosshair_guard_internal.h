#ifndef XEN_DETECTOR_SCOPE_CROSSHAIR_GUARD_INTERNAL_H
#define XEN_DETECTOR_SCOPE_CROSSHAIR_GUARD_INTERNAL_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <opencv2/core.hpp>

namespace detector::detail {

// CS2 开镜十字准星线检测与局部修补守卫：
// 1. 仅扫描中心 ±3 行/列及 ±10/±14 侧翼（约 14 行 + 14 列，未开镜时零图像拷贝、耗时 < 15us）；
// 2. 当中心十字存在全跨度（>=82% 长度暗像素 <68 且均值较侧翼跌落 >=18）时判定为开镜态，
//    按暗线深度与清晰度区分 SCOPED_BLURRY 与 SCOPED_SHARP；
// 3. 对开镜帧的 BGR 工作副本做 ±3/±5 px 邻域线性插值修补后再送入 YOLO 与光流，
//    彻底消除开镜黑十字把单个人体框切碎成 4–7 个象限残框及光流钉死问题。
enum class ScopeCrosshairState : std::uint8_t {
    UNSCOPED = 0,
    SCOPED_BLURRY = 1,
    SCOPED_SHARP = 2,
};

struct ScopeCrosshairGuardResult {
    ScopeCrosshairState state = ScopeCrosshairState::UNSCOPED;
    int crosshair_row = -1;
    int crosshair_col = -1;
    float min_row_mean = 255.0f;
    float min_col_mean = 255.0f;
    float row_flank_drop = 0.0f;
    float col_flank_drop = 0.0f;
};

namespace scope_detail {

inline std::uint8_t bgr_luma(const cv::Vec3b& px) noexcept {
    // BT.601 快速定点亮度 (0.114*B + 0.587*G + 0.299*R)
    return static_cast<std::uint8_t>(
        (29U * static_cast<unsigned>(px[0]) +
         150U * static_cast<unsigned>(px[1]) +
         77U * static_cast<unsigned>(px[2])) >> 8);
}

inline std::pair<float, float> scan_row_luma(const cv::Mat& image, int r, int dark_threshold = 68) noexcept {
    const int cols = image.cols;
    std::uint64_t sum = 0;
    int dark = 0;
    if (image.type() == CV_8UC3) {
        const auto* ptr = image.ptr<cv::Vec3b>(r);
        for (int x = 0; x < cols; ++x) {
            const std::uint8_t y = bgr_luma(ptr[x]);
            sum += y;
            if (y < dark_threshold) ++dark;
        }
    } else {
        const auto* ptr = image.ptr<std::uint8_t>(r);
        for (int x = 0; x < cols; ++x) {
            const std::uint8_t y = ptr[x];
            sum += y;
            if (y < dark_threshold) ++dark;
        }
    }
    return {
        static_cast<float>(sum) / static_cast<float>(cols),
        static_cast<float>(dark) / static_cast<float>(cols),
    };
}

inline std::pair<float, float> scan_col_luma(const cv::Mat& image, int c, int dark_threshold = 68) noexcept {
    const int rows = image.rows;
    std::uint64_t sum = 0;
    int dark = 0;
    if (image.type() == CV_8UC3) {
        for (int y = 0; y < rows; ++y) {
            const std::uint8_t l = bgr_luma(image.ptr<cv::Vec3b>(y)[c]);
            sum += l;
            if (l < dark_threshold) ++dark;
        }
    } else {
        for (int y = 0; y < rows; ++y) {
            const std::uint8_t l = image.ptr<std::uint8_t>(y)[c];
            sum += l;
            if (l < dark_threshold) ++dark;
        }
    }
    return {
        static_cast<float>(sum) / static_cast<float>(rows),
        static_cast<float>(dark) / static_cast<float>(rows),
    };
}

} // namespace scope_detail

inline ScopeCrosshairGuardResult evaluate_scope_crosshair(const cv::Mat& image) noexcept {
    ScopeCrosshairGuardResult out{};
    if (image.empty() || image.rows < 64 || image.cols < 64 ||
        (image.type() != CV_8UC3 && image.type() != CV_8UC1)) {
        return out;
    }
    const int cy = image.rows / 2;
    const int cx = image.cols / 2;

    const float flank_r = 0.25f * (
        scope_detail::scan_row_luma(image, cy - 14).first +
        scope_detail::scan_row_luma(image, cy - 10).first +
        scope_detail::scan_row_luma(image, cy + 10).first +
        scope_detail::scan_row_luma(image, cy + 14).first);
    const float flank_c = 0.25f * (
        scope_detail::scan_col_luma(image, cx - 14).first +
        scope_detail::scan_col_luma(image, cx - 10).first +
        scope_detail::scan_col_luma(image, cx + 10).first +
        scope_detail::scan_col_luma(image, cx + 14).first);

    const int r_dark_thresh = std::max(68, static_cast<int>(flank_r - 20.0f));
    const int c_dark_thresh = std::max(68, static_cast<int>(flank_c - 20.0f));

    int best_r = cy;
    float min_r_mean = 255.0f;
    float best_r_dark = 0.0f;
    for (int r = cy - 3; r <= cy + 3; ++r) {
        const auto [mean, dark_frac] = scope_detail::scan_row_luma(image, r, r_dark_thresh);
        if (mean < min_r_mean) {
            min_r_mean = mean;
            best_r = r;
            best_r_dark = dark_frac;
        }
    }

    int best_c = cx;
    float min_c_mean = 255.0f;
    float best_c_dark = 0.0f;
    for (int c = cx - 3; c <= cx + 3; ++c) {
        const auto [mean, dark_frac] = scope_detail::scan_col_luma(image, c, c_dark_thresh);
        if (mean < min_c_mean) {
            min_c_mean = mean;
            best_c = c;
            best_c_dark = dark_frac;
        }
    }

    const float r_drop = flank_r - min_r_mean;
    const float c_drop = flank_c - min_c_mean;

    out.crosshair_row = best_r;
    out.crosshair_col = best_c;
    out.min_row_mean = min_r_mean;
    out.min_col_mean = min_c_mean;
    out.row_flank_drop = r_drop;
    out.col_flank_drop = c_drop;

    const bool is_scoped =
        best_r_dark >= 0.80f && best_c_dark >= 0.80f &&
        (min_r_mean < 68.0f || r_drop >= 32.0f) &&
        (min_c_mean < 68.0f || c_drop >= 32.0f) &&
        r_drop >= 18.0f && c_drop >= 18.0f;
    if (!is_scoped) {
        out.state = ScopeCrosshairState::UNSCOPED;
        return out;
    }
    const bool is_sharp =
        min_r_mean < 38.0f && min_c_mean < 38.0f &&
        r_drop >= 30.0f && c_drop >= 30.0f;
    out.state = is_sharp ? ScopeCrosshairState::SCOPED_SHARP : ScopeCrosshairState::SCOPED_BLURRY;
    return out;
}

inline void repair_scope_crosshair_bgr(
        const cv::Mat& src_bgr,
        cv::Mat& dst_bgr,
        const ScopeCrosshairGuardResult& guard) noexcept {
    if (guard.state == ScopeCrosshairState::UNSCOPED ||
        src_bgr.empty() || src_bgr.type() != CV_8UC3 ||
        guard.crosshair_row < 0 || guard.crosshair_col < 0) {
        return;
    }
    src_bgr.copyTo(dst_bgr);
    const int hw = (guard.state == ScopeCrosshairState::SCOPED_SHARP) ? 3 : 5;
    const int r_top = std::max(0, guard.crosshair_row - hw);
    const int r_bot = std::min(dst_bgr.rows - 1, guard.crosshair_row + hw);
    if (r_bot > r_top + 1) {
        const auto* top_ptr = dst_bgr.ptr<cv::Vec3b>(r_top);
        const auto* bot_ptr = dst_bgr.ptr<cv::Vec3b>(r_bot);
        for (int r = r_top + 1; r < r_bot; ++r) {
            const float alpha = static_cast<float>(r - r_top) / static_cast<float>(r_bot - r_top);
            const float inv = 1.0f - alpha;
            auto* dst_ptr = dst_bgr.ptr<cv::Vec3b>(r);
            for (int x = 0; x < dst_bgr.cols; ++x) {
                dst_ptr[x][0] = static_cast<std::uint8_t>(std::lround(inv * top_ptr[x][0] + alpha * bot_ptr[x][0]));
                dst_ptr[x][1] = static_cast<std::uint8_t>(std::lround(inv * top_ptr[x][1] + alpha * bot_ptr[x][1]));
                dst_ptr[x][2] = static_cast<std::uint8_t>(std::lround(inv * top_ptr[x][2] + alpha * bot_ptr[x][2]));
            }
        }
    }
    const int c_left = std::max(0, guard.crosshair_col - hw);
    const int c_right = std::min(dst_bgr.cols - 1, guard.crosshair_col + hw);
    if (c_right > c_left + 1) {
        for (int y = 0; y < dst_bgr.rows; ++y) {
            auto* row_ptr = dst_bgr.ptr<cv::Vec3b>(y);
            const cv::Vec3b lv = row_ptr[c_left];
            const cv::Vec3b rv = row_ptr[c_right];
            for (int c = c_left + 1; c < c_right; ++c) {
                const float alpha = static_cast<float>(c - c_left) / static_cast<float>(c_right - c_left);
                const float inv = 1.0f - alpha;
                row_ptr[c][0] = static_cast<std::uint8_t>(std::lround(inv * lv[0] + alpha * rv[0]));
                row_ptr[c][1] = static_cast<std::uint8_t>(std::lround(inv * lv[1] + alpha * rv[1]));
                row_ptr[c][2] = static_cast<std::uint8_t>(std::lround(inv * lv[2] + alpha * rv[2]));
            }
        }
    }
}

inline ScopeCrosshairGuardResult evaluate_and_repair_scope_crosshair(
        const cv::Mat& src_bgr,
        cv::Mat& repaired_bgr_out,
        bool repair_if_scoped = true) noexcept {
    const auto guard = evaluate_scope_crosshair(src_bgr);
    if (repair_if_scoped && guard.state != ScopeCrosshairState::UNSCOPED) {
        repair_scope_crosshair_bgr(src_bgr, repaired_bgr_out, guard);
    }
    return guard;
}

inline ScopeCrosshairGuardResult suppress_scope_crosshair_gray(cv::Mat& gray) noexcept {
    const auto guard = evaluate_scope_crosshair(gray);
    if (guard.state == ScopeCrosshairState::UNSCOPED || gray.type() != CV_8UC1) {
        return guard;
    }
    const int hw = (guard.state == ScopeCrosshairState::SCOPED_SHARP) ? 3 : 5;
    const int r_top = std::max(0, guard.crosshair_row - hw);
    const int r_bot = std::min(gray.rows - 1, guard.crosshair_row + hw);
    if (r_bot > r_top + 1) {
        const std::uint8_t* top_ptr = gray.ptr<std::uint8_t>(r_top);
        const std::uint8_t* bot_ptr = gray.ptr<std::uint8_t>(r_bot);
        for (int r = r_top + 1; r < r_bot; ++r) {
            const float alpha = static_cast<float>(r - r_top) / static_cast<float>(r_bot - r_top);
            std::uint8_t* dst_ptr = gray.ptr<std::uint8_t>(r);
            for (int x = 0; x < gray.cols; ++x) {
                dst_ptr[x] = static_cast<std::uint8_t>(
                    std::lround((1.0f - alpha) * top_ptr[x] + alpha * bot_ptr[x]));
            }
        }
    }
    const int c_left = std::max(0, guard.crosshair_col - hw);
    const int c_right = std::min(gray.cols - 1, guard.crosshair_col + hw);
    if (c_right > c_left + 1) {
        for (int y = 0; y < gray.rows; ++y) {
            std::uint8_t* row_ptr = gray.ptr<std::uint8_t>(y);
            const float lv = static_cast<float>(row_ptr[c_left]);
            const float rv = static_cast<float>(row_ptr[c_right]);
            for (int c = c_left + 1; c < c_right; ++c) {
                const float alpha = static_cast<float>(c - c_left) / static_cast<float>(c_right - c_left);
                row_ptr[c] = static_cast<std::uint8_t>(std::lround((1.0f - alpha) * lv + alpha * rv));
            }
        }
    }
    return guard;
}

} // namespace detector::detail

#endif // XEN_DETECTOR_SCOPE_CROSSHAIR_GUARD_INTERNAL_H
