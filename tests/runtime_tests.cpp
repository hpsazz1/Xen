#include "runtime/runtime_internal.h"
#include "runtime/statistics_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <chrono>
#include <deque>
#include <iostream>
#include <memory>
#include <limits>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

namespace {

int failures = 0;

struct ReleaseProbe {
    explicit ReleaseProbe(int* counter) : released(counter) {}
    ReleaseProbe(const ReleaseProbe&) = delete;
    ReleaseProbe& operator=(const ReleaseProbe&) = delete;
    int* released = nullptr;
    ~ReleaseProbe() {
        if (released) ++*released;
    }
};

class MalformedFrameCapture final : public ICapture {
public:
    bool open() noexcept override {
        status_ = CaptureStatus::READY;
        return true;
    }

    CaptureStatus grab(CapturedFrame& frame) noexcept override {
        frame.storage = CapturedFrameStorage::CPU_BGR;
        frame.bgr.release();
        frame.width = 2;
        frame.height = 2;
        frame.timing.sequence = 1;
        status_ = CaptureStatus::FRAME;
        return status_;
    }

    void close() noexcept override {
        status_ = CaptureStatus::CLOSED;
    }

    CaptureStatus status() const noexcept override {
        return status_;
    }

    std::string last_error() const override {
        return {};
    }

private:
    CaptureStatus status_ = CaptureStatus::CLOSED;
};

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

void test_successful_latency_window_survives_failures() {
    runtime::detail::PipelineLatencyWindow window;
    window.reset(3);
    PipelineProfile profile;
    profile.detector.status = DetectionStatus::SUCCESS;
    profile.mouse_backend_completion_timing_valid = true;
    const auto observe = [&](double value, AimStatus aim = AimStatus::SUCCESS,
                             MouseStatus mouse = MouseStatus::READY, bool sent = true) {
        profile.total_ms = value;
        profile.capture_to_mouse_backend_completion_ms = value + 1.0;
        window.observe(profile, aim, mouse, sent);
    };
    observe(30); observe(10); observe(20);
    expect(window.pipeline().count == 3 && window.pipeline().p50 == 20 &&
               std::abs(window.pipeline().p95 - 29.0) < 1e-9,
           "成功滑窗保持既有排序与线性插值定义");
    profile.detector.status = DetectionStatus::INFERENCE_FAILED;
    for (int i = 0; i < 8; ++i) observe(0);
    profile.detector.status = DetectionStatus::SUCCESS;
    observe(1000, AimStatus::NOT_RUN);
    observe(1000, AimStatus::SUCCESS, MouseStatus::SEND_FAILED);
    expect(window.pipeline().count == 3 && window.pipeline().p50 == 20 &&
               std::abs(window.pipeline().p95 - 29.0) < 1e-9 &&
               window.control().last == 21 && window.control().p50 == 21,
           "检测、Aim失败或已发送但设备异常都不进入成功窗口，连续失败不能挤走成功样本");
    // 合法空检测仍是 SUCCESS；没有物理发送时 Mouse CLOSED 不构成失败。
    profile.mouse_backend_completion_timing_valid = false;
    observe(40, AimStatus::SUCCESS, MouseStatus::CLOSED, false);
    expect(window.pipeline().count == 3 && window.pipeline().p50 == 20 &&
               std::abs(window.pipeline().p95 - 38.0) < 1e-9 &&
               window.control().count == 3 && window.control().last == 21,
           "合法空检测成功占一个窗口位置，未发送帧不伪造控制完成样本");
    window.reset(3);
    expect(window.pipeline().count == 0 && window.pipeline().p95 == 0 &&
               window.control().count == 0,
           "新Runtime会话不继承旧会话成功窗口");
}

void test_latency_window_matches_full_sort() {
    runtime::detail::PipelineLatencyWindow window;
    std::deque<double> pipeline, control;
    std::uint32_t random = 0x13579bdfU;
    const auto equal = [](const auto& actual, const std::deque<double>& values) {
        if (values.empty()) return actual.count == 0 && actual.last == 0 &&
            actual.p50 == 0 && actual.p95 == 0;
        std::vector<double> sorted(values.begin(), values.end());
        std::sort(sorted.begin(), sorted.end());
        const auto percentile = [&](double q) {
            const double position = (sorted.size() - 1) * q;
            const auto lower = static_cast<std::size_t>(std::floor(position));
            const auto upper = static_cast<std::size_t>(std::ceil(position));
            const double fraction = position - lower;
            return sorted[lower] * (1.0 - fraction) + sorted[upper] * fraction;
        };
        return actual.count == values.size() && actual.last == values.back() &&
            actual.p50 == percentile(0.5) && actual.p95 == percentile(0.95);
    };
    const auto append = [](std::deque<double>& values, double value, std::size_t capacity) {
        values.push_back(value);
        if (values.size() > capacity) values.pop_front();
    };
    // 同一实例反复缩放/重置；重复值淘汰、两通道不同步和失败均逐步核对。
    for (const std::size_t requested : {0U, 1U, 2U, 3U, 64U, 256U, 4096U, 3U}) {
        window.reset(requested);
        pipeline.clear(); control.clear();
        const auto capacity = std::max<std::size_t>(1, requested);
        expect(equal(window.pipeline(), pipeline) && equal(window.control(), control),
               "重置必须同时清空两路历史和摘要");
        for (int i = 0; i < 10000; ++i) {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            PipelineProfile profile;
            profile.total_ms = i < 100 ? 7.0 : (i < 1000 ? i / 8.0 : (random % 100000) / 1000.0);
            profile.capture_to_mouse_backend_completion_ms = (random % 31) / 4.0;
            profile.mouse_backend_completion_timing_valid = i % 3 != 0;
            profile.detector.status = i % 13 == 0 ? DetectionStatus::INFERENCE_FAILED : DetectionStatus::SUCCESS;
            const auto aim = i % 17 == 0 ? AimStatus::NOT_RUN : AimStatus::SUCCESS;
            const auto mouse = i % 11 == 0 ? MouseStatus::SEND_FAILED : MouseStatus::READY;
            const bool sent = i % 7 != 0;
            if (profile.detector.status == DetectionStatus::SUCCESS && aim == AimStatus::SUCCESS &&
                (!sent || mouse == MouseStatus::READY)) {
                append(pipeline, profile.total_ms, capacity);
                if (profile.mouse_backend_completion_timing_valid)
                    append(control, profile.capture_to_mouse_backend_completion_ms, capacity);
            }
            window.observe(profile, aim, mouse, sent);
            if (!equal(window.pipeline(), pipeline) || !equal(window.control(), control)) {
                expect(false, "增量窗口每次成功/失败更新都必须等价于独立完整排序");
                return;
            }
        }
    }
}

void publish(runtime::detail::LatestFrameQueue& queue,
             std::uint64_t sequence,
             unsigned char marker) {
    auto slot = queue.acquire_write();
    expect(slot != nullptr, "三槽队列应提供可写槽");
    if (!slot) return;
    slot->bgr.create(2, 2, CV_8UC3);
    slot->bgr.setTo(cv::Scalar(marker, marker, marker));
    slot->storage = CapturedFrameStorage::CPU_BGR;
    slot->width = 2;
    slot->height = 2;
    slot->timing.sequence = sequence;
    slot->timing.captured_at = std::chrono::steady_clock::now();
    expect(queue.publish(slot) ==
               runtime::detail::FramePublishResult::PUBLISHED,
           "合法 CPU 帧应显式报告发布成功");
}

void test_auto_stop_permits_follow_actual_aim_selection() {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 3;
    config.acquisition_range_percent = 50.0f;
    config.body_aim_height_ratio = 0.5f;
    config.deadzone_pixels = 100.0f;
    Aim aim(config);
    AimFrame frame;
    frame.roi_width = frame.roi_height = 320;
    frame.control_center_x = frame.control_center_y = 160;
    frame.observation_epoch = 1;
    frame.lock_active = false;
    const auto start = Clock::time_point{1s};
    FrameTiming timing;
    timing.source_time_timing_valid = true;
    timing.source_clock_uncertainty_ms = 1.0;
    auto process = [&](Detection detection) {
        ++frame.sequence;
        frame.captured_at = start + frame.sequence * 16ms;
        frame.control_at = frame.captured_at + 1ms;
        frame.detections = {detection};
        timing.source_time_at = frame.captured_at;
        timing.sequence = frame.sequence;
        const auto result = aim.process(frame);
        if (result.has_command)
            expect(aim.record_backend_completed_command(result.command.sequence, frame.control_at, 0, 0),
                "实际Aim测试仅回送零输出，不连接物理设备");
        return result;
    };
    AimResult selected;
    for (int step = 0; step < 6; ++step) selected = process({140, 130, 180, 190, 0.95f, 0});
    expect(selected.status == AimStatus::SUCCESS && selected.has_target && !selected.has_command && !frame.lock_active,
        "真实Aim先确认有效居中目标，即使不锁定且没有鼠标命令仍须有目标");
    const auto admitted = runtime::detail::auto_stop_target_permits(frame, selected, config, timing, frame.control_at);
    expect(admitted.admission_until > frame.control_at && admitted.tracking_until > frame.control_at,
        "当前选中目标有效时急停许可不依赖Aim命令或lock_active");
    auto invalid_selected = selected;
    invalid_selected.status = AimStatus::INVALID_INPUT;
    const auto invalid = runtime::detail::auto_stop_target_permits(
        frame, invalid_selected, config, timing, frame.control_at);
    expect(invalid.admission_until == Clock::time_point{} && invalid.tracking_until == Clock::time_point{} &&
               invalid.reason == AutoStopBlockReason::NO_TARGET,
        "Aim状态无效时残留has_target字段不得续期急停许可");
    const auto expired = runtime::detail::auto_stop_target_permits(
        frame, selected, config, timing, timing.source_time_at + 50ms);
    expect(expired.admission_until == Clock::time_point{} && expired.tracking_until == Clock::time_point{} &&
               expired.reason == AutoStopBlockReason::TARGET_STALE,
        "有效选中目标仍须服从原始源期限，调用helper不能重新起算TTL");
    const auto old_track = selected.target.track_id;
    bool observed_lost = false;
    for (int step = 0; step < 16; ++step) {
        selected = process({285, 130, 315, 190, 0.99f, 0});
        if (selected.has_target) continue;
        observed_lost = true;
        expect(!frame.detections.empty() && frame.detections.front().confidence >= config.high_confidence,
            "丢失回归仍保留域外高置信人物原始框，不能用空检测替代");
        const auto lost = runtime::detail::auto_stop_target_permits(frame, selected, config, timing, frame.control_at);
        expect(lost.admission_until == Clock::time_point{} && lost.tracking_until == Clock::time_point{} &&
                   lost.reason == AutoStopBlockReason::NO_TARGET,
            "实际Aim无选中目标时残留域外人物框不得维持准入或跟踪期限");
    }
    expect(observed_lost, "原目标消失后实际Aim必须进入无目标状态");
    for (int step = 0; step < 6; ++step) selected = process({145, 130, 185, 190, 0.95f, 0});
    const auto recovered = runtime::detail::auto_stop_target_permits(frame, selected, config, timing, frame.control_at);
    expect(selected.status == AimStatus::SUCCESS && selected.has_target && selected.target.track_id != old_track &&
               !selected.has_command && recovered.admission_until > frame.control_at && recovered.tracking_until > frame.control_at,
        "真实新目标恢复后无需鼠标命令即可重新建立两种许可");
    for (int step = 1; step <= 8; ++step)
        selected = process({145.0f + step * 4, 130, 185.0f + step * 4, 190, 0.95f, 0});
    const auto outside = runtime::detail::auto_stop_target_permits(frame, selected, config, timing, frame.control_at);
    expect(selected.status == AimStatus::SUCCESS && selected.has_target,
        "准星离框对照须仍由实际Aim选中范围内目标");
    expect(outside.admission_until == Clock::time_point{} && outside.tracking_until > frame.control_at &&
               outside.reason == AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET,
        "准星离开当前有效目标只撤销首次准入，仍保留跟踪期限");
}

void test_locked_target_starts_braking_before_crosshair_entry() {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    Aim aim(config);
    AimFrame frame;
    frame.roi_width = frame.roi_height = 320;
    frame.control_center_x = frame.control_center_y = 160;
    frame.observation_epoch = 1;
    frame.lock_active = true;
    frame.detections = {{172, 120, 212, 220, .95f, 0}};
    AimResult selected;
    for (int index = 0; index < 3; ++index) {
        frame.sequence = index + 1;
        frame.captured_at = Clock::time_point{1s} + index * 4ms;
        frame.control_at = frame.captured_at + 1ms;
        selected = aim.process(frame);
        if (selected.has_command)
            expect(aim.record_backend_completed_command(frame.sequence, frame.control_at, 0, 0),
                "提前制动回归只反馈零输出，不访问设备");
    }
    FrameTiming timing;
    timing.source_time_timing_valid = true;
    timing.source_clock_uncertainty_ms = 1;
    timing.source_time_at = frame.captured_at;
    const auto permits = [&](const AimResult& value) {
        return runtime::detail::auto_stop_target_permits(frame, value, config, timing, frame.control_at);
    };
    expect(selected.has_target && !selected.target.predicted && selected.range_allows_control &&
               selected.target.state == TrackState::CONFIRMED,
        "提前制动须先由真实Aim确认当前有效范围内的目标");
    expect(permits(selected).admission_until > frame.control_at,
        "已持Aim锁定真实目标时应在准星入框前开始制动，不能等追入框后才起计");
    auto medium_far = selected;
    medium_far.target.x1 = 195.0f;
    medium_far.target.x2 = 235.0f;
    expect(permits(medium_far).admission_until == Clock::time_point{},
        "准星距离目标框 35px 外时不得提前锁死方向键");
    auto far_target = selected;
    far_target.target.x1 += 100.0f;
    far_target.target.x2 += 100.0f;
    expect(permits(far_target).admission_until == Clock::time_point{},
        "准星远离目标框时不得仅因目标仍在获取范围就提前制动");
    frame.lock_active = false;
    expect(permits(selected).admission_until == Clock::time_point{},
        "未持Aim键仍保留原准星入框准入，单纯看见人物不提前制动");
    frame.lock_active = true;
    for (int invalid = 0; invalid < 5; ++invalid) {
        auto rejected = selected;
        if (invalid == 0) rejected.target.predicted = true;
        if (invalid == 1) rejected.range_allows_control = false;
        if (invalid == 2) rejected.target.state = TrackState::TENTATIVE;
        if (invalid == 3) rejected.target.confidence = config.high_confidence * .5f;
        if (invalid == 4) rejected.target.confidence = std::numeric_limits<float>::quiet_NaN();
        expect(permits(rejected).admission_until == Clock::time_point{},
            "滑行、域外、未确认或低置信目标不能取得提前制动资格");
    }
    timing.source_time_at = frame.control_at - 50ms;
    expect(permits(selected).admission_until == Clock::time_point{},
        "提前制动仍须服从原帧50ms有效期");
}

void test_close_target_auto_stop_admission_keeps_crosshair_gate() {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.16f;
    config.body_aim_range_percent = 50.0f;
    const auto check = [&](Detection detection, bool contains_crosshair) {
        Aim aim(config);
        AimFrame frame;
        frame.roi_width = frame.roi_height = 320;
        frame.control_center_x = frame.control_center_y = 160;
        frame.observation_epoch = 1;
        frame.lock_active = false;
        frame.detections = {detection};
        AimResult selected;
        // 重复真实检测框确认轨迹，属于离线合成连续输入，不是原现场连续帧。
        for (int index = 0; index < 2; ++index) {
            frame.sequence = index + 1;
            frame.captured_at = Clock::time_point{1s} + index * 10ms;
            frame.control_at = frame.captured_at + 1ms;
            selected = aim.process(frame);
        }
        FrameTiming timing;
        timing.source_time_timing_valid = true;
        timing.source_clock_uncertainty_ms = 1.0;
        timing.source_time_at = frame.captured_at;
        timing.sequence = frame.sequence;
        const auto permits = runtime::detail::auto_stop_target_permits(
            frame, selected, config, timing, frame.control_at);
        // lock_active=false仍计算候选命令；物理发送由Runtime另行门禁，不能要求has_command=false。
        expect(selected.status == AimStatus::SUCCESS && selected.has_target && !frame.lock_active,
            "未持Aim键时真实Aim仍须获取近距目标，急停许可不应依赖锁定状态");
        expect(permits.tracking_until > frame.control_at,
            "近距框与FOV相交后应建立有效目标保持期限");
        if (contains_crosshair) {
            expect(permits.admission_until > frame.control_at && permits.reason == AutoStopBlockReason::NONE,
                "1074单框覆盖准星，不能因高位瞄点出圈阻止首次急停准入");
        } else {
            expect(permits.admission_until == Clock::time_point{} &&
                       permits.reason == AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET,
                "1301完整帧只与FOV相交但不含准星，仍不得取得首次急停准入");
        }
    };
    // 1074完整帧另有圈内候选，此处仅隔离覆盖准星的大框。
    check({134.25f, 0.0f, 320.0f, 191.25f, 0.361572265625f, 2}, true);
    // 1301完整检测帧仅此身体框。
    check({0.0f, 0.0f, 114.0f, 281.0f, 0.3740234375f, 2}, false);
}

void test_processed_frame_timing_evidence_preserves_raw_identity() {
    using Clock = std::chrono::steady_clock;
    const auto at = [](std::int64_t ns) {
        return Clock::time_point(std::chrono::duration_cast<Clock::duration>(
            std::chrono::nanoseconds(ns)));
    };
    FrameTiming timing;
    timing.sequence = 41;
    timing.source_sequence = 9007199254740993ULL;
    timing.source_sequence_valid = false;
    timing.source_timecode = 0;
    timing.source_timecode_valid = true;
    timing.source_timestamp = 17900000000000001LL;
    timing.source_timestamp_valid = true;
    timing.source_time_timing_valid = true;
    timing.source_time_at = at(9007199254741000LL);
    timing.captured_at = at(9007199255741000LL);
    AimFrame aim_frame;
    aim_frame.sequence = timing.sequence;
    aim_frame.captured_at = timing.source_time_at;
    aim_frame.control_at = at(9007199257741000LL);
    const auto first = runtime::detail::make_frame_timing_evidence(
        timing, aim_frame, true);
    timing.source_timestamp += 1;
    timing.captured_at += std::chrono::milliseconds(4);
    const auto second = runtime::detail::make_frame_timing_evidence(
        timing, AimFrame{}, false);
    expect(first.source_timestamp == 17900000000000001LL &&
               second.source_timestamp == first.source_timestamp + 1 &&
               first.source_timestamp_valid && second.source_timestamp_valid,
           "已处理帧必须保留自己的原始timestamp，后帧不能覆盖或经double舍入");
    expect(first.source_sequence == 9007199254740993ULL &&
               !first.source_sequence_valid && first.source_timecode == 0 &&
               first.source_timecode_valid,
           "源序号无效不能补本地sequence；合法零timecode仍保留有效");
    expect(first.source_steady_valid && first.capture_steady_valid &&
               first.observation_steady_valid && first.control_steady_valid &&
               first.source_steady_ns == 9007199254741000LL &&
               first.capture_steady_ns == 9007199255741000LL &&
               first.observation_steady_ns == first.source_steady_ns &&
               first.control_steady_ns == 9007199257741000LL,
           "四时刻必须分别保存输入源、捕获完成、Aim观测与实际控制时刻");
    expect(second.capture_steady_valid && !second.observation_steady_valid &&
               !second.control_steady_valid && second.observation_steady_ns == 0 &&
               second.control_steady_ns == 0,
           "检测失败时保留当前Capture事实，不冒充执行过Aim");
    timing.source_time_timing_valid = false;
    aim_frame.captured_at = timing.captured_at;
    const auto fallback = runtime::detail::make_frame_timing_evidence(
        timing, aim_frame, true);
    expect(!fallback.source_steady_valid && fallback.source_steady_ns == 0 &&
               fallback.observation_steady_valid &&
               fallback.observation_steady_ns == fallback.capture_steady_ns &&
               fallback.source_timestamp_valid,
           "映射不可用不抹掉原始timestamp；Aim回退Capture时刻必须如实分开");
}

void test_malformed_capture_frame_is_not_counted_as_published() {
    runtime::detail::LatestFrameQueue queue;
    runtime::detail::CaptureFramePublisher publisher(queue);
    MalformedFrameCapture capture;
    expect(capture.open(), "malformed fake Capture 应能进入 READY");
    auto slot = queue.acquire_write();
    expect(slot != nullptr, "malformed fake Capture 应取得真实 Runtime 队列槽");
    if (!slot) return;

    const auto outcome = publisher.capture_and_publish(capture, slot, false);
    std::atomic<bool> stop{false};
    const auto queued = queue.wait_latest(0, stop);
    expect(outcome.capture_status == CaptureStatus::FRAME,
           "fake ICapture 必须真实返回 FRAME，不能用 Capture error 代替");
    expect(outcome.frame_publish_result ==
               runtime::detail::FramePublishResult::INVALID &&
               publisher.published_frames() == 0 && !queued,
           "真实 capture-loop publisher 必须让 malformed FRAME 显式失败，"
           "且不得增加 captured snapshot");
}

void test_latest_frame_queue() {
    runtime::detail::LatestFrameQueue queue;
    {
        const auto initialization_slots = queue.initialization_slots();
        expect(initialization_slots[0] && initialization_slots[1] &&
                   initialization_slots[2] &&
                   initialization_slots[0] != initialization_slots[1] &&
                   initialization_slots[1] != initialization_slots[2],
               "Runtime 启动期必须取得三个互不相同的固定帧槽");
    }
    std::atomic<bool> stop{false};
    publish(queue, 1, 10);
    std::uint64_t overwritten_at_consume = 99;
    const auto first = queue.wait_latest(0, stop, &overwritten_at_consume);
    expect(first && first->timing.sequence == 1,
           "消费者应取得首个发布帧");
    expect(overwritten_at_consume == 0,
           "首个样本必须在消费锁边界固化零覆盖端点");
    expect(first && first->bgr.at<cv::Vec3b>(0, 0)[0] == 10,
           "消费者持有的帧内容应正确");

    publish(queue, 2, 20);
    {
        const auto peeked = queue.peek_latest();
        expect(peeked && peeked->timing.sequence == 2,
               "道具旁路应借用当前完整帧");
    }
    publish(queue, 3, 30);
    expect(queue.overwritten_frames() == 1,
           "消费者落后时只统计被覆盖的未消费帧");
    expect(first && first->bgr.at<cv::Vec3b>(0, 0)[0] == 10,
           "生产者覆写新帧时不得破坏消费者持有的槽");
    const auto latest = queue.wait_latest(
        1, stop, &overwritten_at_consume);
    expect(latest && latest->timing.sequence == 3,
           "队列必须只返回最新帧而不是积压帧");
    expect(overwritten_at_consume == 1,
           "消费端点覆盖累计值必须与 sequence 缺口一致");

    auto stopped_slot = queue.acquire_write();
    expect(stopped_slot != nullptr, "停止语义测试应先取得一个可写槽");
    if (stopped_slot) {
        stopped_slot->bgr.create(2, 2, CV_8UC3);
        stopped_slot->storage = CapturedFrameStorage::CPU_BGR;
        stopped_slot->width = 2;
        stopped_slot->height = 2;
        stopped_slot->timing.sequence = 4;
    }
    queue.stop();
    expect(!queue.peek_latest(), "停止后不得借用上一代画面");
    if (stopped_slot) {
        expect(queue.publish(stopped_slot) ==
                   runtime::detail::FramePublishResult::STOPPED,
               "已停止队列必须显式返回 STOPPED，而不是报告发布失败");
    }
    expect(!queue.wait_latest(3, stop),
           "停止队列后等待者必须立即退出");
}

void test_detection_observability_preserves_team_classes() {
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};

