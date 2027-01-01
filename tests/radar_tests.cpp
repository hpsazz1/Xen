#include "radar/anchors.h"
#include "radar/calibration.h"
#include "radar/detector.h"
#include "radar/detector_internal.h"
#include "radar/radar.h"
#include "radar/service.h"
#include "radar/yaw_assist.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
int failures = 0;
void expect(bool value,const std::string& message) {
    if (!value) { ++failures; std::cerr << "[失败] " << message << '\n'; }
}
double circular_difference(double a,double b) {
    double value = std::fmod(a - b,360.0);
    if (value > 180) value -= 360;
    if (value < -180) value += 360;
    return std::abs(value);
}
void write_json(const std::filesystem::path& path,const Json& document) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path,std::ios::binary | std::ios::trunc);
    output << document.dump(1);
}
cv::Mat radar_panel(const std::filesystem::path& path) {
    const auto frame = cv::imread(path.string());
    if (frame.size() != cv::Size(2560,1440)) return {};
    return frame(cv::Rect(10,10,479,479)).clone();
}
void detector_evidence(const std::filesystem::path& root) {
    const auto directory = root / "tests/fixtures/radar/obs_eval";
    struct Case { const char* file; double x, y, yaw; };
    const Case cases[] = {
        {"frame-2560x1440.jpg",181.9,435.3,0.6},
        {"mirage-t.jpg",417.5,170.7,2.0},
        {"mirage-ct.jpg",146.6,329.7,353.5}};
    int passed = 0;
    for (const auto& item : cases) {
        const auto panel = radar_panel(directory / item.file);
        expect(!panel.empty(),std::string("读取雷达证据帧失败：") + item.file);
        if (panel.empty()) continue;
        const auto detection = radar::detect_self(panel);
        expect(detection.valid,std::string("已有样本必须唯一配对：") + item.file + " " + detection.reason);
        expect(detection.pair_count == 1 && detection.circle_count >= 1,
            std::string("已有样本配对数量：") + item.file);
        if (!detection.valid) continue;
        expect(detection.refined &&
            std::abs(detection.circle_x - detection.fit_anchor_x) < 1e-9 &&
            std::abs(detection.circle_y - detection.fit_anchor_y) < 1e-9,
            std::string("正式位置必须等于亚像素玩家锚点：") + item.file);
        const int markerHigh = std::max({detection.marker_b,detection.marker_g,detection.marker_r});
        const int markerLow = std::min({detection.marker_b,detection.marker_g,detection.marker_r});
        expect(markerHigh >= 100 && markerHigh - markerLow >= 40,
            std::string("自身雷达颜色诊断必须非空且为高饱和色：") + item.file);
        const bool close = std::hypot(detection.circle_x - item.x,detection.circle_y - item.y) <= 2.0 &&
            circular_difference(detection.yaw_screen_deg,item.yaw) <= 5.0;
        expect(close,std::string("已有样本检测位置/yaw超差：") + item.file +
            " 实测=" + std::to_string(detection.circle_x) + "," + std::to_string(detection.circle_y) +
            " yaw=" + std::to_string(detection.yaw_screen_deg));
        if (close) ++passed;
    }
    expect(passed == 3,"三帧已有样本必须 3/3 通过，实际=" + std::to_string(passed));

    cv::Mat sky(479,479,CV_8UC3,cv::Scalar(140,190,235));
    const auto sky_detection = radar::detect_self(sky);
    expect(!sky_detection.valid && sky_detection.pair_count == 0,"纯色天空不得检测出自身箭头");

    cv::Mat two(479,479,CV_8UC3,cv::Scalar::all(30));
    cv::circle(two,{100,100},8,cv::Scalar(40,220,60),-1);
    cv::circle(two,{300,300},8,cv::Scalar(220,60,40),-1);
    cv::rectangle(two,{96,84,8,8},cv::Scalar::all(255),-1);
    cv::rectangle(two,{296,284,8,8},cv::Scalar::all(255),-1);
    const auto two_detection = radar::detect_self(two);
    expect(!two_detection.valid && two_detection.pair_count >= 2,"两对白尖+彩色圆必须返回不可用");

    cv::Mat green_box(479,479,CV_8UC3,cv::Scalar::all(30));
    cv::rectangle(green_box,{60,99,80,3},cv::Scalar(0,255,0),-1);
    cv::circle(green_box,{100,100},10,cv::Scalar(0,255,255),-1);
    cv::fillConvexPoly(green_box,std::vector<cv::Point>{{95,89},{105,89},{100,83}},
        cv::Scalar::all(255),cv::LINE_AA);
    const auto green_detection = radar::detect_self(green_box);
    expect(green_detection.valid,"雷达图绿框贴着黄色自身圆时仍应唯一锁定自身：" + green_detection.reason);
    expect(green_detection.refined,
        "绿框排除路径也必须走亚像素锚点拟合：" + green_detection.reason);
    expect(green_detection.valid &&
        std::hypot(green_detection.circle_x - 100.0,green_detection.circle_y - 100.0) <= 2.0,
        "排除绿框后自身圆中心不得偏移");

    cv::Mat colored_radar(479,479,CV_8UC3,cv::Scalar::all(30));
    cv::rectangle(colored_radar,{40,60,150,160},cv::Scalar(100,160,200),-1);
    cv::circle(colored_radar,{100,100},10,cv::Scalar(0,255,255),-1);
    cv::fillConvexPoly(colored_radar,std::vector<cv::Point>{{95,89},{105,89},{100,83}},
        cv::Scalar::all(255),cv::LINE_AA);
    const auto colored_detection = radar::detect_self(colored_radar);
    expect(colored_detection.valid,"彩色雷达底图与黄色自身圆相连时仍应唯一锁定自身：" + colored_detection.reason);
    expect(colored_detection.refined,
        "彩色底图窄色域补检路径也必须走亚像素锚点拟合：" + colored_detection.reason);
    expect(colored_detection.valid &&
        std::hypot(colored_detection.circle_x - 100.0,colored_detection.circle_y - 100.0) <= 2.0,
        "彩色底图补检后自身圆中心不得偏移");
}
void marker_rotation_unit() {
    constexpr double pi=3.14159265358979323846;
    // 复现真实图标几何：彩色圆中心相对玩家锚点有固定偏移，白尖三角围绕锚点旋转。
    // 正式输出以 fit_anchor 为准，必须还原到旋转不变的玩家锚点。
    constexpr double kCenterOffsetPerRadiusX=-0.060011392;
    constexpr double kCenterOffsetPerRadiusY=-0.051676181;
    constexpr double kRadius=10.0;
    const cv::Point2d baseA(-5.0,-12.5), baseB(5.0,-12.5), tip(0.0,-19.5);
    const cv::Point2d offset(kCenterOffsetPerRadiusX*kRadius,
        kCenterOffsetPerRadiusY*kRadius);
    constexpr int kScale=4;
    const cv::Point2d anchor(100.0,100.0);
    std::vector<cv::Point2d> reported, raw;
    for (int angle=0; angle<360; angle+=45) {
        const double radians=angle*pi/180.0;
        const double cosine=std::cos(radians), sine=std::sin(radians);
        const auto rotate=[&](const cv::Point2d& p) {
            return cv::Point2d(anchor.x+cosine*p.x-sine*p.y,
                anchor.y+sine*p.x+cosine*p.y);
        };
        // 4 倍超采样后缩回，保留彩色圆 0.1～1px 的亚像素位置和抗锯齿边缘。
        cv::Mat canvas(200*kScale,200*kScale,CV_8UC3,cv::Scalar(30,30,30));
        const auto circleCenter=rotate(offset);
        cv::circle(canvas,
            {static_cast<int>(std::lround(circleCenter.x*kScale)),
             static_cast<int>(std::lround(circleCenter.y*kScale))},
            static_cast<int>(kRadius*kScale),cv::Scalar(0,255,255),-1,cv::LINE_AA);
        const auto a=rotate(baseA), b=rotate(baseB), t=rotate(tip);
        const std::vector<cv::Point> triangle{
            {static_cast<int>(std::lround(a.x*kScale)),static_cast<int>(std::lround(a.y*kScale))},
            {static_cast<int>(std::lround(b.x*kScale)),static_cast<int>(std::lround(b.y*kScale))},
            {static_cast<int>(std::lround(t.x*kScale)),static_cast<int>(std::lround(t.y*kScale))}};
        cv::fillConvexPoly(canvas,triangle,cv::Scalar::all(255));
        cv::Mat radar;
        cv::resize(canvas,radar,cv::Size(200,200),0,0,cv::INTER_AREA);
        const auto detection=radar::detect_self(radar);
        expect(detection.valid,"旋转白尖标记必须可检测："+detection.reason);
        if (!detection.valid) continue;
        expect(detection.anchor_corrected,"真实形态标记必须应用朝向补偿");
        expect(detection.refined,"真实形态标记必须进入亚像素锚点拟合："+detection.reason);
        expect(std::hypot(detection.circle_x-100.0,detection.circle_y-100.0)<=1.5,
            "旋转白尖不得改变玩家中心：angle="+std::to_string(angle)+
            " 实测="+std::to_string(detection.circle_x)+","+std::to_string(detection.circle_y));
        reported.push_back({detection.circle_x,detection.circle_y});
        raw.push_back({detection.raw_circle_x,detection.raw_circle_y});
    }
    if (reported.size()<8) return;
    double reportedSpread=0.0, rawSpread=0.0;
    for (std::size_t i=0;i<reported.size();++i)
        for (std::size_t j=i+1;j<reported.size();++j) {
            reportedSpread=std::max(reportedSpread,cv::norm(reported[i]-reported[j]));
            rawSpread=std::max(rawSpread,cv::norm(raw[i]-raw[j]));
        }
    expect(reportedSpread<=0.35,"补偿后位置跨朝向必须稳定，实际最大差="+
        std::to_string(reportedSpread));
    expect(rawSpread>=0.5,"测试形态必须复现旋转漂移，实际未校正最大差="+
        std::to_string(rawSpread));
}
void marker_yaw_reference_unit(const std::filesystem::path& root) {
    const auto directory=root/"tests/fixtures/radar/yaw";
    struct Case { const char* file; double yaw; };
    const Case cases[] = {
        {"radar-t2.0.png",5.5},{"radar-t10.8.png",0.5},
        {"radar-t5.0.png",-118.1},{"radar-t6.0.png",-115.1},{"radar-t14.0.png",-115.3}};
    Json evidence=Json::array();
    std::vector<radar::Detection> detections;
    for (const auto& item : cases) {
        const auto frame=cv::imread((directory/item.file).string());
        if (frame.empty()) {
            std::cout << "[跳过] 未找到实景朝向证据帧，跳过 yaw 参考回归\n";
            return;
        }
        const auto detection=radar::detect_self(frame);
        expect(detection.valid,std::string("实景帧必须唯一锁定自身：")+item.file+
            " "+detection.reason);
        if (!detection.valid) continue;
        expect(detection.refined,"实景帧必须使用亚像素圆中心路径："+std::string(item.file));
        expect(std::abs(detection.circle_x-detection.fit_anchor_x)<1e-9 &&
            std::abs(detection.circle_y-detection.fit_anchor_y)<1e-9,
            "正式位置必须等于亚像素玩家锚点："+std::string(item.file));
        expect(detection.fit_edges >= 20,"实景帧亚像素圆边缘点数不足："+std::string(item.file));
        expect(detection.pair_count==1,"实景帧必须恰好一对白尖+彩色圆："+std::string(item.file));
        expect(detection.anchor_corrected,"实景帧必须应用朝向补偿："+std::string(item.file));
        expect(circular_difference(detection.yaw_screen_deg,item.yaw)<=5.0,
            "实景帧 yaw 超差："+std::string(item.file)+" 实测="+
            std::to_string(detection.yaw_screen_deg));
        detections.push_back(detection);
        evidence.push_back({{"file",item.file},{"yaw",detection.yaw_screen_deg},
            {"circle_x",detection.circle_x},{"circle_y",detection.circle_y},
            {"raw_circle_x",detection.raw_circle_x},{"raw_circle_y",detection.raw_circle_y},
            {"pair_distance",detection.pair_distance},{"circle_area",detection.circle_area},
            {"white_area",detection.white_area},{"circle_count",detection.circle_count},
            {"pair_count",detection.pair_count},{"anchor_corrected",detection.anchor_corrected},
            {"marker_b",detection.marker_b},{"marker_g",detection.marker_g},
            {"marker_r",detection.marker_r},{"refined",detection.refined},
            {"fit_circle_x",detection.fit_circle_x},{"fit_circle_y",detection.fit_circle_y},
            {"fit_radius",detection.fit_radius},{"fit_residual",detection.fit_residual},
            {"fit_edges",detection.fit_edges},
            {"fit_anchor_x",detection.fit_anchor_x},{"fit_anchor_y",detection.fit_anchor_y},
            {"fit_tip_valid",detection.fit_tip_valid},
            {"fit_tip_x",detection.fit_tip_x},{"fit_tip_y",detection.fit_tip_y},
            {"fit_yaw_screen",detection.fit_yaw_screen_deg}});
    }
    if (detections.size()!=5) return;
    double correctedSpread=0.0, rawSpread=0.0, fitAnchorSpread=0.0, fitReferenceSpread=0.0;
    double positiveX=0,positiveY=0,negativeX=0,negativeY=0;
    int positive=0,negative=0;
    for (std::size_t i=0;i<detections.size();++i) {
        for (std::size_t j=i+1;j<detections.size();++j) {
            correctedSpread=std::max(correctedSpread,
                std::hypot(detections[i].circle_x-detections[j].circle_x,
                    detections[i].circle_y-detections[j].circle_y));
            rawSpread=std::max(rawSpread,
                std::hypot(detections[i].raw_circle_x-detections[j].raw_circle_x,
                    detections[i].raw_circle_y-detections[j].raw_circle_y));
            fitAnchorSpread=std::max(fitAnchorSpread,
                std::hypot(detections[i].fit_anchor_x-detections[j].fit_anchor_x,
                    detections[i].fit_anchor_y-detections[j].fit_anchor_y));
            fitReferenceSpread=std::max(fitReferenceSpread,
                std::hypot(detections[i].fit_reference_x-detections[j].fit_reference_x,
                    detections[i].fit_reference_y-detections[j].fit_reference_y));
        }
        if (circular_difference(detections[i].yaw_screen_deg,-115.0)<=45.0) {
            negativeX+=detections[i].circle_x; negativeY+=detections[i].circle_y; ++negative;
        } else if (circular_difference(detections[i].yaw_screen_deg,3.0)<=45.0) {
            positiveX+=detections[i].circle_x; positiveY+=detections[i].circle_y; ++positive;
        }
    }
    expect(positive>0 && negative>0,"实景证据必须覆盖两个朝向簇");
    const double clusterDifference=positive>0 && negative>0
        ? std::hypot(positiveX/positive-negativeX/negative,
            positiveY/positive-negativeY/negative) : 1e9;
    expect(correctedSpread<=0.35,"同一站位多角度补偿后位置必须稳定，实际最大差="+
        std::to_string(correctedSpread));
    expect(clusterDifference<=0.15,"两个朝向簇的参考位置均值必须一致，实际差="+
        std::to_string(clusterDifference));
    expect(rawSpread>=0.6,"实景证据必须复现未补偿的旋转漂移，实际最大差="+
        std::to_string(rawSpread));
    expect(fitAnchorSpread<=0.20,"亚像素拟合锚点跨朝向必须稳定，实际最大差="+
        std::to_string(fitAnchorSpread));
    expect(fitReferenceSpread<=0.20,"亚像素参考位置跨朝向必须稳定，实际最大差="+
        std::to_string(fitReferenceSpread));
    write_json(std::filesystem::temp_directory_path()/"xen-radar-tests/yaw-frames.json",
        {{"corrected_spread_px",correctedSpread},{"raw_spread_px",rawSpread},
         {"cluster_center_difference_px",clusterDifference},
         {"fit_anchor_spread_px",fitAnchorSpread},
         {"fit_reference_spread_px",fitReferenceSpread},{"frames",evidence}});
}
void nuke_edge_regression(const std::filesystem::path& root) {
    const auto base=root/"tests/fixtures/radar/nuke";
    if (!std::filesystem::exists(base)) {
        std::cout << "[跳过] 未找到 Nuke 真实帧证据，跳过平台边界边缘回归\n";
        return;
    }
    const char* sets[][2]={{"T","vT1"},{"T","vCT1"},{"T","vT8"},
        {"CT","vT1"},{"CT","vCT1"},{"CT","vT8"}};
    int checked=0;
    for (const auto& item : sets) {
        const auto directory=base/item[0]/item[1];
        if (!std::filesystem::exists(directory)) continue;
        std::vector<radar::Detection> detections;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (!entry.is_regular_file() || entry.path().extension()!=".jpg") continue;
            const auto frame=cv::imread(entry.path().string());
            expect(!frame.empty(),"读取 Nuke 真实帧失败："+entry.path().string());
            if (frame.empty()) continue;
            const auto detection=radar::detect_self(frame);
            expect(detection.valid,"Nuke 真实帧必须锁定自身："+entry.path().string()+" "+
                detection.reason);
            if (!detection.valid) continue;
            expect(detection.refined,"Nuke 真实帧必须通过亚像素圆拟合门禁："+
                entry.path().string());
            expect(std::abs(detection.circle_x-detection.fit_anchor_x)<1e-9 &&
                std::abs(detection.circle_y-detection.fit_anchor_y)<1e-9,
                "Nuke 正式位置必须等于亚像素玩家锚点："+entry.path().string());
            detections.push_back(detection);
        }
        if (detections.size()<2) continue;
        double spreadX=0,spreadY=0;
        for (const auto& detection : detections) {
            for (const auto& other : detections) {
                spreadX=std::max(spreadX,std::abs(detection.fit_anchor_x-other.fit_anchor_x));
                spreadY=std::max(spreadY,std::abs(detection.fit_anchor_y-other.fit_anchor_y));
            }
        }
        expect(spreadX<=0.35 && spreadY<=0.35,
            "Nuke 平台边界多朝向锚点散布必须受控："+std::string(item[0])+"/"+item[1]+
            " spread="+std::to_string(spreadX)+","+std::to_string(spreadY));
        ++checked;
    }
    if (checked>0) std::cout << "Nuke 边缘回归集合数=" << checked << "\n";
}
void color_fallback_unit() {
    // 通用回退必须覆盖紫/绿/橙等任意高饱和标记色：底图本身高饱和并与圆盘相连时，
    // 高饱和通用掩码会合并失效，此时依赖白尖三角形几何预测圆盘中心并自适应取色。
    struct ColorCase { const char* name; cv::Scalar marker; int dominant; };
    const ColorCase cases[] = {
        {"紫",cv::Scalar(220,60,160),0},
        {"绿",cv::Scalar(80,200,40),1},
        {"橙",cv::Scalar(20,140,255),2},
    };
    for (const auto& item : cases) {
        for (int saturated_background = 0; saturated_background <= 1; ++saturated_background) {
            cv::Mat panel(479,479,CV_8UC3,cv::Scalar::all(30));
            if (saturated_background == 1) {
                // 与圆盘同属高饱和的大面积底图，通用掩码会把二者合并成超大色块。
                cv::rectangle(panel,{30,50,180,180},cv::Scalar(200,160,100),-1);
            }
            cv::circle(panel,{100,100},10,item.marker,-1,cv::LINE_AA);
            const std::vector<cv::Point> triangle{{95,89},{105,89},{100,83}};
            cv::fillConvexPoly(panel,triangle,cv::Scalar::all(255),cv::LINE_AA);
            const auto detection = radar::detect_self(panel);
            const std::string label = std::string(item.name) +
                (saturated_background ? "色底回退" : "灰底通用");
            expect(detection.valid,std::string("颜色通用检测必须有效：") + label + " " +
                detection.reason);
            if (!detection.valid) continue;
            expect(detection.refined,std::string("颜色通用检测必须通过亚像素拟合：") + label);
            expect(detection.circle_count >= 1 && detection.pair_count == 1,
                std::string("颜色通用检测唯一配对：") + label);
            expect(std::hypot(detection.circle_x - 100.0,detection.circle_y - 100.0) <= 2.0,
                std::string("颜色通用检测中心偏移：") + label + " 实测=" +
                std::to_string(detection.circle_x) + "," + std::to_string(detection.circle_y));
            const int marker[3] = {detection.marker_b,detection.marker_g,detection.marker_r};
            const int highest = std::max({marker[0],marker[1],marker[2]});
            const int lowest = std::min({marker[0],marker[1],marker[2]});
            expect(highest - lowest >= 40,
                std::string("颜色通用检测 marker 必须高饱和：") + label);
            expect(marker[item.dominant] >= highest - 20,
                std::string("颜色通用检测 marker 主通道不符：") + label);
            if (saturated_background == 1) {
                // 回退路径不应依赖黄/蓝固定色域：绿、紫、橙都必须能识别。
                expect(std::hypot(detection.fit_circle_x - 100.0,
                    detection.fit_circle_y - 100.0) <= 2.0,
                    std::string("色底回退拟合圆心不得偏移：") + label);
            }
        }
    }
}
void color_recolor_regression(const std::filesystem::path& root) {
    const auto directory = root / "tests/fixtures/radar/color";
    if (!std::filesystem::exists(directory)) {
        std::cout << "[跳过] 未找到离线颜色替换真实帧证据，跳过颜色鲁棒性回归\n";
        return;
    }
    struct Target { const char* file; const char* name; int dominant; };
    const Target targets[] = {
        {"purple.png","紫",0},{"green.png","绿",1},{"orange.png","橙",2}};
    Json evidence = Json::array();
    int checked = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_directory()) continue;
        const auto original_path = entry.path() / "original.jpg";
        const auto original = cv::imread(original_path.string());
        expect(!original.empty(),"读取颜色回归原始帧失败：" + original_path.string());
        if (original.empty()) continue;
        const auto baseline = radar::detect_self(original);
        expect(baseline.valid && baseline.refined,
            "颜色回归原始帧必须有效且 refined：" + entry.path().filename().string() + " " +
            baseline.reason);
        if (!baseline.valid || !baseline.refined) continue;
        Json item{{"case",entry.path().filename().string()},
            {"original",{{"anchor_x",baseline.fit_anchor_x},{"anchor_y",baseline.fit_anchor_y},
                {"marker_b",baseline.marker_b},{"marker_g",baseline.marker_g},
                {"marker_r",baseline.marker_r}}}};
        for (const auto& target : targets) {
            const auto path = entry.path() / target.file;
            if (!std::filesystem::exists(path)) continue;
            const auto frame = cv::imread(path.string());
            expect(!frame.empty(),"读取颜色回归替换帧失败：" + path.string());
            if (frame.empty()) continue;
            const auto detection = radar::detect_self(frame);
            const std::string label = entry.path().filename().string() + "/" + target.name;
            expect(detection.valid,std::string("离线颜色替换帧必须有效：") + label + " " +
                detection.reason);
            if (!detection.valid) continue;
            expect(detection.refined,std::string("离线颜色替换帧必须通过亚像素拟合：") + label);
            expect(std::abs(detection.circle_x - detection.fit_anchor_x) < 1e-9 &&
                std::abs(detection.circle_y - detection.fit_anchor_y) < 1e-9,
                std::string("离线颜色替换帧正式位置必须等于 fit_anchor：") + label);
            const int marker[3] = {detection.marker_b,detection.marker_g,detection.marker_r};
            const int highest = std::max({marker[0],marker[1],marker[2]});
            const int lowest = std::min({marker[0],marker[1],marker[2]});
            expect(highest - lowest >= 40,
                std::string("离线颜色替换 marker 必须高饱和：") + label);
            expect(marker[target.dominant] >= highest - 20,
                std::string("离线颜色替换 marker 主通道不符：") + label);
            const double difference = std::hypot(detection.fit_anchor_x - baseline.fit_anchor_x,
                detection.fit_anchor_y - baseline.fit_anchor_y);
            expect(difference <= 0.75,
                std::string("离线颜色替换不得显著改变锚点：") + label + " diff=" +
                std::to_string(difference));
            item["targets"].push_back({{"name",target.name},
                {"anchor_x",detection.fit_anchor_x},{"anchor_y",detection.fit_anchor_y},
                {"anchor_diff_px",difference},
                {"marker_b",detection.marker_b},{"marker_g",detection.marker_g},
                {"marker_r",detection.marker_r}});
        }
        evidence.push_back(item);
        ++checked;
    }
    expect(checked > 0,"离线颜色替换真实帧证据集不得为空");
    if (checked > 0) {
        write_json(std::filesystem::temp_directory_path() / "xen-radar-tests/recolor-regression.json",
            evidence);
        std::cout << "离线颜色替换真实帧回归用例数=" << checked << "\n";
    }
}
void calibration_unit() {
    const radar::CalibrationPoint t{417.5,170.7,1216.0,-115.0};
    const radar::CalibrationPoint ct{146.6,329.7,-1656.0,-1800.0};
    const auto calibration = radar::solve_two_point(t,ct);
    expect(calibration.valid,"Mirage T/CT 两点应解出轴对齐线性标定：" + calibration.error);
    expect(calibration.a * calibration.c < 0,"标定必须满足 a*c<0");
    const double mismatch = std::abs(std::abs(calibration.a) - std::abs(calibration.c)) /
        ((std::abs(calibration.a) + std::abs(calibration.c)) * 0.5);
    expect(mismatch < 0.02,"标定两轴比例差必须小于2%，实际=" + std::to_string(mismatch));
    expect(std::abs(radar::radar_to_world_x(calibration,radar::world_to_radar_x(calibration,832.0)) - 832.0) < 1e-6,
        "世界→雷达→世界应可逆");

    const radar::CalibrationPoint generated{radar::world_to_radar_x(calibration,1000.0),
        radar::world_to_radar_y(calibration,-500.0),1000.0,-500.0};
    expect(radar::residual_pixels(calibration,generated) < 1e-6,"第三点在同一直线上残差应为0");
    auto perturbed = generated;
    perturbed.rx += 2.5;
    expect(!radar::validate_third_point(calibration,perturbed),"第三点残差2.5px必须拒绝");

    const auto degenerate = radar::solve_two_point({100,100,0,0},{120,300,100,300});
    expect(!degenerate.valid,"x轴间距不足200单位必须拒绝");
    const auto rotated = radar::solve_two_point({100,100,0,0},{300,300,1000,1000});
    expect(!rotated.valid,"a*c>0（旋转/剪切）必须拒绝");
    const auto scaled = radar::solve_two_point({100,100,0,0},{300,180,1000,1000});
    expect(!scaled.valid,"两轴比例差超过2%必须拒绝");
}
radar::Library synthetic_library() {
    radar::Library library;
    radar::SpawnPoint one; one.slot = 1; one.x = 1216; one.y = -115; one.z = -164; one.samples = 3;
    radar::SpawnPoint two; two.slot = 2; two.x = 1516; two.y = -415; two.z = -164; two.samples = 2;
    radar::SpawnPoint three; three.slot = 3; three.x = 1800; three.y = -700; three.z = -164; three.samples = 2;
    radar::SpawnPoint four; four.slot = 4; four.x = 1216; four.y = -15; four.z = -164; four.samples = 2;
    library.spawns["de_mirage"]["T"] = {{1,one},{2,two},{3,three},{4,four}};
    library.spawns["de_mirage"]["CT"] = {};
    const auto add = [&](const char* id,int slot,double x,double y,double z,int priority,bool valid) {
        radar::Anchor anchor;
        anchor.id = id; anchor.source = "by-map"; anchor.map = "de_mirage"; anchor.team = "T";
        anchor.x = x; anchor.y = y; anchor.z = z; anchor.spawn_slot = slot;
        anchor.utility_type = "smoke"; anchor.spawn_priority = priority; anchor.valid = valid;
        anchor.destination_name = id;
        library.anchors.push_back(anchor);
    };
    add("T1 快烟",1,1246,-115,-164,1,true);
    add("T2 快烟",2,1530,-420,-164,1,true);
    add("远处烟",0,1400,200,-164,0,true);
    add("上层烟",0,1230,-120,100,0,true);
    add("无锚点",0,0,0,0,0,false);
    return library;
}
void anchors_unit() {
    const auto library = synthetic_library();
    const auto inside = radar::match_spawn(library,"de_mirage","T",1220,-120);
    expect(inside.valid && inside.slot == 1 && inside.confidence == "low","出生点T1匹配及低置信标记");
    const auto ambiguous = radar::match_spawn(library,"de_mirage","T",1216,-65);
    expect(!ambiguous.valid,"相邻出生点间距不足必须返回不确定");
    const auto outside = radar::match_spawn(library,"de_mirage","T",500,500);
    expect(!outside.valid,"超出出生点半径必须返回不可用");
    const auto wrong_team = radar::match_spawn(library,"de_mirage","CT",1216,-115);
    expect(!wrong_team.valid,"没有该阵营出生点表必须返回不可用");

    const auto nearby = radar::find_nearby(library,"de_mirage","T",1216,-115,-164,1,150,5);
    expect(!nearby.empty() && nearby.front().id == "上层烟" && !nearby.front().same_slot,
        "by-map 的号位不是游戏号位，不得参与同号位置顶");
    expect(std::any_of(nearby.begin(),nearby.end(),[](const auto& item) {
        return item.id == "上层烟" && item.different_layer; }),"z差超过200必须标记不同层");
    expect(std::none_of(nearby.begin(),nearby.end(),[](const auto& item) {
        return item.id == "无锚点" || item.id == "远处烟"; }),"无效或超出半径的锚点不得进入附近推荐");
    const auto limited = radar::find_nearby(library,"de_mirage","T",1216,-115,-164,1,10000,2);
    expect(limited.size() == 2,"附近推荐必须遵守数量上限");
    auto plan_library = library;
    radar::Anchor plan_anchor;
    plan_anchor.id = "plan:T1"; plan_anchor.source = "plan"; plan_anchor.plan_id = "t1.json";
    plan_anchor.map = "de_mirage"; plan_anchor.team = "T"; plan_anchor.x = 1216; plan_anchor.y = -115;
    plan_anchor.z = -164; plan_anchor.spawn_slot = 1; plan_anchor.destination_name = "T1 现役方案";
    plan_anchor.valid = true; plan_anchor.verified = true;
    plan_library.anchors.push_back(plan_anchor);
    const auto prioritized = radar::find_nearby(plan_library,"de_mirage","T",1216,-115,-164,1,150,5);
    expect(!prioritized.empty() && prioritized.front().id == "plan:T1" &&
        prioritized.front().same_slot && prioritized.front().verified &&
        prioritized.front().source == "plan",
        "现役方案必须优先于by-map并标记已验证");
    expect(radar::normalize_map_name("mirage") == "de_mirage" &&
        radar::normalize_map_name("de_dust2") == "de_dust2" &&
        radar::normalize_map_name("train") == "de_train" &&
        radar::normalize_map_name("vertigo") == "de_vertigo" &&
        radar::normalize_map_name("de_ancient_night") == "de_ancient" &&
        radar::normalize_map_name("ancient_night") == "de_ancient" &&
        radar::normalize_map_name("workshop/3070244462/de_ancient_night") == "de_ancient" &&
        radar::normalize_map_name("DE_ANCIENT_NIGHT") == "de_ancient" &&
        radar::normalize_team("t") == "T" && radar::normalize_team("CT") == "CT",
        "地图/阵营归一化");
    {
        radar::Library ancient_lib;
        radar::Anchor a;
        a.id = "ancient-mid-smoke"; a.source = "plan"; a.plan_id = "ancient-mid.json";
        a.map = "de_ancient"; a.team = "T"; a.x = -380.0; a.y = -420.0; a.z = 0.0;
        a.destination_name = "中路烟"; a.valid = true; a.verified = true;
        ancient_lib.anchors.push_back(a);
        const auto night_hits = radar::find_nearby(ancient_lib, "de_ancient_night", "T", -380.0, -420.0, 0.0, 0, 150, 5);
        expect(night_hits.size() == 1 && night_hits.front().id == "ancient-mid-smoke",
            "de_ancient_night 查询附近道具必须命中 de_ancient 锚点");
    }
}
std::unique_ptr<radar::Service> make_service(const std::filesystem::path& root) {
    const auto cache = std::filesystem::temp_directory_path() / "xen-radar-tests/cache";
    std::filesystem::remove_all(cache);
    const auto library = synthetic_library();
    Json anchors = Json::array(), spawns = Json::object();
    for (const auto& anchor : library.anchors)
        anchors.push_back({{"id",anchor.id},{"source",anchor.source},{"map",anchor.map},
            {"team",anchor.team},{"x",anchor.x},{"y",anchor.y},{"z",anchor.z},
            {"spawn_slot",anchor.spawn_slot},{"utility_type",anchor.utility_type},
            {"spawn_priority",anchor.spawn_priority == -1 ? Json(nullptr) : Json(anchor.spawn_priority == 1)},
            {"verification","source_read_not_game_tested"},{"valid",anchor.valid}});
    for (const auto& [map,teams] : library.spawns)
        for (const auto& [team,slots] : teams)
            for (const auto& [slot,point] : slots)
                spawns["maps"][map][team][std::to_string(slot)] =
                    {{"x",point.x},{"y",point.y},{"z",point.z},{"samples",point.samples},
                     {"verified",point.verified},{"confidence",point.confidence}};
    write_json(cache / "anchors.json",{{"schema_version",1},{"anchors",anchors}});
    write_json(cache / "spawns.json",{{"schema_version",1},{"maps",spawns["maps"]}});
    radar::Config config;
    config.enabled = true;
    config.cache_root = cache.string();
    auto service = std::make_unique<radar::Service>(config);
    std::string error;
    const auto loaded = service->load(error);
    expect(loaded,"雷达服务加载合成索引失败：" + error);
    return service;
}
std::vector<std::uint8_t> mirage_frame(const std::filesystem::path& root) {
    const auto panel = radar_panel(root / "tests/fixtures/radar/obs_eval/mirage-t.jpg");
    std::vector<std::uint8_t> bytes;
    if (!panel.empty()) cv::imencode(".jpg",panel,bytes,{cv::IMWRITE_JPEG_QUALITY,90});
    return bytes;
}
void service_unit(const std::filesystem::path& root) {
    auto service = make_service(root);
    radar::Calibration calibration;
    std::string error;
    const bool calibrated = service->calibrate("de_mirage","T",1,417.997464755,170.936959868,
        2,447.997464755,200.936959868,
        std::make_optional(std::make_pair(3,std::make_pair(476.2,229.5))),calibration,error);
    expect(calibrated,"服务两点标定（含第三点）应通过：" + error);
    expect(calibration.valid && calibration.a * calibration.c < 0,"服务标定结果必须轴对齐");
    radar::Calibration rejected;
    const bool bad_third = service->calibrate("de_mirage","T",1,417.997464755,170.936959868,
        2,447.997464755,200.936959868,
        std::make_optional(std::make_pair(3,std::make_pair(476.2,233.5))),rejected,error);
    expect(!bad_third && error.find("残差") != std::string::npos,"第三点残差过大必须拒绝");

    const auto frame = mirage_frame(root);
    expect(!frame.empty(),"读取Mirage雷达帧失败");
    radar::FrameMetadata metadata;
    metadata.map = "de_mirage"; metadata.team = "T";
    const auto reply = service->submit_frame(frame,metadata,Clock::now());
    expect(reply.valid,"真实Mirage帧应解出有效位置：" + reply.reason);
    const auto position = service->latest(Clock::now());
    expect(reply.spawn_slot == 1 && reply.confidence == "low",
        "合成Mirage帧应匹配T1低置信出生点：slot="+std::to_string(reply.spawn_slot)+
        " confidence="+reply.confidence+" reason="+reply.reason+
        " world="+std::to_string(position?position->world_x:0)+","+
        std::to_string(position?position->world_y:0));
    expect(position && position->valid && std::abs(position->world_x - 1216) <= 5 &&
        std::abs(position->world_y + 115) <= 5,"合成帧世界坐标应接近T1");
    expect(position && std::abs(circular_difference(position->yaw_game_deg,88.0)) < 2,
        "屏幕yaw≈2°应换算为game_yaw≈88°");
    expect(position && !position->nearby.empty() && position->nearby.front().source == "by-map" &&
        !position->nearby.front().same_slot,
        "位置结果应带附近参考道具并标明by-map来源（不冒充游戏号位）");
    std::string verify_error;
    expect(service->set_spawn_verified("de_mirage","T",1,true,verify_error),
        "确认出生点必须写回spawns.json：" + verify_error);
    expect(service->set_spawn_verified("de_mirage","T",1,false,verify_error) &&
           service->set_spawn_verified("de_mirage","T",1,true,verify_error),
        "set_spawn_verified 覆盖已存在 spawns.json 必须原子成功：" + verify_error);
    radar::SpawnPoint confirmed_point;
    expect(service->spawn_point("de_mirage","T",1,confirmed_point) &&
        confirmed_point.verified && confirmed_point.confidence == "high",
        "确认后内存出生点必须为verified/high：verified="+std::to_string(confirmed_point.verified)+
        " confidence="+confirmed_point.confidence);
    {
        std::ifstream input(std::filesystem::temp_directory_path() / "xen-radar-tests/cache/spawns.json");
        Json document; input >> document;
        const auto& entry = document["maps"]["de_mirage"]["T"]["1"];
        expect(entry.value("verified",false) && entry.value("confidence",std::string{}) == "high",
            "确认后spawns.json必须为verified=true/high");
    }
    const auto confirmed = service->submit_frame(frame,metadata,Clock::now());
    expect(confirmed.valid && confirmed.confidence == "high",
        "确认后再次检测必须返回高置信：valid="+std::to_string(confirmed.valid)+
        " confidence="+confirmed.confidence+" slot="+std::to_string(confirmed.spawn_slot)+
        " memory="+confirmed_point.confidence+
        " reason="+confirmed.reason);
    const auto last_frame = service->last_frame();
    expect(last_frame.size() > 2 && last_frame[0] == 0xFF && last_frame[1] == 0xD8,
        "最近帧必须保留原始JPEG供验证面板显示");
    const auto position_json = Json::parse(service->position_json(Clock::now()));
    expect(position_json.value("valid",false) && position_json.contains("nearby") &&
        position_json.contains("age_ms") && position_json.value("spawn_slot",0) == 1,
        "position.json 字段完整");
    expect(position_json.value("refined",false) &&
        position_json.contains("fit_circle_x") && position_json.contains("fit_radius") &&
        position_json.contains("fit_tip_x"),
        "position.json 必须暴露亚像素中心/白尖只读诊断");
    std::string export_frame, export_metadata, export_error;
    const bool exported = service->export_frame_snapshot(export_frame,export_metadata,export_error);
    expect(exported,"雷达帧只读导出失败：" + export_error);
    if (exported) {
        expect(std::filesystem::exists(export_frame) && std::filesystem::exists(export_metadata),
            "雷达帧只读导出必须写出帧和元数据文件");
        std::ifstream frame_input(export_frame,std::ios::binary);
        std::vector<std::uint8_t> exported_frame(
            (std::istreambuf_iterator<char>(frame_input)),std::istreambuf_iterator<char>());
        expect(exported_frame == frame,"雷达帧导出必须保持上传的原始JPEG字节");
        std::ifstream metadata_input(export_metadata,std::ios::binary);
        Json metadata;
        metadata_input >> metadata;
        expect(metadata.value("schema_version",0) == 1 && metadata.contains("position") &&
            metadata["position"].value("map",std::string{}) == "de_mirage" &&
            metadata["position"].value("team",std::string{}) == "T" &&
            metadata["position"].value("refined",false) &&
            metadata["position"].contains("fit_circle_x") &&
            metadata["position"].contains("fit_anchor_y") &&
            metadata.contains("round_phase") &&
            metadata.value("round_phase",std::string{}) == "unknown",
            "雷达帧元数据必须保存当前检测/位置快照");
        const auto after_export = service->latest(Clock::now());
        expect(after_export && after_export->valid &&
            std::abs(after_export->radar_x - position_json.value("radar_x",0.0)) < 1e-9,
            "只读帧导出不得改变最新检测位置");
    }
    {
        // 有效配对但圆边缘门禁不通过（方形色块）：不得退回旧彩色质心标定参考。
        cv::Mat square(479,479,CV_8UC3,cv::Scalar(30,30,30));
        cv::rectangle(square,{91,91,18,18},cv::Scalar(0,255,255),-1);
        cv::rectangle(square,{96,82,8,8},cv::Scalar::all(255),-1);
        std::vector<std::uint8_t> square_bytes;
        cv::imencode(".jpg",square,square_bytes,{cv::IMWRITE_JPEG_QUALITY,95});
        const auto rejected_frame = service->submit_frame(square_bytes,metadata,Clock::now());
        expect(!rejected_frame.valid &&
            rejected_frame.reason.find("亚像素") != std::string::npos,
            "锚点拟合门禁失败的帧必须拒绝输出位置：" + rejected_frame.reason);
        const auto rejected_position = service->latest(Clock::now());
        expect(rejected_position && rejected_position->detected &&
            !rejected_position->refined && !rejected_position->valid &&
            rejected_position->reason.find("亚像素") != std::string::npos,
            "拒绝位置时仍须保留检测与只读诊断原因");
    }

    const auto context = Json::parse(service->context_json(Clock::now()));
    expect(context.value("round_phase",std::string{}) == "unknown" &&
        context.contains("radar_request"),"context.json 必须包含 round_phase/radar_request");

    // coarse 请求/响应：只有带同一 request_id 的帧才能唤醒等待，菜单帧(id=0)不得冒充。
    std::thread responder([&] {
        radar::FrameMetadata reply_metadata;
        reply_metadata.map = "de_mirage"; reply_metadata.team = "T";
        for (int attempt = 0; attempt < 250; ++attempt) {
            const auto request = service->active_request(Clock::now());
            if (request && request->reason == "coarse") {
                reply_metadata.request_id = request->id;
                service->submit_frame(frame,reply_metadata,Clock::now());
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    const auto coarse_started = Clock::now();
    const auto coarse_yaw = service->request_yaw(500ms);
    responder.join();
    const auto coarse_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - coarse_started).count();
    expect(coarse_yaw.has_value() && coarse_elapsed < 500,
        "coarse请求必须由同request_id帧唤醒并返回yaw");

    const auto start = Clock::now();
    service->update_game("de_mirage","T",radar::RoundPhase::FREEZETIME,start);
    expect(!service->active_request(start + 400ms),"freezetime +0.4s 不应生成雷达请求");
    const auto spawn_request = service->active_request(start + 500ms);
    expect(spawn_request && spawn_request->reason == "spawn","freezetime +0.5s 必须生成spawn请求");
    expect(!service->active_request(start + 4000ms),"超过3秒未抓帧的请求必须作废");
    const auto late_context = Json::parse(service->context_json(start + 4100ms));
    expect(late_context.value("round_phase",std::string{}) == "freezetime" &&
        late_context["radar_request"].is_null(),"过期请求不应继续出现在context");

    service->update_game("de_mirage","T",radar::RoundPhase::LIVE,start + 5s);
    const auto live = Json::parse(service->context_json(start + 5s));
    expect(live.value("round_phase",std::string{}) == "live","RoundPhase 必须独立于GamePhase输出");
}
void yaw_assist_unit() {
    radar::YawAssistConfig config;
    config.counts_per_degree = 12.0;
    config.maximum_counts_per_step = 14.0;
    config.maximum_steps = 3;
    double screen_yaw = 3.0;
    double simulated_ms = 0;
    int moves = 0;
    double target_game_yaw = 90.0; // target screen = 0°
    radar::YawAssistCallbacks callbacks;
    callbacks.measure = [&]() -> std::optional<radar::YawReading> {
        radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
    callbacks.permitted = [] { return true; };
    callbacks.move = [&](int counts) {
        // 鼠标右移（正 counts）在屏幕上是顺时针，屏幕 yaw 增大。
        ++moves; screen_yaw += counts / config.counts_per_degree; simulated_ms += 45; return true; };
    callbacks.wait_after_move = [&] {};
    const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
    expect(result.attempted && result.available && result.aligned,"雷达粗转必须收敛到±1°");
    expect(result.final_delta_deg <= 1.0,"粗转最终误差必须≤1°");
    expect(result.steps >= 2 && result.steps <= 3 && moves == result.steps,"粗转应2～3步完成");
    expect(result.total_counts <= 14 * 3,"每步不得超出现有向量上限");
    expect(simulated_ms < 500,"模拟总耗时必须小于500ms");

    int calls = 0;
    radar::YawAssistCallbacks canceled;
    canceled.measure = callbacks.measure;
    canceled.permitted = [&] { return ++calls <= 1; };
    canceled.move = callbacks.move;
    canceled.wait_after_move = callbacks.wait_after_move;
    screen_yaw = 3.0; moves = 0;
    const auto canceled_result = radar::assist_yaw(target_game_yaw,config,canceled);
    expect(canceled_result.canceled && !canceled_result.aligned && moves == 1,
        "许可撤回必须立即停止且不再输出");

    radar::YawAssistCallbacks unavailable;
    unavailable.measure = []() -> std::optional<radar::YawReading> { return std::nullopt; };
    unavailable.permitted = [] { return true; };
    unavailable.move = [](int) { return true; };
    const auto unavailable_result = radar::assist_yaw(target_game_yaw,config,unavailable);
    expect(unavailable_result.attempted && !unavailable_result.available && !unavailable_result.aligned,
        "没有雷达/标定必须跳过粗转并明确不可用");

    screen_yaw = 120.0; moves = 0;
    const auto limited = radar::assist_yaw(target_game_yaw,config,callbacks);
    expect(!limited.aligned && limited.steps == 3 && limited.reason.find("步数上限") != std::string::npos,
        "超出步数上限时必须停止并交由ECC，不无限输出");
}
void yaw_assist_damping_unit() {
    radar::YawAssistConfig config;
    config.counts_per_degree = 12.0;
    config.maximum_counts_per_step = 200.0;
    config.maximum_steps = 24;
    config.tolerance_deg = 1.0;
    const double target_game_yaw = 90.0; // 屏幕目标 0°

    // 过冲：实际灵敏度是配置的 2 倍，首步越过目标；减半步长后回到 ±1° 容差。
    {
        double screen_yaw = 6.0;
        const double actual_counts_per_degree = 6.0;
        int moves = 0;
        int first_counts = 0;
        std::vector<radar::YawAssistStep> steps;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int counts) {
            if (!moves) first_counts = counts;
            ++moves; screen_yaw += counts / actual_counts_per_degree; return true; };
        callbacks.on_step = [&](const radar::YawAssistStep& step) { steps.push_back(step); };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(result.aligned && result.steps >= 2 && result.steps < config.maximum_steps,
            "粗转过冲后必须提前收敛，不得耗尽24步");
        expect(result.sign_flips >= 1 && std::abs(result.final_delta_deg) <= 1.0,
            "粗转过冲必须记录符号翻转并最终回到±1°容差");
        expect(!steps.empty() && steps.front().sign_flip &&
            steps.front().delta_before_deg * steps.front().delta_after_deg < 0,
            "逐步遥测必须记录 delta_before/delta_after 与符号翻转");
        expect(first_counts == -72,"过冲用例首步应按配置增益输出-72 counts");
        expect(moves == result.steps,"粗转移动次数必须与结果步数一致");
    }

    // 连续符号翻转：实际灵敏度是配置的 3 倍，减半步长后仍连续过冲；必须立即停止。
    {
        double screen_yaw = 10.0;
        const double actual_counts_per_degree = 4.0;
        int moves = 0;
        std::vector<radar::YawAssistStep> steps;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int counts) {
            ++moves; screen_yaw += counts / actual_counts_per_degree; return true; };
        callbacks.on_step = [&](const radar::YawAssistStep& step) { steps.push_back(step); };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(!result.aligned && result.steps == 2 && result.steps < config.maximum_steps,
            "连续符号翻转必须在2步内停止，不得耗尽24步");
        expect(result.sign_flips >= 2 && result.reason.find("符号翻转") != std::string::npos,
            "连续符号翻转必须给出明确停止原因");
        expect(steps.size() == 2 && steps.back().stopped && steps.back().sign_flip &&
            !steps.back().stop_reason.empty(),
            "停止步骤的逐步遥测必须带 stopped/stop_reason");
        expect(moves == result.steps,"连续翻转用例移动次数必须与结果步数一致");
    }

    // 小偏差降增益：接近目标时按半增益输出，避免在测量量化附近来回跨目标。
    {
        double screen_yaw = 2.0;
        const double actual_counts_per_degree = 12.0;
        int first_counts = 0;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int counts) {
            if (!first_counts) first_counts = counts;
            screen_yaw += counts / actual_counts_per_degree; return true; };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(result.aligned && std::abs(result.final_delta_deg) <= 1.0,
            "小偏差半增益必须仍能回到±1°容差");
        expect(first_counts == -12,
            "2°偏差在小偏差区必须按半增益输出-12 counts，实际=" + std::to_string(first_counts));
    }

    // 无进展：雷达读数不变化时在有限步内停止，不把24步预算全部用完。
    {
        double screen_yaw = 5.0;
        int moves = 0;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int) { ++moves; return true; };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(!result.aligned && result.steps == config.maximum_no_progress_steps &&
            result.steps < config.maximum_steps &&
            result.reason.find("无进展") != std::string::npos,
            "误差连续无进展必须提前停止并说明原因");
        expect(moves == result.steps,"无进展停止前不得产生额外输出");
    }
}
void yaw_assist_handoff_unit() {
    radar::YawAssistConfig config;
    config.counts_per_degree = 12.0;
    config.maximum_counts_per_step = 200.0;
    config.maximum_steps = 24;
    config.tolerance_deg = 1.0;
    config.handoff_deadband_deg = 2.5;
    const double target_game_yaw = 90.0; // 屏幕目标 0°

    // 初始测量已在死区内：不输出鼠标，直接交给ECC。
    {
        double screen_yaw = 2.0;
        int moves = 0;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int) { ++moves; return true; };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(result.available && !result.aligned && result.steps == 0 && moves == 0,
            "测量死区内不得继续输出鼠标微调");
        expect(result.reason.find("死区") != std::string::npos &&
            result.reason.find("ECC") != std::string::npos,
            "测量死区停止原因必须明确交给ECC");
    }

    // 移动后落入死区：保留一步遥测并停止，不再继续往返修正。
    {
        double screen_yaw = 4.0;
        const double actual_counts_per_degree = 8.0;
        int moves = 0;
        std::vector<radar::YawAssistStep> steps;
        radar::YawAssistCallbacks callbacks;
        callbacks.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
        callbacks.permitted = [] { return true; };
        callbacks.move = [&](int counts) {
            ++moves; screen_yaw += counts / actual_counts_per_degree; return true; };
        callbacks.on_step = [&](const radar::YawAssistStep& step) { steps.push_back(step); };
        const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
        expect(!result.aligned && result.available && result.steps == 1 && moves == 1,
            "落入测量死区必须停止且只输出一步");
        expect(steps.size() == 1 && steps.front().stopped &&
            steps.front().stop_reason.find("死区") != std::string::npos,
            "落入测量死区的步骤必须带停止原因");
    }
}
void yaw_assist_output_gain_unit() {
    radar::YawAssistConfig config;
    config.counts_per_degree = 12.0;
    config.maximum_counts_per_step = 200.0;
    config.maximum_steps = 24;
    config.tolerance_deg = 1.0;
    config.handoff_deadband_deg = 2.5;
    config.output_gain = 0.7;
    const double target_game_yaw = 90.0; // 屏幕目标 0°
    double screen_yaw = 5.0;
    std::vector<radar::YawAssistStep> steps;
    radar::YawAssistCallbacks callbacks;
    callbacks.measure = [&]() -> std::optional<radar::YawReading> {
        radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
    callbacks.permitted = [] { return true; };
    callbacks.move = [&](int counts) { screen_yaw += counts / 12.0; return true; };
    callbacks.on_step = [&](const radar::YawAssistStep& step) { steps.push_back(step); };
    const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
    expect(!result.aligned && result.available && result.steps == 1 &&
        std::abs(result.final_delta_deg) <= 2.5,
        "阻尼粗转必须一步停在测量死区并交给ECC");
    expect(result.final_delta_deg * result.initial_delta_deg > 0,
        "阻尼粗转必须留在目标同侧，不能越过目标形成反向修正");
    expect(steps.size() == 1 && !steps.front().sign_flip && steps.front().stopped &&
        steps.front().stop_reason.find("死区") != std::string::npos,
        "阻尼粗转步骤必须记录未翻转及死区停止原因");
}
void yaw_assist_large_delta_unit() {
    radar::YawAssistConfig config;
    config.counts_per_degree = 10.0;
    config.maximum_counts_per_step = 1000.0;
    config.maximum_steps = 4;
    config.tolerance_deg = 1.0;
    config.handoff_deadband_deg = 2.5;
    config.output_gain = 0.7;
    config.large_delta_deg = 20.0;
    config.large_delta_gain = 0.85;
    const double target_game_yaw = 90.0; // 屏幕目标 0°
    double screen_yaw = 30.0;
    std::vector<radar::YawAssistStep> steps;
    radar::YawAssistCallbacks callbacks;
    callbacks.measure = [&]() -> std::optional<radar::YawReading> {
        radar::YawReading reading; reading.yaw_screen_deg = screen_yaw; return reading; };
    callbacks.permitted = [] { return true; };
    callbacks.move = [&](int counts) { screen_yaw += counts / 10.0; return true; };
    callbacks.on_step = [&](const radar::YawAssistStep& step) { steps.push_back(step); };
    const auto result = radar::assist_yaw(target_game_yaw,config,callbacks);
    expect(result.steps == 2 && !steps.empty() &&
        std::abs(steps.front().gain_scale - 0.85) < 1e-9 &&
        std::abs(steps.front().counts) > 30.0 * 10.0 * 0.7,
        "大角度必须用大角度增益减少往返分段");
    expect(std::abs(result.final_delta_deg) <= 2.5 &&
        result.final_delta_deg * result.initial_delta_deg > 0,
        "大角度分步仍须停在目标同侧并交给ECC");
}
void request_id_monotonic_unit() {
    radar::Config config;
    config.enabled = true;
    const auto now = Clock::now();
    radar::Service first(config);
    first.update_game("de_mirage","T",radar::RoundPhase::FREEZETIME,now);
    const auto first_request = first.active_request(now + 600ms);
    expect(first_request && first_request->id > 0,
        "雷达服务必须生成正的请求ID");
    std::this_thread::sleep_for(2ms);
    radar::Service restarted(config);
    restarted.update_game("de_mirage","T",radar::RoundPhase::FREEZETIME,now);
    const auto restarted_request = restarted.active_request(now + 600ms);
    expect(restarted_request && first_request && restarted_request->id > first_request->id,
        "雷达请求ID必须跨Xen进程重启保持递增，避免OBS插件忽略新请求");
}
void real_cache_evidence(const std::filesystem::path& root) {
    const auto source = root / "cache/radar/spawns.json";
    if (!std::filesystem::exists(source)) {
        std::cout << "[跳过] 未找到真实出生点表，跳过真实缓存验证\n";
        return;
    }
    const auto temp = std::filesystem::temp_directory_path() / "xen-radar-tests/real-cache";
    std::filesystem::remove_all(temp);
    std::filesystem::create_directories(temp);
    std::filesystem::copy_file(source,temp / "spawns.json");
    if (const auto anchors = root / "cache/radar/anchors.json"; std::filesystem::exists(anchors))
        std::filesystem::copy_file(anchors,temp / "anchors.json");
    radar::Config config;
    config.enabled = true;
    config.cache_root = temp.string();
    radar::Service service(config);
    std::string error;
    expect(service.load(error),"真实出生点表加载失败：" + error);
    radar::SpawnPoint t6, ct1;
    expect(service.spawn_point("de_mirage","T",6,t6) &&
        std::abs(t6.x - 1216) < 0.5 && std::abs(t6.y + 115) < 0.5,
        "真实Mirage T6出生点应为1216,-115");
    expect(service.spawn_point("de_mirage","CT",1,ct1) &&
        std::abs(ct1.x + 1656) < 0.5 && std::abs(ct1.y + 1800) < 0.5,
        "真实Mirage CT1出生点应为-1656,-1800");
    const auto t_panel = radar_panel(root / "tests/fixtures/radar/obs_eval/mirage-t.jpg");
    const auto ct_panel = radar_panel(root / "tests/fixtures/radar/obs_eval/mirage-ct.jpg");
    const auto t_detection = radar::detect_self(t_panel);
    const auto ct_detection = radar::detect_self(ct_panel);
    expect(t_detection.valid && ct_detection.valid,"真实Mirage T/CT帧必须唯一配对");
    if (!t_detection.valid || !ct_detection.valid) return;
    radar::Calibration calibration;
    const bool calibrated = service.calibrate_points("de_mirage",
        {t_detection.circle_x,t_detection.circle_y,t6.x,t6.y},
        {ct_detection.circle_x,ct_detection.circle_y,ct1.x,ct1.y},
        std::nullopt,calibration,error);
    expect(calibrated,"真实T6/CT1两点标定失败：" + error);
    expect(calibration.a * calibration.c < 0,"真实两点标定必须 a*c<0");
    const double mismatch = std::abs(std::abs(calibration.a) - std::abs(calibration.c)) /
        ((std::abs(calibration.a) + std::abs(calibration.c)) * 0.5);
    expect(mismatch < 0.02,"真实两点标定两轴比例差必须小于2%，实际=" + std::to_string(mismatch));
    const auto t_bytes = mirage_frame(root);
    const auto ct_bytes = [&] {
        const auto panel = radar_panel(root / "tests/fixtures/radar/obs_eval/mirage-ct.jpg");
        std::vector<std::uint8_t> bytes;
        if (!panel.empty()) cv::imencode(".jpg",panel,bytes,{cv::IMWRITE_JPEG_QUALITY,90});
        return bytes;
    }();
    radar::FrameMetadata metadata;
    metadata.map = "de_mirage";
    metadata.team = "T";
    const auto t_reply = service.submit_frame(t_bytes,metadata,Clock::now());
    metadata.team = "CT";
    const auto ct_reply = service.submit_frame(ct_bytes,metadata,Clock::now());
    expect(t_reply.valid && t_reply.spawn_slot == 6,"真实Mirage T帧应匹配T6：" + t_reply.reason);
    expect(ct_reply.valid && ct_reply.spawn_slot == 1,"真实Mirage CT帧应匹配CT1：" + ct_reply.reason);
    const Json evidence{{"map","de_mirage"},{"calibration",{{"a",calibration.a},{"b",calibration.b},
        {"c",calibration.c},{"d",calibration.d},{"scale_mismatch",mismatch}}},
        {"t_spawn",{{"x",t6.x},{"y",t6.y},{"z",t6.z}}},
        {"ct_spawn",{{"x",ct1.x},{"y",ct1.y},{"z",ct1.z}}},
        {"t_detection",{{"circle_x",t_detection.circle_x},{"circle_y",t_detection.circle_y},
            {"yaw_screen",t_detection.yaw_screen_deg}}},
        {"ct_detection",{{"circle_x",ct_detection.circle_x},{"circle_y",ct_detection.circle_y},
            {"yaw_screen",ct_detection.yaw_screen_deg}}},
        {"t_reply",{{"valid",t_reply.valid},{"spawn_slot",t_reply.spawn_slot},
            {"confidence",t_reply.confidence}}},
        {"ct_reply",{{"valid",ct_reply.valid},{"spawn_slot",ct_reply.spawn_slot},
            {"confidence",ct_reply.confidence}}}};
    write_json(temp / "mirage-verification.json",evidence);
}
void competing_circle_regression() {
    // 地图色块比真正的圆盘更靠近白尖，但位于尖端前方。旋转后也应识别底边后方的圆盘。
    radar::DetectOptions options;
    options.allow_multi_candidate = true;
    for (const int sign : {-1,1}) {
        cv::Mat panel(240,240,CV_8UC3,cv::Scalar(44,44,44));
        const cv::Point center(120,120);
        const auto point = [&](int x,int y) { return center + cv::Point(sign*x,sign*y); };
        cv::circle(panel,center,10,cv::Scalar(245,204,32),cv::FILLED,cv::LINE_AA);
        const std::vector<cv::Point> arrow{point(10,-6),point(10,6),point(18,0)};
        cv::fillConvexPoly(panel,arrow,cv::Scalar(255,255,255),cv::LINE_8);
        const auto baseline = radar::detect_self(panel,options);
        expect(baseline.valid && baseline.refined,"单圆对照必须可用且精修");
        cv::circle(panel,point(23,-4),6,cv::Scalar(108,163,199),cv::FILLED,cv::LINE_8);
        const auto conflict = radar::detect_self(panel,options);
        expect(conflict.circle_count==2 && conflict.white_count==1,"冲突夹具必须保留两圆与同一个白尖");
        expect(conflict.valid && conflict.refined && conflict.marker_b>200 &&
               std::hypot(conflict.circle_x-baseline.circle_x,conflict.circle_y-baseline.circle_y)<1.0,
               "白尖前方更近的地图色块不得替代后方圆盘");
        expect(!radar::detect_self(panel).valid,"严格单人路径仍须拒绝多配对");
        auto locked = options;
        locked.has_self_color = true;
        locked.self_color_b = 108;
        locked.self_color_g = 163;
        locked.self_color_r = 199;
        const auto wrong = radar::detect_self(panel,locked);
        expect(!wrong.valid,"误选地图色块的颜色时不得借用其他圆盘的白尖");
        locked.self_color_b = 245;
        locked.self_color_g = 204;
        locked.self_color_r = 32;
        const auto correct = radar::detect_self(panel,locked);
        expect(correct.valid && correct.refined && correct.self_color_matched && correct.marker_b>200,
               "颜色与几何一致时仍须识别真实圆盘");
    }
}

void multi_player_fov_self_lock_unit(const std::filesystem::path& root) {
    // 合成 5v5 固定雷达底图（含明暗墙体与黑边）+ 4 名不同颜色玩家（含浅青蓝自身 + 橙/紫/绿队友），
    // 验证：1. 单帧静态底图差分 FOV 光锥精准锁定自身；2. Service 多帧自动锁色后隔离贴身队友与背 C4；
    //       3. 死亡/观战期（local_alive=false）不把观战队友颜色误锁成自己；4. 仅剩队友时不误锁队友。
    cv::Mat bg_bgr(479, 479, CV_8UC3, cv::Scalar(15, 15, 15));
    cv::rectangle(bg_bgr, {60, 40, 360, 390}, cv::Scalar(68, 72, 66), cv::FILLED);
    cv::rectangle(bg_bgr, {180, 140, 120, 120}, cv::Scalar(22, 24, 24), cv::FILLED);
    cv::Mat bg_gray;
    cv::cvtColor(bg_bgr, bg_gray, cv::COLOR_BGR2GRAY);

    const auto draw_player = [](cv::Mat& img, cv::Point2d center, double yaw_deg,
                                cv::Scalar bgr, bool with_fov_cone, bool with_c4) {
        const double rad = yaw_deg / radar::kDegreesPerRadian;
        const double ux = std::sin(rad), uy = -std::cos(rad);
        if (with_fov_cone) {
            for (int y = std::max(0, int(center.y) - 82); y <= std::min(img.rows - 1, int(center.y) + 82); ++y) {
                auto* row = img.ptr<cv::Vec3b>(y);
                for (int x = std::max(0, int(center.x) - 82); x <= std::min(img.cols - 1, int(center.x) + 82); ++x) {
                    const double dx = x - center.x, dy = y - center.y;
                    const double r = std::hypot(dx, dy);
                    if (r < 12.0 || r > 78.0) continue;
                    const double cos_a = (dx * ux + dy * uy) / r;
                    if (cos_a >= 0.72) {
                        const int add = static_cast<int>(std::lround(26.0 * (1.0 - (r - 12.0) / 85.0)));
                        for (int c = 0; c < 3; ++c)
                            row[x][c] = static_cast<unsigned char>(std::min(255, int(row[x][c]) + add));
                    }
                }
            }
        }
        // 白色三角尖（指向 yaw）
        const cv::Point2d base_mid = center + cv::Point2d(ux * 9.5, uy * 9.5);
        const cv::Point2d perp(-uy, ux);
        std::vector<cv::Point> tri{
            cv::Point(int(std::lround(center.x + ux * 17.5)), int(std::lround(center.y + uy * 17.5))),
            cv::Point(int(std::lround(base_mid.x + perp.x * 6.5)), int(std::lround(base_mid.y + perp.y * 6.5))),
            cv::Point(int(std::lround(base_mid.x - perp.x * 6.5)), int(std::lround(base_mid.y - perp.y * 6.5))),
        };
        cv::fillConvexPoly(img, tri, cv::Scalar(250, 250, 250), cv::LINE_AA);
        cv::circle(img, cv::Point(int(std::lround(center.x)), int(std::lround(center.y))),
                   10, bgr, cv::FILLED, cv::LINE_AA);
        if (with_c4) {
            cv::rectangle(img, cv::Rect(int(center.x) - 5, int(center.y) - 5, 10, 8),
                          cv::Scalar(160, 165, 170), cv::FILLED);
        }
    };

    const cv::Scalar kBlue(220, 190, 130);   // CS2 真实浅青蓝色（高饱和度擦边）
    const cv::Scalar kOrange(50, 120, 205);
    const cv::Scalar kPurple(140, 30, 170);
    const cv::Scalar kGreen(120, 166, 25);

    // 1. 单帧 4 人图：旧无选项 detect_self 必须拒绝多配对；带底图 allow_multi_candidate 必须锁定蓝色自身
    cv::Mat frame = bg_bgr.clone();
    draw_player(frame, {240, 310}, 30.0, kBlue, true, false);
    draw_player(frame, {130, 220}, 90.0, kOrange, false, false);
    draw_player(frame, {330, 280}, 210.0, kPurple, false, false);
    draw_player(frame, {220, 110}, 150.0, kGreen, false, false);

    const auto legacy = radar::detect_self(frame);
    expect(!legacy.valid, "旧无选项 detect_self 在 4 人同屏下仍应保持严格拒绝多配对");

    radar::DetectOptions opts;
    opts.allow_multi_candidate = true;
    opts.background_gray = &bg_gray;
    const auto fov_det = radar::detect_self(frame, opts);
    expect(fov_det.valid && fov_det.refined && fov_det.fov_cone_confident &&
           fov_det.candidate_players == 4 &&
           std::hypot(fov_det.circle_x - 240.0, fov_det.circle_y - 310.0) < 3.0,
           "底图差分 FOV 视野光锥必须在 4 名玩家中精准锁定蓝色自身: " + fov_det.reason);

    // 2. 锁定自身色后，即使背 C4 且紧贴绿色队友，仍应精准锁定蓝色自身且通过亚像素拟合
    cv::Mat c4_frame = bg_bgr.clone();
    draw_player(c4_frame, {240, 310}, 45.0, kBlue, true, true);
    draw_player(c4_frame, {222, 326}, 45.0, kGreen, false, false); // 紧贴身后同向蹭光锥
    opts.has_self_color = true;
    opts.self_color_b = fov_det.marker_b;
    opts.self_color_g = fov_det.marker_g;
    opts.self_color_r = fov_det.marker_r;
    const auto c4_det = radar::detect_self(c4_frame, opts);
    expect(c4_det.valid && c4_det.refined && c4_det.self_color_matched &&
           std::hypot(c4_det.circle_x - 240.0, c4_det.circle_y - 310.0) < 3.0,
           "锁色后背 C4 且绿色队友贴身蹭光锥时必须仍精准锁定蓝色自身: " + c4_det.reason);

    // 3. 自己阵亡不在场、画面仅剩 1 名橙色队友时，已锁色必须拒绝输出，绝不误锁队友
    cv::Mat dead_frame = bg_bgr.clone();
    draw_player(dead_frame, {130, 220}, 90.0, kOrange, false, false);
    const auto dead_det = radar::detect_self(dead_frame, opts);
    expect(!dead_det.valid, "已锁色后仅剩异色队友必须拒绝输出，防止误锁队友");

    // 4. Service 端到端自动底图学习 + 3 票锁色 + 死亡观战不污染颜色锁回归
    const auto cache = std::filesystem::temp_directory_path() / "xen-radar-tests/multi-player-cache";
    std::filesystem::remove_all(cache);
    std::filesystem::create_directories(cache);
    write_json(cache / "anchors.json", {{"schema_version", 1}, {"anchors", Json::array()}});
    // 出生点投影落在 (240,310) 与 (250,310)，相距一个图标半径。
    const Json spawn_a{{"x",400.0},{"y",-1100.0},{"z",0.0},{"verified",true}};
    const Json spawn_b{{"x",500.0},{"y",-1100.0},{"z",0.0},{"verified",true}};
    const Json slots{{"1",spawn_a},{"2",spawn_b}};
    write_json(cache / "spawns.json", {{"schema_version",1},
        {"maps",{{"ancient",{{"T",slots},{"CT",slots}}}}}});
    radar::Config cfg;
    cfg.enabled = true;
    cfg.cache_root = cache.string();
    radar::Service svc(cfg);
    std::string err;
    expect(svc.load(err), "多图标 Service 加载失败: " + err);
    radar::Calibration cal;
    expect(svc.calibrate_points("de_ancient", {100, 100, -1000, 1000}, {300, 300, 1000, -1000},
                                std::nullopt, cal, err), "多图标 Service 标定失败: " + err);

    const auto encode_jpg = [](const cv::Mat& m) {
        std::vector<std::uint8_t> bytes;
        cv::imencode(".jpg", m, bytes, {cv::IMWRITE_JPEG_QUALITY, 92});
        return bytes;
    };
    const auto t0 = Clock::now();
    svc.update_game("de_ancient", "T", radar::RoundPhase::LIVE, t0, true);
    radar::FrameMetadata meta;
    meta.map = "de_ancient"; meta.team = "T";

    // 送入 6 帧移动/转头 4 人帧（间隔 500ms）：前 3 帧自动学出 P25 静态底图，后 3 帧投票锁定蓝色自身
    const double positions[6][3] = {
        {120, 340, 15}, {165, 320, 55}, {210, 300, 95},
        {255, 290, 135}, {295, 310, 180}, {330, 330, 225},
    };
    int locked_valid = 0;
    std::vector<std::vector<std::uint8_t>> training;
    for (int i = 0; i < 6; ++i) {
        cv::Mat f = bg_bgr.clone();
        draw_player(f, {positions[i][0], positions[i][1]}, positions[i][2], kBlue, true, false);
        draw_player(f, {100 + i * 25.0, 120}, 90.0 + i * 20.0, kOrange, false, false);
        draw_player(f, {360 - i * 15.0, 150 + i * 10.0}, 200.0, kPurple, false, false);
        draw_player(f, {150, 200 + i * 18.0}, 300.0, kGreen, false, false);
        training.push_back(encode_jpg(f));
        const auto rep = svc.submit_frame(training.back(), meta, t0 + std::chrono::milliseconds(i * 500));
        if (rep.valid) ++locked_valid;
    }
    const auto p_after = svc.latest(t0 + 3s);
    expect(locked_valid >= 3 && p_after && p_after->valid && p_after->self_color_locked &&
           p_after->self_color_b > p_after->self_color_r + 40,
           "Service 应在冷启动 6 帧内自动学会静态底图并锁定蓝色自身颜色");

    // 模拟死亡观战橙色队友（local_alive=false，橙色带 FOV 光锥连续 6 帧）：绝不能污染已锁定的蓝色！
    svc.update_game("de_ancient", "T", radar::RoundPhase::LIVE, t0 + 4s, false);
    for (int i = 0; i < 6; ++i) {
        cv::Mat f = bg_bgr.clone();
        draw_player(f, {180 + i * 12.0, 220}, 60.0 + i * 15.0, kOrange, true, false);
        (void)svc.submit_frame(encode_jpg(f), meta, t0 + std::chrono::milliseconds(4000 + i * 200));
    }
    const auto p_dead = svc.latest(t0 + 6s);
    expect(p_dead && !p_dead->valid && p_dead->self_color_locked &&
           p_dead->self_color_b > p_dead->self_color_r + 40,
           "死亡观战橙色队友期间绝不能解锁或覆盖已锁定的蓝色自身");

    // 同一局下一回合。自身白尖被遮住，队友光锥看似稳定，不能把队友当作自己。
    const auto freeze = t0 + 6100ms;
    svc.update_game("de_ancient", "T", radar::RoundPhase::FREEZETIME, freeze, true);
    const auto slot_at = [&](Clock::time_point now) {
        const auto doc = Json::parse(svc.position_json(now));
        return doc.contains("freeze_spawn") ? doc.at("freeze_spawn").value("slot",0) : 0;
    };
    cv::Mat packed = bg_bgr.clone();
    draw_player(packed, {250,310}, 90, kOrange, true, false);
    cv::circle(packed,{240,310},10,kBlue,cv::FILLED,cv::LINE_AA);
    const auto packed_jpg = encode_jpg(packed);
    radar::Service cold(cfg);
    expect(cold.load(err),"出生号位冷启动加载失败");
    cold.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze,true);
    cv::Mat lone = bg_bgr.clone();
    draw_player(lone,{250,310},90,kOrange,false,false);
    (void)cold.submit_frame(encode_jpg(lone),meta,freeze);
    const auto pending = Json::parse(cold.position_json(freeze));
    expect(pending.contains("freeze_spawn") && pending.at("freeze_spawn").value("slot",-1)==0,
           "未锁色时即使只配到一名队友也必须等待自身身份确认");
    // 本人绿盘的白尖被挡，右侧蓝盘白尖与本人光锥同向。只按白尖前方亮度会锁到蓝盘。
    std::filesystem::create_directories(cache / "backgrounds");
    expect(cv::imwrite((cache / "backgrounds/de_ancient.png").string(),bg_gray),"写入冷启动底图");
    cv::Mat overlap = bg_bgr.clone();
    for (int y=330; y<380; ++y) {
        for (int x=165; x<320; ++x) {
            if (std::abs(x-240) < (y-310)*1.23)
                overlap.at<cv::Vec3b>(y,x) += cv::Vec3b(42,42,42);
        }
    }
    cv::circle(overlap,{240,310},10,kGreen,cv::FILLED,cv::LINE_AA);
    draw_player(overlap,{250,310},180,kBlue,false,false);
    const auto overlap_jpg = encode_jpg(overlap);
    radar::Service dense(cfg);
    expect(dense.load(err),"冷启动重叠回归加载失败");
    dense.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze,true);
    for (int i=0; i<7; ++i)
        dense.submit_frame(overlap_jpg,meta,freeze+i*40ms);
    const auto cold_result = dense.latest(freeze+250ms);
    expect(cold_result && cold_result->self_color_locked && cold_result->self_color_g > cold_result->self_color_b &&
           dense.confirmed_spawn() && dense.confirmed_spawn()->slot==1,
           "重叠冷启动不能把本人光锥借给同向蓝色队友，应确认绿色本人 1 号");
    const auto first_generation=dense.confirmed_spawn() ? dense.confirmed_spawn()->generation : 0;
    expect(dense.self_color()=="auto" && dense.set_self_color("auto") && dense.confirmed_spawn() &&
           !dense.set_self_color("unknown") && dense.confirmed_spawn(),
           "旧设置自动，同值重送或非法设置不撤销有效确认");
    expect(dense.set_self_color("yellow") && !dense.confirmed_spawn() && !dense.latest(freeze+300ms)->valid &&
           dense.last_frame().empty() && Json::parse(dense.position_json(freeze+300ms)).at("freeze_spawn").at("slot")==0,
           "改色立即失效旧号、待用位置及 JPEG，显式发布待确认");
    for (int i=0; i<8; ++i)
        dense.submit_frame(overlap_jpg,meta,freeze+310ms+i*40ms);
    expect(!dense.confirmed_spawn() && !dense.latest(freeze+640ms)->valid &&
           Json::parse(dense.context_json(freeze+640ms)).at("self_color")=="yellow",
           "手选色缺失不能借用旁边的绿色本人或蓝色队友");
    const auto modes = {std::pair{"yellow",cv::Scalar(73,230,230)},std::pair{"blue",kBlue},
                        std::pair{"green",kGreen},std::pair{"orange",kOrange},std::pair{"purple",kPurple}};
    auto time=freeze+650ms;
    for (const auto& [name,tint] : modes) {
        expect(dense.set_self_color(name),"应接受五种颜色");
        cv::Mat chosen=bg_bgr.clone();
        draw_player(chosen,{240,310},0,tint,false,false);
        for (int i=0; i<3; ++i)
            dense.submit_frame(encode_jpg(chosen),meta,time+=40ms);
        const auto current=dense.confirmed_spawn();
        expect(current && current->slot==1 && current->generation>first_generation &&
               dense.latest(time)->valid && dense.self_color()==name,
               std::string("手选颜色可以用清楚的本人图标独立确认和定位：")+name);
        expect(dense.set_self_color(name) && current && dense.confirmed_spawn() &&
               dense.confirmed_spawn()->generation==current->generation,
               "重连重送相同颜色不破坏现有确认");
    }
    // 采集停止时不应无限期沿用手选号位。断帧后同色重现也须重新积累有效帧。
    const auto before_stall=dense.confirmed_spawn();
    time+=std::chrono::milliseconds(cfg.position_max_age_ms+10);
    expect(Json::parse(dense.position_json(time))["freeze_spawn"]["slot"]==0,
           "手选颜色在无新画面时必须撤销超期的站位证据");
    cv::Mat recovered=bg_bgr.clone();
    draw_player(recovered,{240,310},0,kPurple,false,false);
    const auto recovered_jpg=encode_jpg(recovered);
    dense.submit_frame(recovered_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn(),"手选断流后首帧不能复活旧确认");
    dense.submit_frame(recovered_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn(),"手选断流后第二帧仍须等待第三票");
    dense.submit_frame(recovered_jpg,meta,time+=40ms);
    const auto after_stall=dense.confirmed_spawn();
    expect(before_stall && after_stall && before_stall->generation!=after_stall->generation,
           "断流后须以新的出生确认代际恢复");
    dense.submit_frame(overlap_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn() && !dense.latest(time)->valid,
           "手选本人已被完全遮挡，不能保留可用的旧号和推荐");
    for (int i=0;i<3;++i) dense.submit_frame(recovered_jpg,meta,time+=40ms);
    dense.update_game("de_ancient","T",radar::RoundPhase::LIVE,time+=40ms,true);
    dense.submit_frame(overlap_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn() && Json::parse(dense.position_json(time))["freeze_spawn"]["slot"]==0,
           "解冻后手选本人遮挡时生产与页面均暂不可用");
    dense.submit_frame(recovered_jpg,meta,time+=40ms);
    expect(dense.confirmed_spawn() && dense.confirmed_spawn()->slot==1,
           "解冻后同色圆盘在原位恢复，不能因一帧遮挡永久丢失推荐");
    cv::Mat shifted=bg_bgr.clone();
    draw_player(shifted,{275,310},0,kPurple,false,false);
    const auto shifted_jpg=encode_jpg(shifted);
    dense.submit_frame(shifted_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn(),"解冻后离位首帧不能继续显示手选原站位");
    dense.submit_frame(shifted_jpg,meta,time+=40ms);
    dense.submit_frame(recovered_jpg,meta,time+=40ms);
    expect(!dense.confirmed_spawn(),"已确认离位后不能重新激活旧出生号");
    dense.update_game("de_mirage","T",radar::RoundPhase::WARMUP,time+=40ms);
    dense.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,time+=40ms);
    expect(dense.self_color()=="purple" && !dense.confirmed_spawn(),"换图换局清确认，保留手选");
    dense.start_async_worker();
    for (int i=0; i<6; ++i)
        dense.submit_frame_async(overlap_jpg,meta,time+=40ms);
    expect(dense.set_self_color("auto"),"恢复自动");
    dense.stop_async_worker();
    expect(dense.last_frame().empty() && !dense.latest(time)->self_color_locked && !dense.confirmed_spawn(),
           "恢复自动时不能让排队或在途旧帧重新发布结果");
    for (int i=0; i<7; ++i)
        dense.submit_frame(overlap_jpg,meta,time+=400ms);
    expect(dense.confirmed_spawn() && dense.confirmed_spawn()->slot==1 && dense.latest(time)->self_color_g>150,
           "恢复自动后旧颜色无效，冻结帧不得污染就绪底图，须重新判定绿色本人");
    (void)svc.submit_frame(packed_jpg, meta, freeze);
    expect(slot_at(freeze)==0, "冻结期单帧不能确认号位");
    for (int i=1; i<=9; ++i)
        (void)svc.submit_frame(packed_jpg, meta, freeze + i*50ms);
    const auto obscured = svc.latest(freeze+450ms);
    expect(obscured && obscured->self_color_locked && obscured->self_color_b > obscured->self_color_r+40,
           "冻结期队友的异色光锥不能夺取自身锁色");
    expect(slot_at(freeze+450ms)==1 && obscured && !obscured->valid && !obscured->spawn_slot,
           "缺白尖时多帧自身色只提供出生推荐，不能生成精修坐标或正式号位");
    expect(Json::parse(svc.position_json(freeze+450ms))["freeze_spawn"].value("binding_radius",0.0)==50.0,
           "方案归属只使用相邻核准点间距的一半，与实时雷达距离无关");
    const auto published_spawn=Json::parse(svc.position_json(freeze+450ms)).at("freeze_spawn");
    const auto active_spawn=svc.confirmed_spawn();
    expect(active_spawn && published_spawn.value("generation",std::string{})==std::to_string(active_spawn->generation),
           "页面回执需要与服务端同代的出生号位标识");
    expect(slot_at(freeze+2s)==1 && !svc.latest(freeze+2s)->valid,
           "冻结期购买遮挡保留已确认号位，不延长实测有效期");
    cv::Mat tie = bg_bgr.clone();
    cv::circle(tie,{245,310},10,kBlue,cv::FILLED,cv::LINE_AA);
    for (int i=0; i<4; ++i)
        (void)svc.submit_frame(encode_jpg(tie), meta, freeze+500ms+i*40ms);
    expect(slot_at(freeze+630ms)==1,"相邻号位同色支持接近不能撤销已确认号位");
    for (int i=0; i<3; ++i)
        (void)svc.submit_frame(packed_jpg, meta, freeze+650ms+i*40ms);
    expect(slot_at(freeze+740ms)==1,"号位证据恢复后可重新推荐");
    svc.update_game("de_ancient","T",radar::RoundPhase::LIVE,freeze+750ms,true);
    expect(slot_at(freeze+750ms)==1,"解冻尚未离位应保留出生确认");
    cv::Mat away = bg_bgr.clone();
    cv::circle(away,{275,310},10,kBlue,cv::FILLED,cv::LINE_AA);
    (void)svc.submit_frame(encode_jpg(away),meta,freeze+752ms);
    expect(slot_at(freeze+752ms)==1,"单次错测不撤销已确认站位");
    (void)svc.submit_frame(encode_jpg(away),meta,freeze+755ms);
    expect(slot_at(freeze+755ms)==0 && !svc.confirmed_spawn(),"缺白尖但锁色圆盘连续移出必须清除确认");
    svc.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+760ms,true);
    (void)svc.submit_frame(packed_jpg,meta,freeze+770ms);
    expect(slot_at(freeze+770ms)==0,"新回合不能继承上一回合票数");
    // 密集出生点被队友圆盘覆盖约 70%（仅露月牙弧 < 80px 但 >= 24px）时，若白色视野光锥明确指向同一号位，须正常确认。
    {
        cv::Mat crescent = bg_bgr.clone();
        draw_player(crescent,{240,310},0,kBlue,true,false);
        cv::circle(crescent,{245,310},10,kPurple,cv::FILLED,cv::LINE_AA);
        const auto crescent_jpg = encode_jpg(crescent);
        svc.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+771ms,true);
        for (int i=0; i<3; ++i)
            (void)svc.submit_frame(crescent_jpg,meta,freeze+772ms+i*2ms);
        expect(slot_at(freeze+777ms)==1,
               "密集出生点队友半遮挡仅露月牙弧时，白色视野光锥联合佐证须确认出生号位");
    }
    svc.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+780ms,false);
    for (int i=0; i<3; ++i)
        (void)svc.submit_frame(packed_jpg,meta,freeze+790ms+i*30ms);
    expect(slot_at(freeze+860ms)==0,"死亡观战不能生成出生推荐");

    // 色块外框、左侧字和右侧深色显示屏，使用非录像中的自身色。
    const auto bomb = [&](cv::Mat& image, int x, int y, cv::Scalar tint) {
        cv::rectangle(image,{x-10,y-7,20,13},tint,cv::FILLED);
        cv::rectangle(image,{x+1,y-5,7,4},tint*0.48,cv::FILLED);
        cv::rectangle(image,{x-8,y-3,5,4},tint*0.52,cv::FILLED);
    };
    // 实录中出生时 C4 横框曾先于全部玩家出现，不能把旧锁色的孤立背包当作圆盘。
    radar::Service stale(cfg);
    expect(stale.load(err),"过期自动颜色回归加载失败");
    stale.update_game("de_ancient","T",radar::RoundPhase::LIVE,t0);
    for (int i=0;i<6;++i) stale.submit_frame(training.at(i),meta,t0+i*500ms);
    expect(stale.latest(t0+3s)->self_color_locked && stale.latest(t0+3s)->self_color_b>200,
           "过期颜色回归须先自动锁蓝");
    stale.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze);
    auto only_bomb=bg_bgr.clone();
    bomb(only_bomb,250,310,kBlue);
    for (int i=0;i<4;++i) stale.submit_frame(encode_jpg(only_bomb),meta,freeze+i*20ms);
    expect(!stale.confirmed_spawn(),"只有 C4 横框没有独立圆弧，不能按旧锁色确认出生号");
    bool wrong=false;
    for (int i=0;i<12;++i) {
        stale.submit_frame(overlap_jpg,meta,freeze+100ms+i*20ms);
        const auto reported=stale.confirmed_spawn();
        if (reported && reported->slot!=1) wrong=true;
    }
    expect(!wrong && stale.confirmed_spawn() && stale.confirmed_spawn()->slot==1 &&
           stale.latest(freeze+350ms)->self_color_g>stale.latest(freeze+350ms)->self_color_b,
           "独立圆盘和两侧锥边连续指向本人时应纠正过期的自动锁色，期间不能确认邻位");
    const auto sample = [&](cv::Mat image, int ms, bool carrying) {
        const auto time = freeze+std::chrono::milliseconds(ms);
        svc.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,time,true,carrying,6);
        svc.submit_frame(encode_jpg(image),meta,time);
        return Json::parse(svc.position_json(time)).value("c4_marker",std::string{});
    };
    cv::Mat covered = bg_bgr.clone();
    cv::circle(covered,{240,310},10,kBlue,cv::FILLED);
    bomb(covered,240,310,kBlue);
    expect(sample(covered,865,true)=="self","自身 C4 需要识别同色屏框");
    sample(covered,870,true);
    sample(covered,875,true);
    expect(slot_at(freeze+875ms)==1,"自身 C4 无白尖时仍可独立确认");
    auto ally=packed.clone();
    bomb(ally,250,310,kOrange);
    expect(sample(ally,880,false)=="teammate","重叠的异色 C4 不能夺取身份");
    // 色度混叠会抬高深屏的单通道峰值，外框、字形和亮度对比仍然独立可见。
    auto chroma = packed.clone();
    bomb(chroma,250,310,{142,64,175});
    cv::rectangle(chroma,{251,305,7,4},{133,10,164},cv::FILLED);
    expect(sample(chroma,881,false)=="teammate" && slot_at(freeze+881ms)==1,
           "深屏单通道峰值接近边框时也要正确识别队友 C4");
    cv::rectangle(chroma,{251,305,7,4},{142,64,175},cv::FILLED);
    expect(sample(chroma,882,false).empty() && slot_at(freeze+882ms)==1,
           "没有深屏的色块不能当作队友 C4");
    // 相邻图标会使右侧更亮。只有深屏、左侧没有字形的色块仍应拒绝。
    auto flat = bg_bgr.clone();
    cv::rectangle(flat,{240,303,20,13},{120,85,185},cv::FILLED);
    cv::rectangle(flat,{240,303,10,13},{100,65,165},cv::FILLED);
    cv::rectangle(flat,{251,305,7,4},{60,42,92},cv::FILLED);
    expect(sample(flat,883,false).empty() && slot_at(freeze+883ms)==1,
           "右侧高亮不能替代左侧独立的暗色字形");
    bomb(ally,250,310,{245,245,245});
    expect(sample(ally,885,false)=="ground" && slot_at(freeze+885ms)==1,
           "白色落包不能切号");
    svc.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+890ms,true,false,7);
    expect(!svc.confirmed_spawn(),"连续冻结但 GSI 回合号变化也必须重置");
    for (int i=0; i<3; ++i) sample(covered,892+i,true);
    expect(svc.confirmed_spawn().has_value(),"重新确认后检查换边");
    svc.update_game("de_ancient","CT",radar::RoundPhase::FREEZETIME,freeze+895ms,true);
    expect(!svc.confirmed_spawn(),"同帧换边必须撤销确认");
    // 换图会丢弃底图，单独训练一个实例，避免影响下方同图热身切换的前置条件。
    radar::Service switched(cfg);
    expect(switched.load(err),"换图回归需要当前标定");
    switched.update_game("de_ancient","T",radar::RoundPhase::LIVE,t0);
    for (int i=0;i<6;++i) switched.submit_frame(training.at(i),meta,t0+i*500ms);
    const auto confirm = [&](Clock::time_point start) {
        switched.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,start);
        for (int i=0;i<3;++i) switched.submit_frame(packed_jpg,meta,start+i*50ms);
        expect(switched.confirmed_spawn().has_value(),"边界测试必须从已确认的出生点开始");
    };
    confirm(freeze);
    switched.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+11s);
    expect(!switched.confirmed_spawn(),"无回合号且游戏心跳断流不能跨回合沿用");
    confirm(freeze+12s);
    switched.update_game("de_ancient","T",radar::RoundPhase::LIVE,freeze+13s,false);
    expect(!switched.confirmed_spawn(),"死亡必须撤销已确认站位");
    confirm(freeze+14s);
    switched.update_game("de_mirage","T",radar::RoundPhase::FREEZETIME,freeze+15s);
    expect(!switched.confirmed_spawn(),"换图必须撤销确认");
    switched.update_game("de_ancient","T",radar::RoundPhase::FREEZETIME,freeze+16s,true,true);
    for (int i=0;i<6;++i) switched.submit_frame(packed_jpg,meta,freeze+16s+i*50ms);
    expect(!switched.confirmed_spawn() && !switched.latest(freeze+17s)->self_color_locked,
           "GSI 自己带包时，单凭队友白尖和异色光锥不能首次锁色");

    // 5. 热身切入正式冻结期（WARMUP -> FREEZETIME）必须自动重置颜色锁，避免热身颜色带入正式局
    svc.update_game("de_ancient", "T", radar::RoundPhase::WARMUP, t0 + 7s, true);
    svc.update_game("de_ancient", "T", radar::RoundPhase::FREEZETIME, t0 + 8s, true);
    cv::Mat f_live = bg_bgr.clone();
    draw_player(f_live, {240, 310}, 30.0, kOrange, true, false);
    draw_player(f_live, {130, 220}, 90.0, kBlue, false, false);
    const auto rep_live = svc.submit_frame(encode_jpg(f_live), meta, t0 + 8500ms);
    const auto p_live = svc.latest(t0 + 8600ms);
    expect(rep_live.valid && p_live && !p_live->self_color_locked &&
           p_live->marker_r > p_live->marker_b + 80,
           "WARMUP 切入 FREEZETIME 后必须清空旧锁并按新光锥即时识别新分配的自身颜色");

    // 6. 热身期完成自动锁色后若经由 UNKNOWN / OVER 过渡再进入正式 LIVE/FREEZETIME，
    // 也必须强制清除热身期残留颜色锁，禁止把热身误锁颜色带入正式对局。
    svc.update_game("de_ancient", "T", radar::RoundPhase::WARMUP, t0 + 9s, true);
    cv::Mat f_warmup_blue = bg_bgr.clone();
    draw_player(f_warmup_blue, {160, 240}, 45.0, kBlue, true, false);
    draw_player(f_warmup_blue, {260, 320}, 90.0, kOrange, false, false);
    const auto warmup_jpg = encode_jpg(f_warmup_blue);
    for (int i = 0; i < 4; ++i) {
        svc.submit_frame(warmup_jpg, meta, t0 + 9100ms + i * 80ms);
    }
    const auto p_warmup = svc.latest(t0 + 9500ms);
    expect(p_warmup && p_warmup->self_color_locked && p_warmup->self_color_b > p_warmup->self_color_r + 80,
           "测试前置条件：热身阶段应已自动锁定蓝色");
    // 模拟热身结束经过 OVER -> UNKNOWN 后进入正式对局 LIVE
    svc.update_game("de_ancient", "T", radar::RoundPhase::OVER, t0 + 10s, true);
    svc.update_game("de_ancient", "T", radar::RoundPhase::UNKNOWN, t0 + 10500ms, true);
    svc.update_game("de_ancient", "T", radar::RoundPhase::LIVE, t0 + 11s, true);
    const auto rep_after_gap = svc.submit_frame(encode_jpg(f_live), meta, t0 + 11200ms);
    const auto p_after_gap = svc.latest(t0 + 11300ms);
    expect(rep_after_gap.valid && p_after_gap && !p_after_gap->self_color_locked &&
           p_after_gap->marker_r > p_after_gap->marker_b + 80,
           "WARMUP 经 OVER/UNKNOWN 进入正式 LIVE 时必须清除热身期颜色锁并按新光锥识别真实颜色");
    std::filesystem::remove_all(cache);
}
void async_latest_frame_pipeline_unit() {
    radar::Config cfg;
    cfg.enabled = true;
    radar::Service svc(cfg);
    svc.start_async_worker();
    radar::FrameMetadata meta;
    meta.map = "de_mirage";
    meta.team = "T";
    const auto t0 = Clock::now();
    // 连续投递多帧空/无效 JPEG 应立即返回 queued 且不阻塞网络线程；析构/停止安全。
    for (int i = 0; i < 16; ++i) {
        const auto rep = svc.submit_frame_async({}, meta, t0 + std::chrono::milliseconds(i));
        expect(rep.valid && rep.reason == "queued", "异步单槽 submit_frame_async 应立即返回 queued");
    }
    std::this_thread::sleep_for(30ms);
    const auto latest = svc.latest(Clock::now());
    expect(latest.has_value() && latest->frame_seq >= 1,
        "异步工作线程必须消费至少一帧并更新 frame_seq");
    svc.stop_async_worker();
}
void roi_tracking_unit(const std::filesystem::path& root) {
    // 1. 真实证据帧全图 vs 128x128 局部 ROI 坐标与朝向完全一致，并测量耗时对比。
    const auto directory = root / "tests/fixtures/radar/obs_eval";
    const char* files[] = {"frame-2560x1440.jpg", "mirage-t.jpg", "mirage-ct.jpg"};
    cv::Mat bench_panel;
    radar::Detection bench_full;
    for (const auto* name : files) {
        const auto panel = radar_panel(directory / name);
        expect(!panel.empty(), std::string("ROI 测试读取证据帧失败：") + name);
        if (panel.empty()) continue;
        const auto full = radar::detect_self(panel);
        expect(full.valid && full.refined, std::string("ROI 全图基线必须 valid/refined：") + name);
        if (!full.valid || !full.refined) continue;
        if (bench_panel.empty()) { bench_panel = panel; bench_full = full; }

        radar::DetectOptions roi_opts;
        roi_opts.allow_multi_candidate = true;
        roi_opts.has_roi_hint = true;
        roi_opts.roi_center_x = full.circle_x + 4.0;
        roi_opts.roi_center_y = full.circle_y - 3.0;
        roi_opts.roi_size = 128;
        const auto roi_res = radar::detect_self(panel, roi_opts);
        expect(roi_res.valid && roi_res.refined, std::string("ROI 检测必须 valid/refined：") + name);
        expect(std::hypot(roi_res.circle_x - full.circle_x, roi_res.circle_y - full.circle_y) <= 0.05,
            std::string("ROI 与全图坐标必须一致：") + name +
            " diff=" + std::to_string(std::hypot(roi_res.circle_x - full.circle_x, roi_res.circle_y - full.circle_y)));
        expect(circular_difference(roi_res.yaw_screen_deg, full.yaw_screen_deg) <= 0.05,
            std::string("ROI 与全图朝向必须一致：") + name);

        // 2. 错位 ROI（目标不在裁剪框内）必须无缝回退全图并命中同一目标。
        radar::DetectOptions miss_opts = roi_opts;
        miss_opts.roi_center_x = full.circle_x > 240 ? 64.0 : 415.0;
        miss_opts.roi_center_y = full.circle_y > 240 ? 64.0 : 415.0;
        const auto fallback_res = radar::detect_self(panel, miss_opts);
        expect(fallback_res.valid && fallback_res.refined &&
            std::hypot(fallback_res.circle_x - full.circle_x, fallback_res.circle_y - full.circle_y) <= 0.05,
            std::string("ROI 丢检必须自动无缝回退全图：") + name);
    }

    // 3. 5v5 已锁色多图标：ROI 内仅含队友时必须自动回退全图锁定自身，绝不误锁队友。
    {
        cv::Mat f(479, 479, CV_8UC3, cv::Scalar(42, 46, 52));
        // 自身蓝色在右上 (360, 120)
        cv::circle(f, {360, 120}, 10, cv::Scalar(235, 160, 40), -1, cv::LINE_AA);
        cv::fillConvexPoly(f, std::vector<cv::Point>{{355, 109}, {365, 109}, {360, 103}},
            cv::Scalar::all(255), cv::LINE_AA);
        // 队友橙色在左下 (120, 360)
        cv::circle(f, {120, 360}, 10, cv::Scalar(30, 140, 245), -1, cv::LINE_AA);
        cv::fillConvexPoly(f, std::vector<cv::Point>{{115, 349}, {125, 349}, {120, 343}},
            cv::Scalar::all(255), cv::LINE_AA);

        radar::DetectOptions opts;
        opts.allow_multi_candidate = true;
        opts.has_self_color = true;
        opts.self_color_b = 235; opts.self_color_g = 160; opts.self_color_r = 40;
        opts.has_roi_hint = true;
        opts.roi_center_x = 120; opts.roi_center_y = 360; // 故意指向队友
        opts.roi_size = 128;
        const auto res = radar::detect_self(f, opts);
        expect(res.valid && res.refined &&
            std::hypot(res.circle_x - 360.0, res.circle_y - 120.0) <= 2.0 &&
            res.marker_b > res.marker_r + 60,
            "已锁色 ROI 仅含队友时必须回退全图锁定自身蓝色，绝不误锁队友");

        // 未锁色且无底图、多目标时，即使 ROI 内恰好只有 1 名玩家也不能绕过安全拒绝。
        // 这里先把自身放进 (120, 120)，队友放 (145, 120) 同在 ROI 内。
        cv::Mat f2(479, 479, CV_8UC3, cv::Scalar(42, 46, 52));
        cv::circle(f2, {120, 120}, 10, cv::Scalar(235, 160, 40), -1, cv::LINE_AA);
        cv::fillConvexPoly(f2, std::vector<cv::Point>{{115, 109}, {125, 109}, {120, 103}},
            cv::Scalar::all(255), cv::LINE_AA);
        cv::circle(f2, {175, 120}, 10, cv::Scalar(30, 140, 245), -1, cv::LINE_AA);
        cv::fillConvexPoly(f2, std::vector<cv::Point>{{170, 109}, {180, 109}, {175, 103}},
            cv::Scalar::all(255), cv::LINE_AA);
        radar::DetectOptions unlocked;
        unlocked.allow_multi_candidate = true;
        unlocked.has_roi_hint = true;
        unlocked.roi_center_x = 135; unlocked.roi_center_y = 120;
        unlocked.roi_size = 128;
        const auto res2 = radar::detect_self(f2, unlocked);
        expect(!res2.valid, "未锁色多目标在 ROI 内无底图时必须安全拒绝并回退全图，不得误锁");
    }

    // 4. 单帧 detect_self 全图 vs 128x128 ROI 耗时对照（仅输出诊断统计）。
    if (!bench_panel.empty()) {
        auto bench = [&](bool use_roi) {
            radar::DetectOptions opts;
            opts.allow_multi_candidate = true;
            opts.has_roi_hint = use_roi;
            opts.roi_center_x = bench_full.circle_x;
            opts.roi_center_y = bench_full.circle_y;
            opts.roi_size = 128;
            // 预热
            for (int i = 0; i < 5; ++i) (void)radar::detect_self(bench_panel, opts);
            std::vector<double> ms;
            ms.reserve(40);
            for (int i = 0; i < 40; ++i) {
                const auto t0 = Clock::now();
                const auto d = radar::detect_self(bench_panel, opts);
                const auto t1 = Clock::now();
                expect(d.valid, "ROI 基准帧检测必须 valid");
                ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            }
            std::sort(ms.begin(), ms.end());
            const double p50 = ms[ms.size() / 2];
            const double p95 = ms[(ms.size() * 95) / 100];
            const double mx = ms.back();
            std::cout << "[BENCH] detect_self " << (use_roi ? "ROI128" : "FULL479")
                      << " P50=" << p50 << "ms P95=" << p95 << "ms Max=" << mx << "ms\n";
        };
        bench(false);
        bench(true);
    }
}
void color_drift_and_cone_edge_regression() {
    // 1. 假光锥门禁：无双侧 102° 锐利锥边的前向亮区不得在未锁色时骗过 fov_cone_confident 误锁队友。
    {
        cv::Mat bg(479, 479, CV_8U, cv::Scalar(55));
        cv::Mat frame(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
        // 仅在“黄色队友”正前方画一块柔和矩形亮区，模拟亮区地图背景或文字干扰（无 102° 锐利锥边）。
        cv::rectangle(frame, {165, 290}, {215, 345}, cv::Scalar(82, 82, 82), -1);
        cv::circle(frame, {190, 365}, 10, cv::Scalar(73, 230, 230), -1, cv::LINE_AA);
        cv::fillConvexPoly(frame, std::vector<cv::Point>{{184, 353}, {196, 353}, {190, 346}},
            cv::Scalar::all(255), cv::LINE_AA);
        radar::DetectOptions opts;
        opts.allow_multi_candidate = true;
        opts.background_gray = &bg;
        const auto det = radar::detect_self(frame, opts);
        expect(!det.fov_cone_confident,
               "仅前向亮区、无双侧 102° 锐利锥边的候选不得通过 fov_cone_confident 锁色门禁");
    }
    // 2. 自动锁色冻结：已锁定橙色后，混入偏黄像素不得将锁定色 EMA 拖偏。
    {
        radar::Config cfg;
        cfg.enabled = true;
        cfg.cache_root = (std::filesystem::temp_directory_path() / "xen-radar-tests/drift-cache").string();
        radar::Service service(cfg);
        service.update_game("de_mirage", "T", radar::RoundPhase::LIVE, Clock::now(), true, false, 9);
        const auto encoded = [](const cv::Mat& img) {
            std::vector<std::uint8_t> buf;
            cv::imencode(".jpg", img, buf, {cv::IMWRITE_JPEG_QUALITY, 90});
            return buf;
        };
        auto t = Clock::now();
        cv::Mat bg(479, 479, CV_8U, cv::Scalar(55));
        std::filesystem::create_directories(std::filesystem::u8path(cfg.cache_root) / "backgrounds");
        cv::imwrite((std::filesystem::u8path(cfg.cache_root) / "backgrounds" / "de_mirage.png").string(), bg);
        cv::imwrite((std::filesystem::u8path(cfg.cache_root) / "backgrounds" / "de_inferno.png").string(), bg);
        service.update_game("de_dust2", "T", radar::RoundPhase::LIVE, t, true, false, 9);
        service.update_game("de_mirage", "T", radar::RoundPhase::LIVE, t + std::chrono::milliseconds(10), true, false, 9);
        auto draw_self = [](cv::Mat& img, cv::Point c, cv::Scalar color) {
            std::vector<cv::Point> cone{c, {c.x - 95, c.y - 77}, {c.x + 95, c.y - 77}};
            cv::fillConvexPoly(img, cone, cv::Scalar(92, 92, 92), cv::LINE_AA);
            cv::circle(img, c, 10, color, -1, cv::LINE_AA);
            cv::fillConvexPoly(img, std::vector<cv::Point>{{c.x - 6, c.y - 12}, {c.x + 6, c.y - 12}, {c.x, c.y - 19}},
                cv::Scalar::all(255), cv::LINE_AA);
        };
        for (int i = 0; i < 4; ++i) {
            cv::Mat img(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
            draw_self(img, {240, 240}, cv::Scalar(45, 119, 210));
            service.submit_frame(encoded(img), {0, "de_mirage", "T", 0}, t + std::chrono::milliseconds(20 + i * 20));
        }
        const auto locked = service.latest(t + std::chrono::milliseconds(200));
        expect(locked && locked->self_color_locked, "应通过清晰 102° 光锥锁定橙色");
        const int init_g = locked ? locked->self_color_g : -1;
        // 连续喂入 8 帧橙黄混色干扰（绿通道从 120 抬高至 180，仍在旧距离 65 内）
        for (int i = 0; i < 8; ++i) {
            cv::Mat img(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
            draw_self(img, {240, 240}, cv::Scalar(58, 178, 210));
            service.submit_frame(encoded(img), {0, "de_mirage", "T", 0}, t + std::chrono::milliseconds(150 + i * 20));
        }
        const auto after = service.latest(t + std::chrono::milliseconds(400));
        expect(after && after->self_color_locked && std::abs(after->self_color_g - init_g) <= 2,
               "锁定橙色后混色干扰不得将锁定色绿通道拖偏，实际 init_g=" + std::to_string(init_g) +
               " after_g=" + std::to_string(after ? after->self_color_g : -1));

        const auto gen_before = Json::parse(service.context_json(t + std::chrono::milliseconds(410)))
            .value("self_color_generation", std::string{});
        // 跨大厅空 map="" 切入新地图且无热身直进 FREEZETIME 时，必须清除上局锁色
        service.update_game("", "", radar::RoundPhase::UNKNOWN, t + std::chrono::milliseconds(500), false, false, std::nullopt);
        service.update_game("de_inferno", "CT", radar::RoundPhase::FREEZETIME, t + std::chrono::milliseconds(600), true, false, 0);
        const auto pos_after_switch = service.latest(t + std::chrono::milliseconds(610));
        const auto ctx_after_switch = Json::parse(service.context_json(t + std::chrono::milliseconds(610)));
        expect(pos_after_switch && !pos_after_switch->self_color_locked &&
               service.position_json(t + std::chrono::milliseconds(610)).find("\"self_color_locked\":false") != std::string::npos &&
               ctx_after_switch.value("self_color_generation", std::string{}) != gen_before,
               "经历大厅空 map 后切换至新地图直入 FREEZETIME 必须清除上局残留锁色");

        // 同图经大厅空 map="" 后重开第 0 回合也必须清除上局锁色
        for (int i = 0; i < 4; ++i) {
            cv::Mat img(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
            draw_self(img, {240, 240}, cv::Scalar(45, 119, 210));
            service.submit_frame(encoded(img), {0, "de_inferno", "CT", 0}, t + std::chrono::milliseconds(620 + i * 20));
        }
        const auto relocked = service.latest(t + std::chrono::milliseconds(720));
        expect(relocked && relocked->self_color_locked, "新图冻结期应能重新学习自身锁色");
        service.update_game("", "", radar::RoundPhase::UNKNOWN, t + std::chrono::milliseconds(800), false, false, std::nullopt);
        service.update_game("de_inferno", "CT", radar::RoundPhase::FREEZETIME, t + std::chrono::milliseconds(900), true, false, 0);
        const auto pos_same_map = service.latest(t + std::chrono::milliseconds(910));
        expect(pos_same_map && !pos_same_map->self_color_locked,
               "同图经历大厅空 map 后重开第 0 回合直入 FREEZETIME 必须清除上局残留锁色");

        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::u8path(cfg.cache_root), ec);
    }
    // YawAssist 恰好在最后一步（step == maximum_steps - 1）收敛进容差时必须标记 aligned=true
    {
        radar::YawAssistConfig ycfg;
        ycfg.counts_per_degree = 10.0;
        ycfg.maximum_counts_per_step = 150.0;
        ycfg.maximum_steps = 2;
        ycfg.tolerance_deg = 1.0;
        ycfg.handoff_deadband_deg = 0.0;
        ycfg.output_gain = 1.0;
        double screen_yaw = 20.0; // target_game_yaw=90 -> target_screen_yaw=0
        radar::YawAssistCallbacks ycb;
        ycb.measure = [&]() -> std::optional<radar::YawReading> {
            radar::YawReading r; r.yaw_screen_deg = screen_yaw; return r;
        };
        ycb.permitted = [] { return true; };
        ycb.move = [&](int counts) { screen_yaw += counts / 10.0; return true; };
        const auto yres = radar::assist_yaw(90.0, ycfg, ycb);
        expect(yres.aligned && yres.steps == 2 && yres.reason.empty(),
               "粗转在最后一步进入容差时必须置 aligned=true 而非报步数上限");
    }
}
void teammate_front_cone_unit() {
    auto draw_player = [](cv::Mat& img, cv::Point center, cv::Scalar color, double yaw_screen_deg) {
        cv::circle(img, center, 9, color, cv::FILLED, cv::LINE_AA);
        const double rad = yaw_screen_deg / radar::kDegreesPerRadian;
        const cv::Point2d dir(std::sin(rad), -std::cos(rad));
        const cv::Point2d perp(-dir.y, dir.x);
        const cv::Point tip_pt(static_cast<int>(std::lround(center.x + dir.x * 16.0)),
                               static_cast<int>(std::lround(center.y + dir.y * 16.0)));
        const cv::Point b1(static_cast<int>(std::lround(center.x + dir.x * 9.0 + perp.x * 5.0)),
                           static_cast<int>(std::lround(center.y + dir.y * 9.0 + perp.y * 5.0)));
        const cv::Point b2(static_cast<int>(std::lround(center.x + dir.x * 9.0 - perp.x * 5.0)),
                           static_cast<int>(std::lround(center.y + dir.y * 9.0 - perp.y * 5.0)));
        std::vector<cv::Point> tri{tip_pt, b1, b2};
        cv::fillConvexPoly(img, tri, cv::Scalar(255, 255, 255), cv::LINE_AA);
    };
    cv::Mat bg_gray(320, 320, CV_8U, cv::Scalar(40));
    cv::Mat frame_front(320, 320, CV_8UC3, cv::Scalar(40, 40, 40));
    // 自身朝正上 (0°)，黄色；队友在正前方 60px (<=95px, 0°<=22°)，蓝色。
    draw_player(frame_front, {160, 200}, cv::Scalar(40, 220, 250), 0.0);
    draw_player(frame_front, {160, 140}, cv::Scalar(240, 170, 40), 0.0);
    radar::DetectOptions opts;
    opts.allow_multi_candidate = true;
    opts.background_gray = &bg_gray;
    opts.has_self_color = true;
    opts.self_color_b = 40; opts.self_color_g = 220; opts.self_color_r = 250;
    const auto d_front = radar::detect_self(frame_front, opts);
    expect(d_front.valid && d_front.teammates.size() == 1 && d_front.teammate_in_front_cone &&
               std::abs(d_front.teammates[0].relative_bearing_deg) <= 10.0 &&
               std::abs(d_front.teammates[0].distance_px - 60.0) <= 5.0,
           "队友位于自身正前方60px时必须检出 teammate_in_front_cone=true 且方位角接近0度");

    // 队友移至自身右侧 60px (+90° > 22°)：teammate_in_front_cone 必须为 false。
    cv::Mat frame_side(320, 320, CV_8UC3, cv::Scalar(40, 40, 40));
    draw_player(frame_side, {160, 200}, cv::Scalar(40, 220, 250), 0.0);
    draw_player(frame_side, {220, 200}, cv::Scalar(240, 170, 40), 0.0);
    const auto d_side = radar::detect_self(frame_side, opts);
    expect(d_side.valid && d_side.teammates.size() == 1 && !d_side.teammate_in_front_cone &&
               std::abs(d_side.teammates[0].relative_bearing_deg - 90.0) <= 10.0,
           "队友位于自身右侧90度时不得误置 teammate_in_front_cone");

    // 479x479 雷达下 ROI=240 跟踪态覆盖 75px/85px 正前方队友不裁切失效。
    for (int dist_px : {75, 85}) {
        cv::Mat frame_roi(479, 479, CV_8UC3, cv::Scalar(40, 40, 40));
        draw_player(frame_roi, {240, 260}, cv::Scalar(40, 220, 250), 0.0);
        draw_player(frame_roi, {240, 260 - dist_px}, cv::Scalar(240, 170, 40), 0.0);
        radar::DetectOptions roi_opts = opts;
        roi_opts.background_gray = nullptr;
        roi_opts.has_roi_hint = true;
        roi_opts.roi_center_x = 240.0;
        roi_opts.roi_center_y = 260.0;
        roi_opts.roi_size = 240;
        const auto d_roi = radar::detect_self(frame_roi, roi_opts);
        expect(d_roi.valid && d_roi.teammates.size() == 1 && d_roi.teammate_in_front_cone,
               "ROI=240 跟踪窗口下正前方 " + std::to_string(dist_px) + "px 队友不得被裁切漏检");
    }

    // radar::Service 端到端：锁色后进入 ROI=240 跟踪帧仍能保持 teammate_in_front_cone=true，死亡立即清零。
    {
        radar::Config cfg;
        cfg.enabled = true;
        cfg.position_max_age_ms = 3000;
        cfg.cache_root = (std::filesystem::temp_directory_path() / "xen-radar-tests/cone-service-cache").string();
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::u8path(cfg.cache_root), ec);
        std::filesystem::create_directories(std::filesystem::u8path(cfg.cache_root) / "backgrounds");
        write_json(std::filesystem::u8path(cfg.cache_root) / "anchors.json",
                   {{"schema_version", 1}, {"anchors", Json::array()}});
        write_json(std::filesystem::u8path(cfg.cache_root) / "spawns.json",
                   {{"schema_version", 1}, {"maps", Json::object()}});
        cv::Mat bg479(479, 479, CV_8U, cv::Scalar(55));
        cv::imwrite((std::filesystem::u8path(cfg.cache_root) / "backgrounds" / "de_mirage.png").string(), bg479);
        radar::Service service(cfg);
        std::string cal_err;
        expect(service.load(cal_err), "视锥服务测试加载失败：" + cal_err);
        radar::Calibration cal;
        expect(service.calibrate_points("de_mirage", {100, 100, -1000, 1000}, {300, 300, 1000, -1000},
                                        std::nullopt, cal, cal_err),
               "视锥服务测试两点标定失败：" + cal_err);
        const auto t_now = Clock::now();
        service.update_game("de_mirage", "T", radar::RoundPhase::LIVE, t_now, true, false, 1);
        expect(service.set_self_color("yellow"), "视锥服务测试切换自身颜色失败");
        const auto draw_self_with_cone = [&](cv::Mat& img, cv::Point c, cv::Scalar color) {
            std::vector<cv::Point> cone{c, {c.x - 95, c.y - 77}, {c.x + 95, c.y - 77}};
            cv::fillConvexPoly(img, cone, cv::Scalar(92, 92, 92), cv::LINE_AA);
            draw_player(img, c, color, 0.0);
        };
        const auto encode_jpg = [](const cv::Mat& img) {
            std::vector<std::uint8_t> buf;
            cv::imencode(".jpg", img, buf, {cv::IMWRITE_JPEG_QUALITY, 90});
            return buf;
        };
        // 连续喂入 4 帧（第 2~4 帧走 ROI=240 跟踪路径），正前方 75px 为蓝色队友。
        for (int i = 0; i < 4; ++i) {
            cv::Mat img(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
            draw_self_with_cone(img, {240, 260}, cv::Scalar(73, 230, 230));
            draw_player(img, {240, 185}, cv::Scalar(240, 170, 40), 0.0);
            service.submit_frame(encode_jpg(img), {0, "de_mirage", "T", 0}, Clock::now());
        }
        expect(service.teammate_in_front_cone(),
               "radar::Service 连续 ROI 跟踪帧下 75px 正前方队友必须保持 teammate_in_front_cone=true");
        service.update_game("de_mirage", "T", radar::RoundPhase::LIVE, Clock::now(), false, false, 1);
        expect(!service.teammate_in_front_cone(),
               "本地玩家死亡后 teammate_in_front_cone 必须立即清零");
        std::filesystem::remove_all(std::filesystem::u8path(cfg.cache_root), ec);
    }
    {
        // farthest_point 传入 ROI 与全图遍历结果必须完全一致
        cv::Mat labels = cv::Mat::zeros(120, 120, CV_32S);
        labels.at<int>(30, 40) = 3;
        labels.at<int>(32, 48) = 3;
        labels.at<int>(36, 45) = 3;
        const cv::Point2d origin(30, 30);
        const cv::Rect roi(38, 28, 14, 12);
        expect(radar::detail::farthest_point(labels, 3, origin) ==
                   radar::detail::farthest_point(labels, 3, origin, roi),
               "farthest_point 带 ROI 裁剪结果必须与全图一致");
    }
    {
        // 死亡观战未锁色期不得发布有效本人位置或前向视锥
        radar::Config cfg;
        cfg.enabled = true;
        cfg.position_max_age_ms = 3000;
        const auto root_dir = std::filesystem::temp_directory_path() / "xen-radar-spectator-test";
        cfg.cache_root = root_dir.string();
        std::error_code ec;
        std::filesystem::remove_all(root_dir, ec);
        std::filesystem::create_directories(root_dir / "backgrounds", ec);
        write_json(root_dir / "anchors.json", {{"schema_version", 1}, {"anchors", Json::array()}});
        write_json(root_dir / "spawns.json", {{"schema_version", 1}, {"maps", Json::object()}});
        cv::Mat bg479(479, 479, CV_8U, cv::Scalar(55));
        cv::imwrite((root_dir / "backgrounds" / "de_mirage.png").string(), bg479);
        radar::Service service(cfg);
        std::string err;
        expect(service.load(err), "观战短路测试服务加载：" + err);
        radar::Calibration cal;
        expect(service.calibrate_points("de_mirage", {100, 100, -1000, 1000}, {300, 300, 1000, -1000},
                                        std::nullopt, cal, err),
               "观战短路测试标定失败：" + err);
        expect(service.set_self_color("auto"), "观战短路测试切换 auto 失败");
        service.update_game("de_mirage", "T", radar::RoundPhase::LIVE, Clock::now(), false, false, 1);
        cv::Mat img(479, 479, CV_8UC3, cv::Scalar(55, 55, 55));
        std::vector<cv::Point> cone{{240, 260}, {240 - 95, 260 - 77}, {240 + 95, 260 - 77}};
        cv::fillConvexPoly(img, cone, cv::Scalar(92, 92, 92), cv::LINE_AA);
        draw_player(img, {240, 260}, cv::Scalar(73, 230, 230), 0.0);
        draw_player(img, {240, 185}, cv::Scalar(240, 170, 40), 0.0);
        std::vector<std::uint8_t> jpg;
        cv::imencode(".jpg", img, jpg, {cv::IMWRITE_JPEG_QUALITY, 90});
        const auto pos = service.submit_frame(jpg, {0, "de_mirage", "T", 0}, Clock::now());
        expect(!pos.valid && !service.teammate_in_front_cone(),
               "死亡观战未锁色期不得输出有效本人位置或队友视锥");
        std::filesystem::remove_all(root_dir, ec);
    }
}
}
int main(int argc,char** argv) {
    try {
        const auto root = argc > 1 ? std::filesystem::u8path(argv[1]) : std::filesystem::current_path();
        detector_evidence(root);
        marker_rotation_unit();
        marker_yaw_reference_unit(root);
        nuke_edge_regression(root);
        color_fallback_unit();
        competing_circle_regression();
        multi_player_fov_self_lock_unit(root);
        color_drift_and_cone_edge_regression();
        color_recolor_regression(root);
        calibration_unit();
        anchors_unit();
        service_unit(root);
        yaw_assist_unit();
        yaw_assist_damping_unit();
        yaw_assist_handoff_unit();
        yaw_assist_output_gain_unit();
        yaw_assist_large_delta_unit();
        request_id_monotonic_unit();
        async_latest_frame_pipeline_unit();
        roi_tracking_unit(root);
        teammate_front_cone_unit();
        real_cache_evidence(root);
    } catch (const std::exception& exception) { ++failures; std::cerr << "[异常] " << exception.what() << '\n'; }
    if (!failures) std::cout << "radar tests passed\n";
    return failures ? 1 : 0;
}
