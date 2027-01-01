#ifndef RUNTIME_INTERNAL_H
#define RUNTIME_INTERNAL_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "runtime/runtime.h"
#include "runtime/weapon_context_internal.h"
#include "weapon/weapon_timing.h"
#include "weapon/weapon_catalog.h"
#include "recoil/recoil.h"

namespace runtime::detail {

inline RecoilWeaponBlock recoil_weapon_block(const weapon::WeaponSnapshot& current,
        bool has_profile, weapon::Clock::time_point now) noexcept {
    // 用户明确不要死亡/观战状态门：压枪只依赖有效武器事实与弹序状态，
    // 不因训练服/本地服务器缺少player_playing/health而阻断；明确生命为0仍按普通死亡处理。
    if (!current.identity_match || current.valid_until <= now || current.received_at > now)
        return RecoilWeaponBlock::UNTRUSTED;
    if (current.status == weapon::Status::PLAYER_INACTIVE &&
        current.player_health && *current.player_health == 0)
        return RecoilWeaponBlock::ORDINARY_UNAVAILABLE;
    if ((current.status == weapon::Status::RELOADING || current.status == weapon::Status::EMPTY) &&
        !current.canonical_id.empty()) return RecoilWeaponBlock::ORDINARY_UNAVAILABLE;
    if (current.valid && current.status == weapon::Status::READY &&
        current.state == weapon::WeaponState::ACTIVE && current.ammo_clip && *current.ammo_clip > 0 &&
        !current.canonical_id.empty())
        return has_profile ? RecoilWeaponBlock::NONE : RecoilWeaponBlock::ORDINARY_UNAVAILABLE;
    return RecoilWeaponBlock::UNTRUSTED;
}

inline const char* auto_stop_startup_error(const AutoStopConfig&) noexcept {
    return nullptr;
}

// 首次急停与人工保持共用检测有效性和观测期限，只有首次准入要求准星在框内。
// 当源时钟不可用时自动回退到本地接收时间戳 captured_at（不确定度记 0），保留 50ms 新鲜度校验。
inline std::chrono::steady_clock::time_point target_deadline(
        std::span<const Detection> detections, const AimConfig& config,
        const FrameTiming& timing, std::chrono::steady_clock::time_point now,
        std::optional<std::pair<float, float>> center,
        AutoStopBlockReason* reason) noexcept {
    const auto blocked = [&](AutoStopBlockReason value) {
        if (reason) *reason = value;
        return std::chrono::steady_clock::time_point{};
    };
    constexpr double kObservationAgeMs = 50.0;
    const bool use_source_time = timing.source_time_timing_valid;
    const auto observed_at = use_source_time ? timing.source_time_at : timing.captured_at;
    const double uncertainty = use_source_time ? timing.source_clock_uncertainty_ms : 0.0;
    if (observed_at == std::chrono::steady_clock::time_point{} || observed_at > now)
        return blocked(AutoStopBlockReason::SOURCE_TIMING_INVALID);
    if (use_source_time && (!std::isfinite(uncertainty) || uncertainty < 0.0 || uncertainty >= kObservationAgeMs))
        return blocked(AutoStopBlockReason::SOURCE_UNCERTAINTY);
    const auto deadline = observed_at + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double, std::milli>(kObservationAgeMs - uncertainty));
    if (deadline <= now) return blocked(AutoStopBlockReason::TARGET_STALE);
    bool target_found = false;
    for (const auto& detection : detections) {
        const auto contains = [&](const std::vector<int>& ids) {
            return std::find(ids.begin(), ids.end(), detection.class_id) != ids.end();
        };
        if (std::isfinite(detection.confidence) && detection.confidence >= config.high_confidence &&
            std::isfinite(detection.x1) && std::isfinite(detection.x2) &&
            std::isfinite(detection.y1) && std::isfinite(detection.y2) &&
            detection.x2 > detection.x1 && detection.y2 > detection.y1 &&
            (contains(config.person_class_ids) || contains(config.head_class_ids))) {
            target_found = true;
            // 检测框与控制中心都位于当前 ROI 坐标系；完整框包含边界，不套用扳机内域比例。
            if (!center || (std::isfinite(center->first) && std::isfinite(center->second) &&
                center->first >= detection.x1 && center->first <= detection.x2 &&
                center->second >= detection.y1 && center->second <= detection.y2)) {
                if (reason) *reason = AutoStopBlockReason::NONE;
                return deadline;
            }
        }
    }
    return blocked(target_found ? AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET : AutoStopBlockReason::NO_TARGET);
}