    RuntimePipelineSample ct_sample;
    const std::array<Detection, 2> ct_detections{{
        {10.0f, 10.0f, 100.0f, 200.0f, 0.864f, 0},
        {30.0f, 15.0f, 70.0f, 60.0f, 0.871f, 1}}};
    runtime::detail::summarize_detections(
        ct_detections, config, ct_sample);
    expect(ct_sample.person_detection_count == 1 &&
               ct_sample.head_detection_count == 1 &&
               ct_sample.detection_count_by_class[0] == 1 &&
               ct_sample.detection_count_by_class[1] == 1 &&
               ct_sample.detection_count_by_class[2] == 0 &&
               ct_sample.detection_count_by_class[3] == 0,
           "单个 CT 目标只能形成 C0 身体与 C1 头部，不得伪造 T 类别");

    RuntimePipelineSample t_sample;
    const std::array<Detection, 2> t_detections{{
        {10.0f, 10.0f, 100.0f, 200.0f, 0.855f, 2},
        {30.0f, 15.0f, 70.0f, 60.0f, 0.862f, 3}}};
    runtime::detail::summarize_detections(t_detections, config, t_sample);
    expect(t_sample.person_detection_count == 1 &&
               t_sample.head_detection_count == 1 &&
               t_sample.detection_count_by_class[0] == 0 &&
               t_sample.detection_count_by_class[1] == 0 &&
               t_sample.detection_count_by_class[2] == 1 &&
               t_sample.detection_count_by_class[3] == 1,
           "单个 T 目标只能形成 C2 身体与 C3 头部，不得伪造 CT 类别");
}

