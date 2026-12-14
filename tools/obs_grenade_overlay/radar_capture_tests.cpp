// SPDX-License-Identifier: GPL-2.0-or-later
// 雷达抓帧模块专项测试：不启动 OBS、不依赖网络或游戏，只验证纯函数与本地编码。
#include "radar_capture.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {
int failures = 0;
int checks = 0;

void check(bool condition, const char* reason) {
    ++checks;
    if (!condition) {
        std::cerr << "失败：" << reason << '\n';
        ++failures;
    }
}

std::vector<std::uint8_t> solid(int width, int height, std::uint8_t blue,
                                std::uint8_t green, std::uint8_t red) {
    std::vector<std::uint8_t> image(static_cast<std::size_t>(width) *
                                    static_cast<std::size_t>(height) * 4, 0);
    for (std::size_t index = 0; index < image.size(); index += 4) {
        image[index] = blue;
        image[index + 1] = green;
        image[index + 2] = red;
        image[index + 3] = 255;
    }
    return image;
}

std::vector<std::uint8_t> checkerboard(int width, int height, int block) {
    std::vector<std::uint8_t> image(static_cast<std::size_t>(width) *
                                    static_cast<std::size_t>(height) * 4, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::uint8_t value = ((x / block) + (y / block)) % 2 == 0 ? 255 : 0;
            const std::size_t index = (static_cast<std::size_t>(y) *
                                       static_cast<std::size_t>(width) +
                                       static_cast<std::size_t>(x)) * 4;
            image[index] = value;
            image[index + 1] = value;
            image[index + 2] = value;
            image[index + 3] = 255;
        }
    }
    return image;
}

std::vector<std::uint8_t> gradient(int width, int height) {
    std::vector<std::uint8_t> image(static_cast<std::size_t>(width) *
                                    static_cast<std::size_t>(height) * 4, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t index = (static_cast<std::size_t>(y) *
                                       static_cast<std::size_t>(width) +
                                       static_cast<std::size_t>(x)) * 4;
            image[index] = static_cast<std::uint8_t>(x * 4);
            image[index + 1] = static_cast<std::uint8_t>(y * 5);
            image[index + 2] = static_cast<std::uint8_t>((x + y) * 3);
            image[index + 3] = 255;
        }
    }
    return image;
}
} // namespace