inline std::chrono::steady_clock::time_point auto_stop_target_deadline(
        std::span<const Detection> detections, const AimConfig& config,
        const FrameTiming& timing, std::chrono::steady_clock::time_point now,
        float center_x, float center_y, AutoStopBlockReason* reason = nullptr) noexcept {
    return target_deadline(detections, config, timing, now, std::pair{center_x, center_y}, reason);
}

inline std::chrono::steady_clock::time_point tracking_target_deadline(
        std::span<const Detection> detections, const AimConfig& config,
        const FrameTiming& timing, std::chrono::steady_clock::time_point now,
        AutoStopBlockReason* reason = nullptr) noexcept {
    return target_deadline(detections, config, timing, now, std::nullopt, reason);
}

struct AutoStopTargetPermits {
    std::chrono::steady_clock::time_point admission_until{}, tracking_until{};
    AutoStopBlockReason reason = AutoStopBlockReason::NO_TARGET;
};

inline AutoStopTargetPermits auto_stop_target_permits(
        const AimFrame& frame, const AimResult& selected, const AimConfig& config,
        const FrameTiming& timing, std::chrono::steady_clock::time_point now) noexcept {
    AutoStopTargetPermits result;
    // 跟踪生命周期与实际输出分离：未持Aim键或没有命令仍可存在有效目标。
    // 无选中目标/处理失败时，原始集合的残留框不能独立创建或续期急停。
    if (selected.status != AimStatus::SUCCESS || !selected.has_target) return result;
    result.tracking_until = tracking_target_deadline(frame.detections, config, timing, now, &result.reason);
    if (result.tracking_until == std::chrono::steady_clock::time_point{}) return result;
    result.admission_until = auto_stop_target_deadline(frame.detections, config, timing, now,
        frame.control_center_x, frame.control_center_y, &result.reason);
    // 持Aim键已经表达交火意图。当前真实确认目标可在追入准星前启动制动，
    // 避免先追入框、再串行等待整段急停；独立扳机仍按自己的当前几何和停稳资格开火。
    // 未锁定沿用原准星入框准入，滑行/域外/低置信轨迹不能提前接管方向键。
    // 只允许准星已经紧贴目标框边缘时提前制动（5% ROI ≈ 16px）：避免准星离目标较远
    // （如 30~40px 外）或横向扫过目标附近时提前锁死方向键。
    const float margin_ratio = frame.is_sniper ? 0.50f : 0.05f;
    const float early_margin = margin_ratio * static_cast<float>(std::min(frame.roi_width, frame.roi_height));
    const bool near_target = frame.roi_width > 0 && frame.roi_height > 0 &&
        frame.control_center_x >= selected.target.x1 - early_margin &&
        frame.control_center_x <= selected.target.x2 + early_margin &&
        frame.control_center_y >= selected.target.y1 - early_margin &&
        frame.control_center_y <= selected.target.y2 + early_margin;
    if (result.admission_until == std::chrono::steady_clock::time_point{} &&
        frame.lock_active && selected.range_allows_control && near_target &&
        selected.target.state == TrackState::CONFIRMED && !selected.target.predicted &&
        std::isfinite(selected.target.confidence) && selected.target.confidence >= config.high_confidence) {
        result.admission_until = result.tracking_until;
        result.reason = AutoStopBlockReason::NONE;
    }
    return result;
}

// 同一生产入口维护 observation 时间基准及连续性；不重新判定 Capture 的映射质量。
class RuntimeObservationClock {
public:
    bool apply(const FrameTiming& timing, AimFrame& frame) noexcept {
        frame.sequence = timing.sequence;
        frame.captured_at = timing.source_time_timing_valid
            ? timing.source_time_at : timing.captured_at;
        const bool basis_changed = timing.source_time_timing_valid != uses_source_time_ ||
            (timing.source_time_timing_valid &&
             timing.source_clock_session_id != source_clock_session_id_);
        const bool time_not_increasing =
            last_observation_at_ != std::chrono::steady_clock::time_point{} &&
            frame.captured_at <= last_observation_at_;
        uses_source_time_ = timing.source_time_timing_valid;
        source_clock_session_id_ = uses_source_time_
            ? timing.source_clock_session_id : 0;
        last_observation_at_ = frame.captured_at;
        return basis_changed || time_not_increasing;
    }

private:
    bool uses_source_time_ = false;
    std::uint64_t source_clock_session_id_ = 0;
    std::chrono::steady_clock::time_point last_observation_at_{};
};