void test_network_storage_released_on_reset() {
    runtime::detail::LatestFrameQueue queue;
    auto slot = queue.acquire_write();
    expect(slot != nullptr, "队列应提供网络帧测试槽");
    if (!slot) return;
    auto storage = std::make_shared<cv::Mat>(2, 2, CV_8UC3);
    slot->bgr_storage = storage;
    slot->bgr = *storage;
    slot->storage = CapturedFrameStorage::CPU_BGR;
    slot->width = 2;
    slot->height = 2;
    slot->timing.sequence = 1;
    expect(queue.publish(slot) ==
               runtime::detail::FramePublishResult::PUBLISHED,
           "合法网络别名帧应进入 Runtime 队列");
    queue.reset();
    expect(!slot->bgr_storage && slot->bgr.empty(),
           "Runtime 重置时必须归还异步 Capture 缓冲槽");
}

void test_gpu_storage_released_on_reset() {
    runtime::detail::LatestFrameQueue queue;
    auto slot = queue.acquire_write();
    expect(slot != nullptr, "队列应提供 GPU 帧测试槽");
    if (!slot) return;
    int released = 0;
    slot->native_storage = std::make_shared<ReleaseProbe>(&released);
    slot->native_synchronization = std::make_shared<std::mutex>();
    slot->storage = CapturedFrameStorage::D3D11_BGRA8;
    slot->width = 320;
    slot->height = 320;
    slot->timing.sequence = 1;
    expect(queue.publish(slot) ==
               runtime::detail::FramePublishResult::PUBLISHED,
           "合法 D3D11 GPU 帧应显式报告发布成功");
    queue.reset();
    expect(!slot->native_storage && !slot->native_synchronization &&
               slot->storage == CapturedFrameStorage::CPU_BGR &&
               slot->width == 0 && slot->height == 0 && released == 1,
           "Runtime 重置必须释放旧会话 GPU 资源并清空显式几何");
}