int main() {
    using xen_obs::radar::CaptureStats;
    using xen_obs::radar::Roi;
    std::string error;

    // 1. 亮度均值与边缘能量：全黑、全白、棋盘格。
    {
        const auto black = solid(64, 48, 0, 0, 0);
        CaptureStats stats;
        check(xen_obs::radar::measure_bgra(black.data(), 64, 48, stats),
              "全黑图亮度测量应成功");
        check(stats.mean_luma == 0.0 && stats.edge_energy == 0.0,
              "全黑图亮度均值与边缘能量应为 0");
    }
    {
        const auto white = solid(64, 48, 255, 255, 255);
        CaptureStats stats;
        check(xen_obs::radar::measure_bgra(white.data(), 64, 48, stats),
              "全白图亮度测量应成功");
        check(std::fabs(stats.mean_luma - 255.0) < 0.05 && stats.edge_energy == 0.0,
              "全白图亮度接近 255 且边缘能量为 0");
    }
    {
        const auto board = checkerboard(64, 48, 8);
        CaptureStats stats;
        check(xen_obs::radar::measure_bgra(board.data(), 64, 48, stats),
              "棋盘格亮度测量应成功");
        check(stats.mean_luma > 120.0 && stats.mean_luma < 135.0,
              "8 像素棋盘格亮度均值应在 127.5 附近");
        check(stats.edge_energy > 20.0, "棋盘格边缘能量应明显大于 20");
    }
    {
        const auto image = solid(4, 4, 0, 0, 0);
        CaptureStats stats;
        check(!xen_obs::radar::measure_bgra(nullptr, 4, 4, stats),
              "空指针输入应返回失败");
        check(!xen_obs::radar::measure_bgra(image.data(), 0, 4, stats),
              "宽度为 0 应返回失败");
        check(!xen_obs::radar::measure_bgra(image.data(), 4, -1, stats),
              "负高度应返回失败");
    }

    // 2. 黑屏判定：阈值边界与正常画面。
    {
        check(xen_obs::radar::black_frame(CaptureStats{0.0, 0.0}), "全黑应判为黑屏");
        check(xen_obs::radar::black_frame(CaptureStats{7.99, 1.99}), "阈值内应判为黑屏");
        check(!xen_obs::radar::black_frame(CaptureStats{8.0, 0.0}), "亮度达到 8 不应判黑屏");
        check(!xen_obs::radar::black_frame(CaptureStats{0.0, 2.0}), "边缘达到 2 不应判黑屏");
        check(!xen_obs::radar::black_frame(CaptureStats{120.0, 40.0}), "正常画面不应判黑屏");
    }

    // 3. WIC JPEG：合成 BGRA 输出应以 SOI 开头、EOI 结尾；越界质量夹取或报错。
    {
        const auto image = gradient(64, 48);
        std::vector<std::uint8_t> jpeg;
        check(xen_obs::radar::encode_jpeg(image, 64, 48, 85, jpeg, error),
              "合成 BGRA 应编码为 JPEG");
        check(jpeg.size() > 4 && jpeg[0] == 0xFF && jpeg[1] == 0xD8,
              "JPEG 应以 0xFF 0xD8 开头");
        check(jpeg.size() > 4 && jpeg[jpeg.size() - 2] == 0xFF &&
                  jpeg[jpeg.size() - 1] == 0xD9,
              "JPEG 应以 0xFF 0xD9 结尾");
    }
    {
        const auto image = gradient(64, 48);
        std::vector<std::uint8_t> low;
        error.clear();
        const bool low_ok = xen_obs::radar::encode_jpeg(image, 64, 48, 0, low, error);
        check(low_ok ? (low.size() >= 2 && low[0] == 0xFF && low[1] == 0xD8) : !error.empty(),
              "质量 0 应夹取为合法 JPEG 或返回中文错误");
        std::vector<std::uint8_t> high;
        error.clear();
        const bool high_ok = xen_obs::radar::encode_jpeg(image, 64, 48, 1000, high, error);
        check(high_ok ? (high.size() >= 2 && high[0] == 0xFF && high[1] == 0xD8) : !error.empty(),
              "质量 1000 应夹取为合法 JPEG 或返回中文错误");
    }
    {
        std::vector<std::uint8_t> jpeg;
        error.clear();
        check(!xen_obs::radar::encode_jpeg({}, 64, 48, 85, jpeg, error) && !error.empty(),
              "空 BGRA 输入应失败并给出中文错误");
        error.clear();
        check(!xen_obs::radar::encode_jpeg(gradient(8, 8), 64, 48, 85, jpeg, error) &&
                  !error.empty(),
              "BGRA 数据长度不足应失败并给出中文错误");
    }

    // 4. 非法上传地址必须在联网前被拒绝。
    {
        const std::vector<std::uint8_t> jpeg{0xFF, 0xD8, 0xFF, 0xD9};
        std::string reply;
        error.clear();
        check(!xen_obs::radar::post_jpeg("https://127.0.0.1:5015", "", jpeg, 250, reply, error) &&
                  !error.empty(),
              "https 地址应被拒绝");
        error.clear();
        check(!xen_obs::radar::post_jpeg("http://127.0.0.1:5015/radar/frame", "", jpeg, 250,
                                         reply, error) && !error.empty(),
              "带路径的地址应被拒绝");
        error.clear();
        check(!xen_obs::radar::post_jpeg("", "", jpeg, 250, reply, error) && !error.empty(),
              "空地址应被拒绝");
        error.clear();
        check(!xen_obs::radar::post_jpeg("http://127.0.0.1:5015", "map=mirage", jpeg, 250,
                                         reply, error) && !error.empty(),
              "不以 ? 开头的查询参数应被拒绝");
    }

    // 5. GDI 抓屏：受限会话可能拿不到桌面，失败只打印跳过；成功才校验尺寸。
    {
        const Roi roi{0, 0, 64, 64};
        std::vector<std::uint8_t> desktop;
        int width = 0;
        int height = 0;
        error.clear();
        if (!xen_obs::radar::capture_bgra(roi, desktop, width, height, error)) {
            std::cout << "当前会话无法GDI抓屏，跳过：" << error << '\n';
        } else {
            check(width == 64 && height == 64, "GDI 抓帧尺寸应为 64x64");
            check(desktop.size() == static_cast<std::size_t>(64) * 64 * 4,
                  "GDI 抓帧 BGRA 长度应为 64*64*4");
        }
    }

    if (failures) {
        std::cerr << "obs_grenade_radar_tests：" << failures << " 项失败，共 " << checks
                  << " 项检查\n";
        return 1;
    }
    std::cout << "obs_grenade_radar_tests：共 " << checks << " 项检查全部通过\n";
    return 0;
}
