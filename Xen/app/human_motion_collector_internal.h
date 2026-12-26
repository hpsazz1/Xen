#ifndef APP_HUMAN_MOTION_COLLECTOR_INTERNAL_H
#define APP_HUMAN_MOTION_COLLECTOR_INTERNAL_H

#include "log/log.h"
#include "mouse/mouse.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace app::detail {

// 轻量持续人手鼠标轨迹采集器：运行在 App 主循环（不碰 240Hz 推理/控制热路径）。
// 仅采集未按自瞄键、未按鼠标按键时的纯人手自由移动轨迹，按静默间隔切分为独立 stroke，
// 追加写入 <程序目录>/cache/human-motion/strokes-YYYYMMDD.jsonl 供离线运动学拟合持续更新。
class HumanMotionCollector {
public:
    explicit HumanMotionCollector(std::filesystem::path output_dir)
        : output_dir_(std::move(output_dir)) {}

    void stop(const std::shared_ptr<IMouseController>& device) noexcept {
        flush_stroke_if_valid();
        if (subscribed_ && device) {
            (void)device->set_input_report_subscription(false);
        }
        subscribed_ = false;
        cursor_ = {};
        reset_stroke();
    }

    void poll(const std::shared_ptr<IMouseController>& device,
              bool allow_collect,
              bool aim_lock_active) noexcept {
        if (!device || !allow_collect || device->status() != MouseStatus::READY) {
            if (subscribed_) stop(device);
            return;
        }
        if (!subscribed_) {
            if (!device->set_input_report_subscription(true)) return;
            subscribed_ = true;
            cursor_ = {};
            reset_stroke();
        }
        for (int round = 0; round < 8; ++round) {
            InputReportBatch batch;
            if (!device->read_input_reports(cursor_, batch)) break;
            if (batch.gap) {
                flush_stroke_if_valid();
                reset_stroke();
            }
            if (batch.count == 0) break;
            for (std::size_t i = 0; i < batch.count; ++i) {
                consume_event(batch.events[i], aim_lock_active);
            }
            if (batch.count < batch.events.size()) break;
        }
        // 超过 120ms 无新移动自动截断落盘，保证轨迹及时入库。
        if (!samples_.empty() && last_event_ns_ > 0) {
            const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now_ns - last_event_ns_ > kIdleSplitNs) {
                flush_stroke_if_valid();
                reset_stroke();
            }
        }
    }

    std::uint64_t saved_strokes() const noexcept { return saved_strokes_; }