void test_directml_frame_requires_fence() {
    runtime::detail::LatestFrameQueue queue;
    auto slot = queue.acquire_write();
    expect(slot != nullptr, "队列应提供 DirectML GPU 帧测试槽");
    if (!slot) return;
    slot->native_storage = std::make_shared<int>(1);
    slot->native_synchronization = std::make_shared<std::mutex>();
    slot->storage = CapturedFrameStorage::D3D11_BGRA8_DIRECTML;
    slot->width = 320;
    slot->height = 320;
    slot->timing.sequence = 1;
    expect(queue.publish(slot) ==
               runtime::detail::FramePublishResult::INVALID,
           "缺少 shared fence 的 DirectML GPU 帧必须显式报告 INVALID");
    std::atomic<bool> stop{false};
    expect(!queue.wait_latest(0, stop),
           "缺少 shared fence 的 DirectML GPU 帧必须拒绝发布");

    slot->native_fence = std::make_shared<int>(2);
    slot->native_fence_value = 1;
    expect(queue.publish(slot) ==
               runtime::detail::FramePublishResult::PUBLISHED,
           "DirectML fence 合同时应显式报告发布成功");
    const auto published = queue.wait_latest(0, stop);
    expect(published && published->timing.sequence == 1,
           "纹理、提交锁和非零 fence 完整时才允许发布 DirectML 帧");
}