inline RuntimeFrameTimingEvidence make_frame_timing_evidence(
        const FrameTiming& timing, const AimFrame& aim_frame,
        bool control_timing_valid) noexcept {
    RuntimeFrameTimingEvidence evidence;
    evidence.source_sequence = timing.source_sequence;
    evidence.source_sequence_valid = timing.source_sequence_valid;
    evidence.source_timecode = timing.source_timecode;
    evidence.source_timecode_valid = timing.source_timecode_valid;
    evidence.source_timestamp = timing.source_timestamp;
    evidence.source_timestamp_valid = timing.source_timestamp_valid;
    const auto set_time = [](auto at, bool available,
                             std::int64_t& value, bool& valid) {
        valid = available && at != std::chrono::steady_clock::time_point{};
        if (valid) {
            value = std::chrono::duration_cast<std::chrono::nanoseconds>(
                at.time_since_epoch()).count();
        }
    };
    set_time(timing.source_time_at, timing.source_time_timing_valid,
             evidence.source_steady_ns, evidence.source_steady_valid);
    set_time(timing.captured_at, true,
             evidence.capture_steady_ns, evidence.capture_steady_valid);
    // 检测失败时AimFrame没有被消费，不能把source/capture时刻冒充Aim输入。
    set_time(aim_frame.captured_at, control_timing_valid,
             evidence.observation_steady_ns, evidence.observation_steady_valid);
    set_time(aim_frame.control_at, control_timing_valid,
             evidence.control_steady_ns, evidence.control_steady_valid);
    return evidence;
}

inline bool class_id_configured(
        std::span<const int> class_ids, int class_id) noexcept {
    return std::find(class_ids.begin(), class_ids.end(), class_id) !=
           class_ids.end();
}

inline void summarize_detections(
        std::span<const Detection> detections,
        const AimConfig& aim_config,
        RuntimePipelineSample& sample) noexcept {
    for (const Detection& detection : detections) {
        const float confidence = std::clamp(detection.confidence, 0.0f, 1.0f);
        if (sample.detection_sample_count < sample.detection_samples.size()) {
            RuntimeDetectionSample& entry =
                sample.detection_samples[sample.detection_sample_count++];
            entry.class_id = detection.class_id;
            entry.x1 = detection.x1;
            entry.y1 = detection.y1;
            entry.x2 = detection.x2;
            entry.y2 = detection.y2;
            entry.confidence = confidence;
        }
        if (detection.class_id >= 0 &&
            static_cast<std::size_t>(detection.class_id) <
                kRuntimeReportedClassCount) {
            const std::size_t class_index =
                static_cast<std::size_t>(detection.class_id);
            ++sample.detection_count_by_class[class_index];
            sample.max_confidence_by_class[class_index] = std::max(
                sample.max_confidence_by_class[class_index], confidence);
        }
        // 与 Aim 保持相同的头部优先语义；身体列表为空时，非头部类别
        // 均可作为身体候选。原始 class_id 同时保留在上方固定类别槽中。
        if (class_id_configured(
                aim_config.head_class_ids, detection.class_id)) {
            ++sample.head_detection_count;
            sample.max_head_confidence =
                std::max(sample.max_head_confidence, confidence);
        } else if (aim_config.person_class_ids.empty() ||
                   class_id_configured(
                       aim_config.person_class_ids, detection.class_id)) {
            ++sample.person_detection_count;
            sample.max_person_confidence =
                std::max(sample.max_person_confidence, confidence);
        }
    }
}

template <typename T, std::size_t Capacity>
class BoundedSampleRing final {
    static_assert(Capacity > 0, "诊断环容量必须大于零");

public:
    struct PendingToken {
        std::size_t index = 0;
        std::uint64_t generation = 0;

        explicit operator bool() const noexcept {
            return generation != 0;
        }
    };