private:
    struct Sample {
        std::int64_t dt_us = 0;
        int dx = 0;
        int dy = 0;
    };

    static constexpr std::int64_t kIdleSplitNs = 120000000; // 120ms
    static constexpr std::size_t kMinSamples = 8;
    static constexpr std::size_t kMaxSamples = 2048;
    static constexpr double kMinTotalCounts = 25.0;
    static constexpr double kMinDurationMs = 35.0;
    static constexpr double kMaxDurationMs = 1500.0;
    static constexpr std::uintmax_t kDailyMaxBytes = 128u * 1024u * 1024u; // 128 MiB/日

    void consume_event(const InputReportEvent& ev, bool aim_lock_active) noexcept {
        // 只采集纯人手自由移动（无按键、未触发自瞄、有效状态且单包位移未异常跳变）。
        const bool pure_human =
            !aim_lock_active &&
            ev.state_valid &&
            ev.mouse_buttons == 0 &&
            std::abs(ev.raw_x) <= 120 &&
            std::abs(ev.raw_y) <= 120;
        if (!pure_human) {
            flush_stroke_if_valid();
            reset_stroke();
            return;
        }
        if (ev.raw_x == 0 && ev.raw_y == 0) return;

        if (!samples_.empty() && last_event_ns_ > 0 &&
            (ev.received_at_steady_ns < last_event_ns_ ||
             ev.received_at_steady_ns - last_event_ns_ > kIdleSplitNs)) {
            flush_stroke_if_valid();
            reset_stroke();
        }
        if (samples_.size() >= kMaxSamples) {
            flush_stroke_if_valid();
            reset_stroke();
        }
        const std::int64_t dt_us = samples_.empty()
            ? 0
            : std::max<std::int64_t>(0, (ev.received_at_steady_ns - last_event_ns_) / 1000);
        if (samples_.empty()) first_event_ns_ = ev.received_at_steady_ns;
        last_event_ns_ = ev.received_at_steady_ns;
        total_counts_ += std::hypot(static_cast<double>(ev.raw_x), static_cast<double>(ev.raw_y));
        net_x_ += ev.raw_x;
        net_y_ += ev.raw_y;
        samples_.push_back({dt_us, ev.raw_x, ev.raw_y});
    }

    void reset_stroke() noexcept {
        samples_.clear();
        first_event_ns_ = 0;
        last_event_ns_ = 0;
        total_counts_ = 0.0;
        net_x_ = 0;
        net_y_ = 0;
    }

    void flush_stroke_if_valid() noexcept {
        if (samples_.size() < kMinSamples || total_counts_ < kMinTotalCounts) return;
        const double duration_ms =
            static_cast<double>(std::max<std::int64_t>(0, last_event_ns_ - first_event_ns_)) / 1e6;
        if (duration_ms < kMinDurationMs || duration_ms > kMaxDurationMs) return;
        try {
            std::error_code ec;
            std::filesystem::create_directories(output_dir_, ec);
            if (ec) return;

            const auto now_sys = std::chrono::system_clock::now();
            const std::time_t now_t = std::chrono::system_clock::to_time_t(now_sys);
            std::tm local_tm{};
            localtime_s(&local_tm, &now_t);
            char date_buf[16]{};
            std::strftime(date_buf, sizeof(date_buf), "%Y%m%d", &local_tm);
            const auto file_path = output_dir_ / (std::string("strokes-") + date_buf + ".jsonl");

            const auto cur_size = std::filesystem::exists(file_path, ec)
                ? std::filesystem::file_size(file_path, ec) : 0;
            if (!ec && cur_size >= kDailyMaxBytes) return;

            const double net_counts = std::hypot(static_cast<double>(net_x_), static_cast<double>(net_y_));
            std::ostringstream oss;
            oss << "{\"ts\":" << static_cast<long long>(now_t)
                << ",\"dur_ms\":" << duration_ms
                << ",\"total\":" << total_counts_
                << ",\"net\":" << net_counts
                << ",\"n\":" << samples_.size()
                << ",\"s\":[";
            for (std::size_t i = 0; i < samples_.size(); ++i) {
                if (i != 0) oss << ',';
                oss << '[' << samples_[i].dt_us << ',' << samples_[i].dx << ',' << samples_[i].dy << ']';
            }
            oss << "]}\n";
            std::ofstream out(file_path, std::ios::binary | std::ios::app);
            if (out.is_open()) {
                out << oss.str();
                ++saved_strokes_;
                if (saved_strokes_ == 1 || (saved_strokes_ % 50) == 0) {
                    const auto u8 = file_path.u8string();
                    const std::string path_utf8(
                        reinterpret_cast<const char*>(u8.data()), u8.size());
                    LOG_INFO("app", "人手鼠标轨迹持续采集已累计 {} 条: {}",
                             saved_strokes_, path_utf8);
                }
            }
        } catch (...) {
        }
    }

    std::filesystem::path output_dir_;
    bool subscribed_ = false;
    InputReportCursor cursor_{};
    std::vector<Sample> samples_;
    std::int64_t first_event_ns_ = 0;
    std::int64_t last_event_ns_ = 0;
    double total_counts_ = 0.0;
    int net_x_ = 0;
    int net_y_ = 0;
    std::uint64_t saved_strokes_ = 0;
};

} // namespace app::detail

#endif // APP_HUMAN_MOTION_COLLECTOR_INTERNAL_H
