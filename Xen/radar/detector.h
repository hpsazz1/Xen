#ifndef RADAR_DETECTOR_H
#define RADAR_DETECTOR_H

#include "radar/radar.h"

#include <string>
#include <vector>

#include <opencv2/core.hpp>

namespace radar {
// 雷达面板内“纯白尖角 + 紧邻高饱和彩色实心圆”的唯一配对。
// 先走通用高饱和色块；失败时可排除绿色覆盖或按常见自身箭头黄/蓝色域补检。
// 不依赖阵营字段；0 对或 ≥2 对都返回 valid=false，不猜测。
struct DetectOptions {
    // 可选：与输入帧同尺寸的 CV_8U 静态底图灰度，用于在多玩家图标场景差分识别自身 90° FOV 视野光锥。
    const cv::Mat* background_gray = nullptr;
    // 可选：本局已锁定的自身图标核心 BGR 颜色（由 FOV 光锥多帧投票得出，不含固定色域硬编码）。
    bool has_self_color = false;
    double self_color_b = 0, self_color_g = 0, self_color_r = 0;
    // 开启后允许在 5v5 多玩家图标中通过已锁自身色或 FOV 视野光锥锁定唯一自身；关闭时保持单人严格唯一配对。
    bool allow_multi_candidate = false;
    // 可选：局部 ROI 追踪窗口提示（仅在稳定追踪上一帧时传入，内部裁剪后精确回映全图坐标）。
    // 若丢检、未精修、贴近裁剪边或未锁色多目标，自动无缝回退全图检测。
    bool has_roi_hint = false;
    double roi_center_x = 0, roi_center_y = 0;
    int roi_size = 128;
};

struct Detection {
    bool valid = false;
    std::string reason;
    // 正式位置：refined=true 时是朝向无关的亚像素玩家锚点 fit_anchor；
    // refined=false 时仅供诊断保留旧彩色质心 0° 参考，服务层不会作为位置输出。
    double circle_x = 0, circle_y = 0;
    // 未校正的彩色可见质心；保留给回归和现场诊断区分“标记渲染漂移”和“真实位置变化”。
    double raw_circle_x = 0, raw_circle_y = 0;
    bool anchor_corrected = false;
    double tip_x = 0, tip_y = 0;
    double yaw_screen_deg = 0;
    double pair_distance = 0;
    int circle_area = 0, white_area = 0;
    int circle_count = 0, white_count = 0, pair_count = 0;
    // 只读诊断：选中彩色圆中心的平均 BGR，用于区分自身雷达颜色/阵营配色
    // 对图标质心残差的影响；不参与检测判定。
    int marker_b = 0, marker_g = 0, marker_r = 0;
    // 多图标自身锁定诊断（只读，供 Service 投票锁色与换局纠偏）。
    int candidate_players = 0;
    double fov_cone_score = 0;
    double fov_cone_margin = 0;
    bool self_color_matched = false;
    bool fov_cone_confident = false;
    bool alt_cone_detected = false;
    int alt_cone_b = 0, alt_cone_g = 0, alt_cone_r = 0;
    std::vector<TeammateMarker> teammates;
    bool teammate_in_front_cone = false;
    // 亚像素中心/白尖估计诊断。refined=true 表示抗锯齿边缘圆拟合和固定图标
    // 几何偏移得到了一组可用估计，且已提升为正式 circle_x/y 位置。
    bool refined = false;
    double fit_circle_x = 0, fit_circle_y = 0; // 当前帧亚像素拟合圆中心
    double fit_radius = 0;
    double fit_residual = 0; // 圆边缘平均径向残差
    int fit_edges = 0; // 参与最终圆拟合的边缘点数
    double fit_anchor_x = 0, fit_anchor_y = 0; // 去掉图标几何偏移后的玩家锚点
    // 只读对照：按旧彩色质心朝向 0° 参考换算出的位置，不参与正式输出。
    double fit_reference_x = 0, fit_reference_y = 0;
    bool fit_tip_valid = false;
    double fit_tip_x = 0, fit_tip_y = 0; // 白尖两侧直线交点（亚像素）
    double fit_yaw_screen_deg = 0; // 由亚像素白尖得到的只读 yaw
};

// bgr 支持 CV_8UC3 / CV_8UC4；返回像素坐标均相对输入图像左上角。
Detection detect_self(const cv::Mat& bgr);
Detection detect_self(const cv::Mat& bgr, const DetectOptions& options);

namespace detail {
// 只用于密集出生冷启动的身份消歧，不生成实测坐标或朝向。
double spawn_cone_score(const cv::Mat& frame, const cv::Mat& background, cv::Point2d center);
}
}

#endif