    bool push(const T& sample) noexcept {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            append_locked(sample, true);
            return true;
        } catch (...) {
            return false;
        }
    }

    // 探针样本先占用固定槽但暂不对消费者可见。Pipeline 完成本帧全部
    // Snapshot 收尾后再 finalize，同帧 service-tail 才不会使用上一帧数据。
    PendingToken push_pending(const T& sample) noexcept {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            return append_locked(sample, false);
        } catch (...) {
            return {};
        }
    }

    template <typename Finalizer>
    bool finalize(PendingToken token, Finalizer&& finalizer) noexcept {
        static_assert(
            std::is_nothrow_invocable_v<Finalizer, T&>,
            "诊断环 finalizer 必须 noexcept，避免异常留下永久 pending 槽");
        if (!token) return false;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (token.index >= Capacity || !occupied_[token.index] ||
                ready_[token.index] ||
                generations_[token.index] != token.generation) {
                return false;
            }
            std::forward<Finalizer>(finalizer)(storage_[token.index]);
            ready_[token.index] = true;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool drain(std::vector<T>& output) noexcept {
        try {
            std::vector<T> drained;
            std::lock_guard<std::mutex> lock(mutex_);
            std::size_t ready_count = 0;
            while (ready_count < size_ &&
                   ready_[(read_index_ + ready_count) % Capacity]) {
                ++ready_count;
            }
            drained.reserve(ready_count);
            for (std::size_t index = 0; index < ready_count; ++index) {
                drained.push_back(storage_[(read_index_ + index) % Capacity]);
                const std::size_t slot = (read_index_ + index) % Capacity;
                ready_[slot] = false;
                occupied_[slot] = false;
            }
            read_index_ = (read_index_ + ready_count) % Capacity;
            size_ -= ready_count;
            output = std::move(drained);
            return true;
        } catch (...) {
            return false;
        }
    }

    void reset() noexcept {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            read_index_ = 0;
            write_index_ = 0;
            size_ = 0;
            dropped_ = 0;
            // 代际跨 reset 保持单调；否则旧会话 token 可能与新会话同槽
            // 的新 token 发生 ABA，误 finalize 尚未完成的新样本。
            ready_.fill(false);
            occupied_.fill(false);
            generations_.fill(0);
        } catch (...) {
        }
    }

    std::uint64_t dropped() const noexcept {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            return dropped_;
        } catch (...) {
            return 0;
        }
    }

private:
    PendingToken append_locked(const T& sample, bool ready) {
        if (size_ == Capacity) {
            ready_[read_index_] = false;
            occupied_[read_index_] = false;
            read_index_ = (read_index_ + 1) % Capacity;
            --size_;
            ++dropped_;
        }
        storage_[write_index_] = sample;
        ++next_generation_;
        if (next_generation_ == 0) ++next_generation_;
        generations_[write_index_] = next_generation_;
        ready_[write_index_] = ready;
        occupied_[write_index_] = true;
        const PendingToken token{write_index_, next_generation_};
        write_index_ = (write_index_ + 1) % Capacity;
        ++size_;
        return token;
    }

    mutable std::mutex mutex_;
    std::array<T, Capacity> storage_{};
    std::array<std::uint64_t, Capacity> generations_{};
    std::array<bool, Capacity> ready_{};
    std::array<bool, Capacity> occupied_{};
    std::size_t read_index_ = 0;
    std::size_t write_index_ = 0;
    std::size_t size_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t next_generation_ = 0;
};

enum class FramePublishResult : std::uint8_t {
    PUBLISHED,
    INVALID,
    STOPPED,
    INTERNAL_ERROR,
};

class LatestFrameQueue {
public:
    LatestFrameQueue();

    std::array<std::shared_ptr<CapturedFrame>, 3>
        initialization_slots() noexcept;
    std::shared_ptr<CapturedFrame> acquire_write() noexcept;
    FramePublishResult publish(
        const std::shared_ptr<CapturedFrame>& frame,
        std::chrono::steady_clock::time_point probe_started = {}) noexcept;
    std::shared_ptr<const CapturedFrame> wait_latest(
        std::uint64_t last_sequence,
        const std::atomic<bool>& stop_requested,
        std::uint64_t* overwritten_frames_at_consume = nullptr) noexcept;
    // 旁路借用不推进Pipeline消费水位；调用方只短持引用并自行复制CPU像素。
    std::shared_ptr<const CapturedFrame> peek_latest() const noexcept;
    void stop() noexcept;
    void reset() noexcept;
    std::uint64_t overwritten_frames() const noexcept;

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::array<std::shared_ptr<CapturedFrame>, 3> pool_;
    std::shared_ptr<CapturedFrame> latest_;
    std::uint64_t consumed_sequence_ = 0;
    std::uint64_t overwritten_frames_ = 0;
    bool stopped_ = false;
};

struct CaptureFramePublishOutcome {
    CaptureStatus capture_status = CaptureStatus::CLOSED;
    std::optional<FramePublishResult> frame_publish_result;
};