void test_safety_gate() {
    runtime::detail::SafetyGate gate;
    expect(!gate.input_healthy() && !gate.can_dispatch(),
           "输入健康默认未验证，安全门必须关闭");
    expect(!gate.arm(), "输入健康未验证时不得物理武装");
    gate.set_input_health(true);
    expect(gate.input_healthy() && gate.arm(),
           "输入健康且无急停时允许物理武装");
    expect(gate.can_dispatch_auxiliary() && !gate.can_dispatch(),
           "辅助许可不能错误依赖 Aim 按住键");
    gate.set_hold(true);
    expect(gate.can_dispatch(), "物理武装且按住热键时允许派发");
    gate.set_grenade_suspended(true);
    expect(gate.output_armed() && gate.hold_active() && !gate.can_dispatch() &&
               !gate.can_dispatch_auxiliary() && !gate.can_dispatch_recoil(),
           "道具借用关闭所有生产输出，但保留用户武装与按键事实");
    gate.set_grenade_suspended(false);
    expect(gate.can_dispatch(), "正常归还恢复现有许可");
    gate.set_movement_suspended(true);
    expect(gate.movement_suspended() && gate.output_armed() && gate.hold_active() &&
               !gate.can_dispatch() && !gate.can_dispatch_auxiliary() && !gate.can_dispatch_recoil(),
           "身法借用挂起必须阻断 Aim/Trigger/AutoStop/Recoil 全部输出并保留武装事实");
    gate.set_movement_suspended(false);
    expect(!gate.movement_suspended() && gate.can_dispatch(),
           "身法归还后必须恢复输出许可");
    gate.set_movement_suspended(true);
    gate.reset_session();
    expect(!gate.movement_suspended(), "reset_session 必须清零身法挂起状态");
    gate.set_input_health(true);
    expect(gate.arm(), "重置后允许重新武装");
    gate.set_hold(true);
    gate.block_visual_output();
    expect(gate.visual_output_blocked() && gate.output_armed() && !gate.emergency_stopped() &&
           gate.can_dispatch_recoil() && !gate.can_dispatch_auxiliary() && !gate.can_dispatch(),
           "视觉时效或Aim历史阻断只关闭视觉消费者，普通压枪保留全局许可");
    expect(gate.arm() && !gate.visual_output_blocked() && gate.can_dispatch(),
           "显式重新武装恢复视觉输出，不维护第二套武装状态");
    gate.set_input_health(false);
    expect(!gate.can_dispatch_auxiliary(), "输入丢失必须关闭辅助许可");
    expect(!gate.can_dispatch() && !gate.output_armed() &&
               gate.hold_active() && !gate.emergency_stopped(),
           "输入健康失败必须解除武装并保留按住和急停事实");
    gate.set_input_health(true);
    expect(!gate.can_dispatch() && !gate.output_armed(),
           "输入健康恢复不得自动重新武装");
    expect(gate.arm() && gate.can_dispatch(),
           "恢复后只允许显式重新武装");
    gate.emergency_stop();
    expect(!gate.can_dispatch_recoil(), "全局急停仍关闭普通压枪");
    expect(!gate.can_dispatch_auxiliary(), "End 急停必须关闭辅助许可");
    expect(!gate.can_dispatch() && !gate.output_armed(),
           "急停必须原子解除武装并拒绝后续命令");
    expect(!gate.reset_emergency(),
           "热键仍按住时不得复位急停");
    gate.set_hold(false);
    expect(gate.reset_emergency(), "释放热键后允许复位急停");
    expect(!gate.can_dispatch(), "复位急停不能自动重新武装");
    gate.set_input_health(false);
    gate.emergency_stop();
    expect(!gate.reset_emergency(),
           "输入健康未验证时不得用缓存释放复位急停");
    gate.block_visual_output();
    gate.reset_session();
    expect(!gate.visual_output_blocked(), "新Runtime会话清除旧视觉阻断");
    expect(!gate.emergency_stopped() && !gate.output_armed() &&
               !gate.hold_active() && !gate.input_healthy(),
           "新会话应清安全状态但保留独立输入健康门");
}

void test_recoil_weapon_permission() {
    using namespace std::chrono_literals;
    using runtime::detail::recoil_weapon_block;
    const auto now = weapon::Clock::time_point{} + 1s;
    weapon::WeaponSnapshot current;
    current.valid = current.identity_match = current.player_playing = true;
    current.player_health = 100;
    current.status = weapon::Status::READY;
    current.canonical_id = "ak47";
    current.state = weapon::WeaponState::ACTIVE;
    current.ammo_clip = 30;
    current.received_at = now;
    current.valid_until = now + 1s;
    expect(recoil_weapon_block(current, true, now) == RecoilWeaponBlock::NONE,
           "普通压枪许可只使用有效武器事实，不需要图像或Aim时钟");
    expect(recoil_weapon_block(current, false, now) == RecoilWeaponBlock::ORDINARY_UNAVAILABLE,
           "已知武器尚无活动弹道只停止当前普通弹序");
    for (const auto status : {weapon::Status::RELOADING, weapon::Status::EMPTY, weapon::Status::PLAYER_INACTIVE}) {
        auto blocked = current;
        blocked.valid = false; blocked.status = status;
        if (status == weapon::Status::PLAYER_INACTIVE) blocked.player_health = 0;
        expect(recoil_weapon_block(blocked, true, now) == RecoilWeaponBlock::ORDINARY_UNAVAILABLE,
               "明确换弹空弹死亡允许后续合法武器会话重开");
        expect(recoil_weapon_block(blocked, true, now + 1s) == RecoilWeaponBlock::UNTRUSTED,
               "非valid武器快照也必须保持TTL，不把陈旧换弹当普通恢复");
    }
    for (const auto status : {weapon::Status::EXPIRED, weapon::Status::UNKNOWN_WEAPON,
            weapon::Status::IDENTITY_MISMATCH, weapon::Status::INVALID_PAYLOAD, weapon::Status::CLOCK_REJECTED}) {
        auto blocked = current; blocked.valid = false; blocked.status = status;
        expect(recoil_weapon_block(blocked, true, now) == RecoilWeaponBlock::UNTRUSTED,
               "未知身份时钟及协议异常不能按普通换枪恢复");
    }
    current.valid = false; current.status = weapon::Status::PLAYER_INACTIVE;
    current.player_health.reset();
    expect(recoil_weapon_block(current, true, now) == RecoilWeaponBlock::UNTRUSTED,
           "缺少health不是确认死亡");
    current.player_health = 0; current.player_playing = false;
    expect(recoil_weapon_block(current, true, now) == RecoilWeaponBlock::ORDINARY_UNAVAILABLE,
           "明确生命为0按普通死亡恢复，不再要求player_playing");
    // 训练服/本地服务器可能缺少player_playing/health；有效武器与弹序仍应允许压枪。
    auto training = current;
    training.valid = training.identity_match = true;
    training.status = weapon::Status::READY;
    training.state = weapon::WeaponState::ACTIVE;
    training.ammo_clip = 30;
    training.player_playing = false;
    training.player_health.reset();
    expect(recoil_weapon_block(training, true, now) == RecoilWeaponBlock::NONE,
           "缺少玩家状态但武器有效Ready且有弹时允许压枪");
}

