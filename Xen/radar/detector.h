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
    double tip_x = 0, tip_y = 0;
    double yaw_screen_deg = 0;
    double pair_distance = 0;
    int circle_area = 0, white_area = 0;
    int circle_count = 0, white_count = 0, pair_count = 0;
};

// bgr 支持 CV_8UC3 / CV_8UC4；返回像素坐标均相对输入图像左上角。
Detection detect_self(const cv::Mat& bgr);
}

#endif
