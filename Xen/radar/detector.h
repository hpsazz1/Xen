#ifndef RADAR_DETECTOR_H
#define RADAR_DETECTOR_H

#include <string>

#include <opencv2/core.hpp>

namespace radar {
// 雷达面板内“纯白尖角 + 紧邻高饱和彩色实心圆”的唯一配对。
// 先走通用高饱和色块；失败时可排除绿色覆盖或按常见自身箭头黄/蓝色域补检。
// 不依赖阵营字段；0 对或 ≥2 对都返回 valid=false，不猜测。
struct Detection {
    bool valid = false;
    std::string reason;
    double circle_x = 0, circle_y = 0;
    // 未校正的彩色可见质心；circle_x/y 会按朝向还原到标定使用的 0° 参考位置。
    // 两者保留给回归和现场诊断区分“标记渲染漂移”和“真实位置变化”。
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
};

// bgr 支持 CV_8UC3 / CV_8UC4；返回像素坐标均相对输入图像左上角。
Detection detect_self(const cv::Mat& bgr);
}

#endif