void test_bounded_sample_ring() {
    runtime::detail::BoundedSampleRing<int, 3> ring;
    expect(ring.push(1) && ring.push(2) && ring.push(3) && ring.push(4),
           "固定容量诊断环应接受样本并覆盖最旧项");
    expect(ring.dropped() == 1,
           "诊断环满载时必须累计覆盖丢弃数");
    std::vector<int> output;
    expect(ring.drain(output) && output == std::vector<int>({2, 3, 4}),
           "诊断环必须按时间顺序取出保留样本");
    expect(ring.drain(output) && output.empty(),
           "诊断环取出后必须为空而不重复交付");
    ring.reset();
    expect(ring.dropped() == 0 && ring.push(9),
           "诊断环 reset 必须清零统计并允许复用");

    runtime::detail::BoundedSampleRing<int, 3> two_phase;
    expect(two_phase.push(1), "两阶段诊断环应先接受普通样本");
    const auto pending = two_phase.push_pending(2);
    expect(static_cast<bool>(pending) && two_phase.push(3),
           "两阶段诊断环应返回可校验 token");
    expect(two_phase.drain(output) && output == std::vector<int>({1}),
           "drain 遇到 pending 样本必须停止，不能越过交付后续样本");
    expect(two_phase.finalize(pending, [](int& value) noexcept {
               value += 20;
           }),
           "合法 token 必须能原位补齐同一槽样本");
    expect(two_phase.drain(output) && output == std::vector<int>({22, 3}),
           "finalize 后必须按原发布顺序交付完整样本");
    expect(!two_phase.finalize(pending, [](int&) noexcept {}),
           "已交付 token 不得二次 finalize");

    runtime::detail::BoundedSampleRing<int, 2> overwritten_pending;
    const auto stale = overwritten_pending.push_pending(7);
    expect(overwritten_pending.push(8) && overwritten_pending.push(9) &&
               overwritten_pending.dropped() == 1 &&
               !overwritten_pending.finalize(
                   stale, [](int&) noexcept {}),
           "已被容量覆盖的 pending token 必须失效且不得污染新样本");
    overwritten_pending.reset();
    const auto fresh = overwritten_pending.push_pending(10);
    expect(!overwritten_pending.finalize(stale, [](int&) noexcept {}) &&
               overwritten_pending.finalize(
                   fresh, [](int& value) noexcept { value += 1; }) &&
               overwritten_pending.drain(output) &&
               output == std::vector<int>({11}),
           "reset 后必须保持代际单调，旧 token 不得命中新占用槽");
}

void test_runtime_preview_channel() {
    runtime::detail::RuntimePreviewChannel preview;
    cv::Mat image(320, 640, CV_8UC3, cv::Scalar(10, 20, 30));
    const std::vector<Detection> detections{
        {10.0f, 20.0f, 110.0f, 120.0f, 0.9f, 1}};
    AimResult aim_result;
    aim_result.status = AimStatus::SUCCESS;
    aim_result.has_target = true;
    aim_result.acquisition_range_radius = 144.0f;
    aim_result.active_range_radius = 72.0f;
    aim_result.range_locked = true;
    aim_result.range_allows_control = false;
    aim_result.target.track_id = 7;
    aim_result.target.base_aim_x = 55.0f;
    aim_result.target.base_aim_y = 40.0f;
    aim_result.target.aim_x = 60.0f;
    aim_result.target.aim_y = 40.0f;
    aim_result.target.lead_x = 5.0f;
    aim_result.target.lead_active = true;
    const auto started = std::chrono::steady_clock::now();

    expect(!preview.publish(
               image, 1, 320.0f, 160.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started),
           "预览默认关闭时不得复制图像");
    expect(preview.set_enabled(true), "启用预览时应成功预分配固定槽");
    expect(!preview.publish(
               image, 1, 320.0f, 160.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started),
           "Runtime 会话未启动时即使用户启用预览也不得发布图像");
    preview.set_session_active(true);
    expect(preview.publish(
               image, 1, 320.0f, 160.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started),
           "启用后首个预览样本应发布成功");
    const auto first = preview.latest();
    expect(first && first->sequence == 1 &&
               first->width == 512 && first->height == 256 &&
               first->roi_width == 640 && first->roi_height == 320,
           "预览必须按最长边 512 等比缩放并保留原 ROI 尺寸");
    expect(first && first->bgra[0] == 10 && first->bgra[1] == 20 &&
               first->bgra[2] == 30 && first->bgra[3] == 255,
           "BGR 预览必须转换为可直接上传 D3D11 的 BGRA");
    expect(first && first->detection_count == 1 &&
               first->detections[0].class_id == 1 &&
               first->has_target && first->target.track_id == 7,
           "图像、检测框和 Aim 目标必须固化为同一序号快照");
    expect(first && first->aim_acquisition_range_radius == 144.0f &&
               first->aim_active_range_radius == 72.0f &&
               first->aim_range_locked &&
               !first->aim_range_allows_control &&
               first->target.base_aim_x == 55.0f &&
               first->target.lead_x == 5.0f &&
               first->target.lead_active,
           "预览必须复制动态范围和预测标量，范围阻断不能删除同帧检测或目标观测");
    expect(!preview.publish(
               image, 2, 320.0f, 160.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(99)),
           "预览采样间隔不足 100 ms 时必须跳过而不复制");
    expect(preview.publish(
               image, 2, 320.0f, 160.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(100)),
           "预览达到 10 FPS 节流边界时应发布");
    const auto stats = preview.stats();
    expect(stats.enabled && stats.sampled_frames == 2 &&
               stats.dropped_frames == 0,
           "正常消费下预览统计应记录样本且无丢弃");
    expect(preview.set_enabled(false) && !preview.latest(),
           "关闭预览后必须立即停止交付旧帧");
}

void test_runtime_preview_overwrite_and_truncation() {
    runtime::detail::RuntimePreviewChannel preview;
    cv::Mat image(32, 32, CV_8UC3, cv::Scalar(1, 2, 3));
    std::vector<Detection> detections(kRuntimePreviewMaxDetections + 2);
    for (std::size_t index = 0; index < detections.size(); ++index) {
        detections[index].class_id = static_cast<int>(index);
    }
    AimResult aim_result;
    const auto started = std::chrono::steady_clock::now();

    expect(preview.set_enabled(true), "覆盖测试应能启用预览");
    preview.set_session_active(true);
    expect(preview.publish(
               image, 1, 16.0f, 16.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started),
           "覆盖测试首帧应发布成功");
    expect(preview.publish(
               image, 2, 16.0f, 16.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(100)),
           "消费者未读取时仍应以最新帧覆盖而不反压 Pipeline");
    const auto latest = preview.latest();
    const auto stats = preview.stats();
    expect(latest && latest->sequence == 2 &&
               latest->detection_count == kRuntimePreviewMaxDetections &&
               latest->detections[kRuntimePreviewMaxDetections - 1].class_id ==
                   static_cast<int>(kRuntimePreviewMaxDetections - 1),
           "预览必须只保留最新帧并将检测框截断到固定容量");
    expect(stats.sampled_frames == 2 && stats.dropped_frames == 1,
           "覆盖未消费预览时必须累计一次丢弃");
}

void test_runtime_preview_finish_session_reports_before_reset() {
    runtime::detail::RuntimePreviewChannel preview;
    cv::Mat image(16, 16, CV_8UC3, cv::Scalar(7, 8, 9));
    const std::vector<Detection> detections;
    AimResult aim_result;
    const auto started = std::chrono::steady_clock::now();

    expect(preview.set_enabled(true), "结束统计测试应能启用预览");
    preview.set_session_active(true);
    expect(preview.publish(
               image, 1, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started) &&
               preview.publish(
                   image, 2, 8.0f, 8.0f, DetectionStatus::SUCCESS,
                   AimStatus::SUCCESS, detections, aim_result,
                   started + std::chrono::milliseconds(100)),
           "结束统计测试必须先形成两个采样和一次未消费覆盖");
    const auto finished_stats = preview.finish_session();
    const auto reset_stats = preview.stats();
    expect(finished_stats.enabled && finished_stats.sampled_frames == 2 &&
               finished_stats.dropped_frames == 1,
           "结束会话必须在清零前返回完整预览采样与丢弃统计");
    expect(reset_stats.enabled && reset_stats.sampled_frames == 0 &&
               reset_stats.dropped_frames == 0 && !preview.latest(),
           "结束会话返回统计后必须清除旧画面和内部计数");
    expect(!preview.publish(
               image, 3, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(200)),
           "结束会话后必须拒绝在途旧帧重新发布");
}