// Capture loop 的单帧系统边界：调用公有 ICapture，固化可选阶段耗时，
// 再把 FRAME 交给 Runtime 最新帧队列。发布成功计数由该对象独占维护，
// 避免调用者把 Capture 的 FRAME 状态误当成已进入 Pipeline 的帧。
class CaptureFramePublisher {
public:
    explicit CaptureFramePublisher(LatestFrameQueue& queue) noexcept;

    CaptureFramePublishOutcome capture_and_publish(
        ICapture& capture,
        const std::shared_ptr<CapturedFrame>& frame,
        bool probes_enabled) noexcept;
    std::uint64_t published_frames() const noexcept;

private:
    LatestFrameQueue& queue_;
    std::uint64_t published_frames_ = 0;
};

struct PreviewStats {
    bool enabled = false;
    std::uint64_t sampled_frames = 0;
    std::uint64_t dropped_frames = 0;
};

class RuntimePreviewChannel {
public:
    RuntimePreviewChannel();

    bool set_enabled(bool enabled) noexcept;
    bool enabled() const noexcept;
    bool should_sample(std::chrono::steady_clock::time_point now) const noexcept;
    // 用户启用选择与 Runtime 会话活动状态分离。停止或故障时关闭会话，
    // 可以保留 UI 开关和预分配缓冲，但任何在途旧帧都不得再次发布。
    void set_session_active(bool active) noexcept;
    // 报告必须拿到清零前的会话统计。该操作在同一把锁内捕获计数并关闭
    // 会话，避免 stop() 先清零再读取得到矛盾的零值。
    PreviewStats finish_session() noexcept;
    bool publish(
        const cv::Mat& bgr,
        std::uint64_t sequence,
        float control_center_x,
        float control_center_y,
        DetectionStatus detection_status,
        AimStatus aim_status,
        std::span<const Detection> detections,
        const AimResult& aim_result,
        std::chrono::steady_clock::time_point now) noexcept;
    std::shared_ptr<const RuntimePreviewFrame> latest() noexcept;
    PreviewStats stats() const noexcept;

private:
    struct Slot;

    bool prepare_slots() noexcept;

    mutable std::mutex mutex_;
    std::array<std::shared_ptr<Slot>, 3> pool_;
    std::shared_ptr<Slot> latest_;
    // 成功发布和无空闲槽的失败尝试都推进采样时钟，确保消费者阻塞时
    // Pipeline 也只会每 100 ms 做一次槽检查，不退化为逐帧争锁。
    std::chrono::steady_clock::time_point last_sampled_at_{};
    // 启停或 Runtime 会话重置时递增。颜色转换在锁外执行，代际号用于阻止
    // 上一代正在加工的图像在快速关闭并重新启用后混入新会话。
    std::uint64_t generation_ = 0;
    std::uint64_t consumed_sequence_ = 0;
    std::uint64_t sampled_frames_ = 0;
    std::uint64_t dropped_frames_ = 0;
    bool slots_prepared_ = false;
    bool session_active_ = false;
    bool enabled_ = false;
};

class SafetyGate {
public:
    void reset_session() noexcept;
    bool arm() noexcept;
    void disarm() noexcept;
    void set_input_health(bool healthy) noexcept;
    void set_hold(bool active) noexcept;
    void emergency_stop() noexcept;
    void block_visual_output() noexcept;
    void set_grenade_suspended(bool suspended) noexcept;
    bool grenade_suspended() const noexcept;
    void set_movement_suspended(bool suspended) noexcept;
    bool movement_suspended() const noexcept;
    bool reset_emergency() noexcept;
    bool can_dispatch() const noexcept;
    // 辅助请求不依赖 Aim 按住键，但仍必须经过同一全局武装与输入门。
    bool can_dispatch_auxiliary() const noexcept;
    bool can_dispatch_recoil() const noexcept;
    bool visual_output_blocked() const noexcept;
    bool input_healthy() const noexcept;
    bool output_armed() const noexcept;
    bool hold_active() const noexcept;
    bool emergency_stopped() const noexcept;

private:
    std::atomic<bool> input_healthy_{false};
    std::atomic<bool> armed_{false};
    std::atomic<bool> hold_active_{false};
    std::atomic<bool> emergency_stopped_{false};
    std::atomic<bool> visual_output_blocked_{false};
    std::atomic<bool> grenade_suspended_{false};
    std::atomic<bool> movement_suspended_{false};
};

} // namespace runtime::detail

#endif // RUNTIME_INTERNAL_H
