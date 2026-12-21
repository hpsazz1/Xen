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
        xen_obs::radar::RadarUploader uploader;
        error.clear();
        check(!uploader.post_jpeg("https://127.0.0.1:5015", "", jpeg, 250, reply, error) &&
                  !error.empty(),
              "长连接复用器应拒绝 https 地址");
        uploader.reset();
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

    // 6. 有界恢复状态机：黑帧/失败不入上传，退避有界，正常帧自动恢复。
    {
        using xen_obs::radar::AttemptOutcome;
        using xen_obs::radar::RadarLoopAction;
        using xen_obs::radar::RecoveryPolicy;
        using xen_obs::radar::RecoveryState;

        check(xen_obs::radar::attempt_outcome(false, true) == AttemptOutcome::black_frame,
              "黑帧结果应分类为 black_frame，不能算上传成功或普通失败");
        check(xen_obs::radar::attempt_outcome(false, false) == AttemptOutcome::failure,
              "非黑失败应分类为 failure");
        check(xen_obs::radar::attempt_outcome(true, false) == AttemptOutcome::success,
              "上传成功应分类为 success");
        check(xen_obs::radar::black_frame(CaptureStats{0.0, 0.0}),
              "恢复状态机不能放宽黑屏阈值");

        // 初始允许尝试；正常帧不暂停、不产生日志。
        RecoveryState healthy;
        check(healthy.ready(0), "初始状态应允许抓帧");
        const auto normal = healthy.on_attempt(AttemptOutcome::success, 100);
        check(!normal.paused && !normal.log_failure && !normal.log_recovered,
              "正常帧行为应保持不变，不暂停、不刷日志");
        check(healthy.ready(100), "正常帧后保持可抓帧");

        // 黑帧进入退避：首 1s、后续 2s/4s，上限 4s；故障段只记一次日志。
        RecoveryState recovery;
        const auto black1 = recovery.on_attempt(AttemptOutcome::black_frame, 1000);
        check(black1.paused && black1.log_failure && !black1.log_recovered,
              "首次黑帧应暂停并记录一次日志");
        check(black1.backoff_ms == 1000, "首次黑帧退避应为 1 秒");
        check(!recovery.ready(1000) && !recovery.ready(1999) && recovery.ready(2000),
              "黑帧后 1 秒内不得尝试，满 1 秒才允许重试");

        const auto black2 = recovery.on_attempt(AttemptOutcome::black_frame, 2000);
        check(black2.paused && !black2.log_failure, "连续黑帧不应重复记录日志");
        check(black2.backoff_ms == 2000, "连续黑帧退避应倍增到 2 秒");
        check(!recovery.ready(3999) && recovery.ready(4000), "2 秒退避边界应准确");

        const auto black3 = recovery.on_attempt(AttemptOutcome::black_frame, 4000);
        check(black3.paused && !black3.log_failure && black3.backoff_ms == 4000,
              "第三次黑帧退避应达到 4 秒上限且不刷日志");
        bool never_spam = true;
        std::int64_t now = 4000;
        for (int index = 0; index < 50; ++index) {
            now += recovery.backoff_ms();
            const auto repeated = recovery.on_attempt(AttemptOutcome::black_frame, now);
            if (repeated.log_failure || !repeated.paused || repeated.backoff_ms != 4000)
                never_spam = false;
        }
        check(never_spam, "连续黑帧不应杀死恢复状态，也不应刷日志");
        check(recovery.ready(now + 4000), "连续黑帧后仍应在 4 秒退避后重试");

        // 随后正常帧自动恢复上传：记录一次恢复日志，退避清零。
        const auto recovered = recovery.on_attempt(AttemptOutcome::success, now + 4000);
        check(!recovered.paused && recovered.log_recovered && !recovered.log_failure,
              "正常帧到达后应自动恢复并记录一次恢复日志");
        check(recovered.backoff_ms == 0 && recovery.ready(now + 4000),
              "恢复后应立即允许正常抓帧");
        const auto normal_again = recovery.on_attempt(AttemptOutcome::success, now + 4001);
        check(!normal_again.paused && !normal_again.log_recovered && !normal_again.log_failure,
              "恢复后的正常帧不应重复产生状态日志");

        // 上传失败与黑帧共用同一有界退避，同样只记一次故障日志。
        RecoveryState upload;
        const auto fail1 = upload.on_attempt(AttemptOutcome::failure, 0);
        check(fail1.paused && fail1.log_failure && fail1.backoff_ms == 1000,
              "上传失败应进入 1 秒退避");
        const auto fail2 = upload.on_attempt(AttemptOutcome::failure, 1000);
        check(fail2.paused && !fail2.log_failure && fail2.backoff_ms == 2000,
              "上传失败重试应退避到 2 秒且不刷日志");
        check(upload.ready(3000) && !upload.ready(2999), "上传失败重试受退避边界约束");

        // 转场仅短暂变暗。冻结期仍等号位时，在购买菜单遮挡前再看一次。
        RecoveryState transition;
        transition.on_attempt(AttemptOutcome::black_frame, 1000);
        check(!transition.ready(1199, true) && transition.ready(1200, true),
              "等待号位时首个黑帧应在 200 毫秒后允许一次提前抓帧");
        check(!transition.ready(1200, false) && !transition.ready(1999, false),
              "冻结期结束或失联后不能提前重试");
        const auto lit = transition.on_attempt(AttemptOutcome::success, 1210);
        check(lit.log_recovered && !lit.paused && transition.ready(1210),
              "转场结束的有效帧应立即恢复上传");
        transition.on_attempt(AttemptOutcome::black_frame, 1500);
        check(transition.ready(1700, true), "恢复后的新转场应重新允许提前抓帧");
        const auto dark = transition.on_attempt(AttemptOutcome::black_frame, 1710);
        check(dark.paused && !dark.log_failure && !dark.log_recovered &&
              !transition.ready(2499, true) && transition.ready(2500, true),
              "提前抓帧仍黑时不刷日志，不提前或推迟原定的一秒重试");
        const auto persistent = transition.on_attempt(AttemptOutcome::black_frame, 2500);
        check(persistent.backoff_ms == 2000 && !transition.ready(4499, true) &&
              transition.ready(4500, true), "持续黑屏仍按原节奏倍增，不重复提前抓帧");
        transition.reset();
        transition.on_attempt(AttemptOutcome::failure, 5000);
        check(!transition.ready(5999, true) && transition.ready(6000, true),
              "网络与抓帧错误不得借冻结期缩短等待");
        transition.on_attempt(AttemptOutcome::black_frame, 6000);
        check(!transition.ready(7999, true), "网络失败后黑屏不得开启提前抓帧");
        transition.reset();
        transition.on_attempt(AttemptOutcome::black_frame, 8000);
        const auto failed_upload = transition.on_attempt(AttemptOutcome::failure, 8210);
        check(!failed_upload.log_failure && failed_upload.backoff_ms == 1000 &&
              !transition.ready(9209, true) && transition.ready(9210, true),
              "提前抓帧时上传失败应从该次失败起完整退避一秒");
        transition.reset();
        transition.on_attempt(AttemptOutcome::black_frame, 10000);
        transition.reset();
        check(transition.ready(10001, true) && !transition.paused(),
              "设置关闭应清除黑帧提前重试记录");
        transition.on_attempt(AttemptOutcome::black_frame, 11000);
        check(transition.ready(11950, true), "冻结期请求晚到仍允许本次复查");
        const auto slow_black = transition.on_attempt(AttemptOutcome::black_frame, 11950, 12010);
        check(slow_black.paused && slow_black.backoff_ms == 0 && transition.ready(12010) &&
              transition.retry_at_ms() == 12000 && transition.backoff_ms() == 1000,
              "提前复查返回时已过常规期限，不应额外等两秒或产生负等待");
        const auto regular = transition.on_attempt(AttemptOutcome::black_frame, 12010, 12013);
        check(regular.backoff_ms == 2000 && transition.retry_at_ms() == 14013,
              "跨期复查后的常规失败仍从返回时刻起按两秒退避");
        transition.reset();
        transition.on_attempt(AttemptOutcome::black_frame, 15000);
        const auto slow_failure = transition.on_attempt(AttemptOutcome::failure, 15950, 16100);
        check(!slow_failure.log_failure && slow_failure.backoff_ms == 1000 &&
              !transition.ready(17099, true) && transition.ready(17100, true),
              "提前上传跨过原期限后报错，从返回时刻起仍只等待一秒");
        transition.reset();
        transition.on_attempt(AttemptOutcome::black_frame, 18000);
        const auto at_deadline = transition.on_attempt(AttemptOutcome::failure, 19000, 19005);
        check(at_deadline.backoff_ms == 2000 && transition.retry_at_ms() == 21005,
              "恰在原期限开始属于常规重试");

        // 非法退避参数应被夹取，避免无界等待或立即重试。
        RecoveryState custom(RecoveryPolicy{0, 0});
        const auto custom_update = custom.on_attempt(AttemptOutcome::failure, 10);
        check(custom_update.backoff_ms == 1, "非法退避参数应夹取为至少 1 毫秒");
        const auto capped = custom.on_attempt(AttemptOutcome::failure, 11);
        check(capped.backoff_ms == 1, "最大退避不得小于首次退避");

        // 冻结期等三票时加密采样，确认、失联、退到后台后恢复原节拍。
        using xen_obs::radar::capture_interval_ms;
        check(capture_interval_ms(true,false,1000,1400,300)==33,"有效等待窗口按 33 毫秒调度");
        check(capture_interval_ms(true,false,1400,1400,300)==80,"冻结状态过期不维持高频");
        check(capture_interval_ms(true,false,1000,0,300)==80,"已确认恢复普通游戏间隔");
        check(capture_interval_ms(true,true,1000,1400,300)==14,"走位或身法保留快速间隔");
        check(capture_interval_ms(false,false,1000,1400,300)==300,"仅菜单时保留配置节拍");
        check(capture_interval_ms(false,true,1000,1400,25)==100,"仅菜单时保留下限");
        // 设置关闭：不抓帧、不重试；停止请求：线程可退出；正常触发与原有调度一致。
        check(xen_obs::radar::radar_loop_action(false, false, true, true) ==
                  RadarLoopAction::disabled,
              "设置关闭后即使有触发也不得抓帧/重试");
        check(xen_obs::radar::radar_loop_action(true, true, true, true) ==
                  RadarLoopAction::exit,
              "插件停止请求应使雷达线程正常退出");
        check(xen_obs::radar::radar_loop_action(false, true, false, true) ==
                  RadarLoopAction::idle,
              "无触发时不抓帧，与原有行为一致");
        check(xen_obs::radar::radar_loop_action(false, true, true, false) ==
                  RadarLoopAction::idle,
              "退避期内即使有触发也不抓帧");
        check(xen_obs::radar::radar_loop_action(false, true, true, true) ==
                  RadarLoopAction::capture,
              "正常触发且退避结束应抓帧上传");

        // 模拟线程循环：禁用设置后清空退避并停止抓帧，插件停止时退出线程。
        RecoveryState loop_state;
        loop_state.on_attempt(AttemptOutcome::black_frame, 0);
        check(!loop_state.ready(500), "模拟循环前应处于黑帧退避");
        check(xen_obs::radar::radar_loop_action(false, false, true, loop_state.ready(500)) ==
                  RadarLoopAction::disabled,
              "禁用后循环应进入 disabled 分支");
        loop_state.reset();
        check(loop_state.ready(500) && !loop_state.paused(),
              "禁用后应清空退避，重新开启立即可用");
        check(xen_obs::radar::radar_loop_action(true, false, false, loop_state.ready(500)) ==
                  RadarLoopAction::exit,
              "禁用状态下插件停止仍应退出线程");
    }

    if (failures) {
        std::cerr << "obs_grenade_radar_tests：" << failures << " 项失败，共 " << checks
                  << " 项检查\n";
        return 1;
    }
    std::cout << "obs_grenade_radar_tests：共 " << checks << " 项检查全部通过\n";
    return 0;
}