void test_runtime_preview_held_slots_and_reset() {
    runtime::detail::RuntimePreviewChannel preview;
    cv::Mat image(16, 16, CV_8UC3, cv::Scalar(4, 5, 6));
    const std::vector<Detection> detections;
    AimResult aim_result;
    const auto started = std::chrono::steady_clock::now();

    expect(preview.set_enabled(true), "持槽测试应能启用预览");
    preview.set_session_active(true);
    expect(preview.publish(
               image, 1, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result, started),
           "持槽测试第一帧应发布成功");
    auto first = preview.latest();
    expect(preview.publish(
               image, 2, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(100)),
           "持槽测试第二帧应发布成功");
    auto second = preview.latest();
    expect(preview.publish(
               image, 3, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(200)),
           "持槽测试第三帧应发布成功");
    auto third = preview.latest();
    expect(first && second && third &&
               first->sequence == 1 && second->sequence == 2 &&
               third->sequence == 3,
           "外部持有的三帧内容不得被后续发布原地覆盖");
    expect(!preview.publish(
               image, 4, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(300)),
           "三槽均被消费者持有时必须丢弃新预览且不得阻塞");
    expect(preview.stats().dropped_frames == 1,
           "无空闲预览槽时必须累计一次丢弃");
    expect(!preview.publish(
               image, 5, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(350)) &&
               preview.stats().dropped_frames == 1,
           "无空闲槽后的重试也必须受 100 ms 采样间隔限制");

    const auto* first_storage = first->bgra.data();
    expect(preview.set_enabled(false) && preview.set_enabled(true),
           "消费者仍持槽时预览通道应能安全重启");
    expect(first->sequence == 1 && first->bgra.data() == first_storage,
           "通道重启不得重新分配或改写消费者仍持有的旧槽");
    first.reset();
    second.reset();
    third.reset();
    preview.finish_session();
    const auto reset_stats = preview.stats();
    expect(reset_stats.enabled && reset_stats.sampled_frames == 0 &&
               reset_stats.dropped_frames == 0 && !preview.latest(),
           "会话关闭必须保留开关、清除旧帧并清零预览统计");
    expect(!preview.publish(
               image, 5, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(400)),
           "会话关闭后不得让最后一帧重新进入预览通道");
    preview.set_session_active(true);
    expect(preview.publish(
               image, 5, 8.0f, 8.0f, DetectionStatus::SUCCESS,
               AimStatus::SUCCESS, detections, aim_result,
               started + std::chrono::milliseconds(400)),
           "会话重置后应立即允许发布新预览");
    const auto after_reset = preview.latest();
    expect(after_reset && after_reset->bgra.data() == first_storage &&
               after_reset->bgra.capacity() >=
                   static_cast<std::size_t>(kRuntimePreviewMaxDimension) *
                       kRuntimePreviewMaxDimension * 4,
           "会话重置必须复用已预分配的大缓冲");
}

} // namespace

int main() {
    test_auto_stop_permits_follow_actual_aim_selection();
    test_locked_target_starts_braking_before_crosshair_entry();
    test_close_target_auto_stop_admission_keeps_crosshair_gate();
    {
        auto catalog = weapon::default_timing_catalog();
        weapon::WeaponSnapshot current;
        const auto now = weapon::Clock::now();
        current.valid = current.identity_match = current.player_playing = true; current.source_epoch = 7;
        current.player_health = 100; current.status = weapon::Status::READY;
        current.control_safety_epoch = 3; current.received_at = now;
        current.state = weapon::WeaponState::ACTIVE; current.ammo_clip = 10;
        current.valid_until = now + std::chrono::seconds(1);
        current.canonical_id = "ak47";
        auto context = runtime::detail::auto_stop_weapon_context(current, true, &catalog, now);
        expect(context.valid && context.canonical_id == "ak47" && context.generation == 7,
            "循环上下文使用GSI身份与实际资料快照");
        for (const char* id : {"g3sg1", "revolver"}) {
            current.canonical_id = id;
            expect(!runtime::detail::auto_stop_weapon_context(current, true, &catalog, now).valid,
                "无资料或禁用武器不准入循环，避免先屏蔽后无限等待点射");
            expect(runtime::detail::auto_stop_weapon_context(current, false, nullptr, now).valid,
                "普通急停不强制要求点射资料");
        }
        current.canonical_id = "ak47";
        for (auto& row : catalog.profiles) if (row.canonical_id == "ak47") row.enabled = false;
        expect(!runtime::detail::auto_stop_weapon_context(current, true, &catalog, now).valid,
            "用户禁用项必须从实际载入表生效，不以默认表绕过");
        current.valid_until = now;
        expect(!runtime::detail::auto_stop_weapon_context(current, false, &catalog, now).valid,
            "已识别名称不可给过期GSI续期");
    }

    {
        AutoStopConfig stop{true, 5};
        expect(runtime::detail::auto_stop_startup_error(stop) == nullptr,
            "源焦点桥接移除后允许直接启用自动急停");
        stop.enabled = false;
        expect(runtime::detail::auto_stop_startup_error(stop) == nullptr,
            "未启用急停不额外要求桥接");
    }
    {
        AimConfig config;
        config.person_class_ids = {2}; config.head_class_ids = {3}; config.high_confidence = 0.5f;
        const auto now = std::chrono::steady_clock::now();
        FrameTiming timing;
        timing.source_time_timing_valid = true;
        timing.source_time_at = now - std::chrono::milliseconds(10);
        timing.source_clock_uncertainty_ms = 5;
        std::array<Detection, 1> detections{{{100, 100, 110, 110, 0.5f, 2}}};
        float center_x = 105, center_y = 105;
        const auto valid = [&] { return runtime::detail::auto_stop_target_deadline(detections, config, timing, now, center_x, center_y); };
        expect(valid() == now + std::chrono::milliseconds(35), "准星在人物框内且源帧新鲜时可急停，期限扣除不确定度");
        center_x = 99;
        expect(valid() == std::chrono::steady_clock::time_point{}, "人物可见但准星在框外不能急停");
        center_x = 105; center_y = 111;
        expect(valid() == std::chrono::steady_clock::time_point{}, "准星纵向离开人物范围必须撤销急停目标");
        center_y = 105; center_x = std::numeric_limits<float>::quiet_NaN();
        expect(valid() == std::chrono::steady_clock::time_point{}, "无效准星位置不能产生急停许可");
        center_x = 100; center_y = 110;
        expect(valid() != std::chrono::steady_clock::time_point{}, "完整人物检测框边界包含在急停范围，不使用扳机缩小内域");
        center_x = 105; center_y = 105;
        AutoStopBlockReason reason = AutoStopBlockReason::NONE;
        runtime::detail::auto_stop_target_deadline(detections, config, timing, now, 99, 105, &reason);
        expect(reason == AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET, "框外等待理由必须区别于没有识别目标");
        std::array<Detection, 2> multiple{{{0, 0, 20, 20, 0.9f, 2}, detections[0]}};
        expect(runtime::detail::auto_stop_target_deadline(multiple, config, timing, now, center_x, center_y) !=
            std::chrono::steady_clock::time_point{}, "首个人物不包含准星时仍检查后续人物");
        detections[0].class_id = 3;
        expect(valid() != std::chrono::steady_clock::time_point{}, "配置头部类别应独立可用");
        detections[0].class_id = 0;
        expect(valid() == std::chrono::steady_clock::time_point{}, "非配置类别不可触发");
        detections[0].class_id = 2; detections[0].confidence = 0.49f;
        expect(valid() == std::chrono::steady_clock::time_point{}, "低于配置置信度不可触发");
        detections[0].confidence = std::numeric_limits<float>::quiet_NaN();
        expect(valid() == std::chrono::steady_clock::time_point{}, "NaN置信度不可触发");
        detections[0].confidence = 0.5f; detections[0].x2 = 100;
        expect(valid() == std::chrono::steady_clock::time_point{}, "退化框不可触发");
        detections[0].x2 = std::numeric_limits<float>::infinity();
        expect(valid() == std::chrono::steady_clock::time_point{}, "无限坐标不可触发");
        detections[0].x2 = 110;
        timing.source_time_at = now - std::chrono::milliseconds(45);
        expect(valid() == std::chrono::steady_clock::time_point{}, "到期期限等于当前时刻不可触发");
        timing.source_time_at = now + std::chrono::milliseconds(1);
        expect(valid() == std::chrono::steady_clock::time_point{}, "未来的源时间不可触发");
        timing.source_time_at = now;
        timing.source_clock_uncertainty_ms = -1;
        expect(valid() == std::chrono::steady_clock::time_point{}, "负不确定度不可触发");
        timing.source_clock_uncertainty_ms = 50;
        expect(valid() == std::chrono::steady_clock::time_point{}, "不确定度占满期限不可触发");
        timing.source_clock_uncertainty_ms = 0; timing.source_time_timing_valid = false;
        timing.captured_at = {};
        expect(valid() == std::chrono::steady_clock::time_point{}, "无源时钟且无本地接收时间不可触发");
        timing.captured_at = now - std::chrono::milliseconds(10);
        expect(valid() == now + std::chrono::milliseconds(40),
            "源时钟失效时自动回退到本地接收时间戳，不确定度记0");
        timing.captured_at = now - std::chrono::milliseconds(50);
        expect(valid() == std::chrono::steady_clock::time_point{}, "回退本地时间后仍保留50ms新鲜度校验");
        timing.captured_at = now + std::chrono::milliseconds(1);
        expect(valid() == std::chrono::steady_clock::time_point{}, "未来的本地接收时间不可触发");
    }
    {
        AimConfig config;
        config.person_class_ids = {2}; config.head_class_ids = {3}; config.high_confidence = 0.5f;
        const auto now = std::chrono::steady_clock::time_point{std::chrono::milliseconds(1000)};
        FrameTiming timing;
        timing.source_time_timing_valid = true;
        timing.source_time_at = now - std::chrono::milliseconds(10);
        timing.source_clock_uncertainty_ms = 5;
        std::array<Detection, 1> detections{{{100, 100, 110, 110, 0.5f, 2}}};
        AutoStopBlockReason reason = AutoStopBlockReason::NO_TARGET;
        const auto deadline = [&] {
            return runtime::detail::tracking_target_deadline(detections, config, timing, now, &reason);
        };
        expect(deadline() == now + std::chrono::milliseconds(35) && reason == AutoStopBlockReason::NONE,
            "人工保持只需有效人物仍在，期限沿用源时间且扣除不确定度");
        expect(runtime::detail::auto_stop_target_deadline(detections, config, timing, now, 160, 160) ==
            std::chrono::steady_clock::time_point{} && deadline() != std::chrono::steady_clock::time_point{},
            "准星离框仅阻止首次急停，不把仍可见目标判为消失");
        detections[0].class_id = 3;
        expect(deadline() != std::chrono::steady_clock::time_point{}, "仅有配置头部仍提供人工保持目标");
        detections[0].class_id = 9;
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::NO_TARGET,
            "无配置目标类别撤销保持期限");
        detections[0].class_id = 2;
        detections[0].confidence = 0.49f;
        expect(deadline() == std::chrono::steady_clock::time_point{}, "低置信度不得维持人工保持");
        detections[0].confidence = std::numeric_limits<float>::quiet_NaN();
        expect(deadline() == std::chrono::steady_clock::time_point{}, "无效置信度不得维持人工保持");
        detections[0].confidence = 0.5f;
        detections[0].x2 = 100;
        expect(deadline() == std::chrono::steady_clock::time_point{}, "退化框不得维持人工保持");
        detections[0].x2 = std::numeric_limits<float>::infinity();
        expect(deadline() == std::chrono::steady_clock::time_point{}, "无限坐标不得维持人工保持");
        detections[0].x2 = 110;
        expect(runtime::detail::tracking_target_deadline({}, config, timing, now, &reason) ==
            std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::NO_TARGET,
            "空检测帧明确撤销保持目标");
        std::array<Detection, 2> multiple{{{0, 0, 1, 1, 0.9f, 9}, detections[0]}};
        expect(runtime::detail::tracking_target_deadline(multiple, config, timing, now) !=
            std::chrono::steady_clock::time_point{}, "遍历完整当前检测集合寻找有效保持目标");
        timing.source_time_at = now - std::chrono::milliseconds(45);
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::TARGET_STALE,
            "当前目标检测不能给已到期源图像续命");
        timing.source_time_at = now + std::chrono::milliseconds(1);
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::SOURCE_TIMING_INVALID,
            "未来源图像不可维持人工保持");
        timing.source_time_at = now;
        for (const double uncertainty : {-1.0, 50.0, std::numeric_limits<double>::quiet_NaN()}) {
            timing.source_clock_uncertainty_ms = uncertainty;
            expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::SOURCE_UNCERTAINTY,
                "非法或占满期限的不确定度不可维持人工保持");
        }
        timing.source_clock_uncertainty_ms = 0;
        timing.source_time_timing_valid = false;
        timing.captured_at = {};
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::SOURCE_TIMING_INVALID,
            "源时钟与本地接收时间均缺失时不可维持人工保持");
        timing.captured_at = now - std::chrono::milliseconds(10);
        expect(deadline() == now + std::chrono::milliseconds(40) && reason == AutoStopBlockReason::NONE,
            "缺少源时钟时自动回退本地接收时间，不确定度记0");
        timing.captured_at = now - std::chrono::milliseconds(50);
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::TARGET_STALE,
            "回退本地时间后超50ms仍判过期");
        timing.captured_at = now + std::chrono::milliseconds(1);
        expect(deadline() == std::chrono::steady_clock::time_point{} && reason == AutoStopBlockReason::SOURCE_TIMING_INVALID,
            "未来本地接收时间不可维持人工保持");
    }
    test_successful_latency_window_survives_failures();
    test_latency_window_matches_full_sort();
    test_processed_frame_timing_evidence_preserves_raw_identity();
    test_latest_frame_queue();
    test_malformed_capture_frame_is_not_counted_as_published();
    test_detection_observability_preserves_team_classes();
    test_network_storage_released_on_reset();
    test_gpu_storage_released_on_reset();
    test_directml_frame_requires_fence();
    test_safety_gate();
    test_recoil_weapon_permission();
    test_bounded_sample_ring();
    test_runtime_preview_channel();
    test_runtime_preview_overwrite_and_truncation();
    test_runtime_preview_finish_session_reports_before_reset();
    test_runtime_preview_held_slots_and_reset();
    if (failures != 0) {
        std::cerr << "Runtime 核心测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "Runtime 核心测试全部通过。\n";
    return 0;
}
