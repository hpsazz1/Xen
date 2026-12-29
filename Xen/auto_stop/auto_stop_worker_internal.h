#ifndef AUTO_STOP_WORKER_INTERNAL_H
#define AUTO_STOP_WORKER_INTERNAL_H

#include "auto_stop/auto_stop_worker.h"
#include "auto_stop/stop_driver_internal.h"
#include "log/log.h"
#include "weapon/weapon_movement.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace auto_stop_worker::detail {

using Clock = std::chrono::steady_clock;

// 检测线程明确报告目标丢失后，已接管的制动在短窗口内保持，避免单帧闪烁反复取消/重启。
// 只延迟取消和方向归还；目标期限本身不续期，因此不授予估计完成编号或开火资格。
// 80ms 覆盖检测器实际短时丢框（实测 LOST 段 p90 29ms、max 31ms），避免制动被
// 反复撤销后再请求，造成“反复急停/不开枪”。代价是真丢失时多保持约 40ms。
inline constexpr auto kTrackingTargetHold = std::chrono::milliseconds(80);

class CycleTimerPeriod final {
public:
    explicit CycleTimerPeriod(bool enabled) noexcept;
    ~CycleTimerPeriod();
    CycleTimerPeriod(const CycleTimerPeriod&) = delete;
    CycleTimerPeriod& operator=(const CycleTimerPeriod&) = delete;
private:
    bool acquired_ = false;
};

std::int64_t now_ns() noexcept;
std::uint8_t held_wasd(const InputSnapshot& input) noexcept;
bool ak47_threshold_speed_valid(const AutoStopSnapshot& state, std::uint64_t input_sequence) noexcept;

enum class AutoStopRunMode {
    NONE,
    TARGET_ESTIMATED,
    MANUAL_RELEASE,
    MASK_ONLY,
    CORRECTED_CYCLE,
};

struct RunStepState {
    bool hud_followup_ready = false;
    bool input_ok = false;
    bool events_ok = false;
    std::uint8_t released_axes = 0;
    std::int64_t release_event_ns = 0;
    bool manual_input_changed = false;
    bool moving_direction_changed = false;
    bool clean_first_edge = false;
    std::int64_t first_edge_ns = 0;
    std::uint8_t edge_mask = 0;
    std::uint64_t before_batch = 0;
    bool latched_fault = false;
    bool weapon_ready = false;
    bool session_ready = false;
    bool recovery_pending = false;
    bool request_eligible = false;
    bool hotkey_priority = false;
};

} // namespace auto_stop_worker::detail

class AutoStopWorker::Impl {
public:
    using Clock = auto_stop_worker::detail::Clock;
    using RunStepState = auto_stop_worker::detail::RunStepState;

    struct RunContext {
        Impl& self;
        std::unique_lock<std::timed_mutex> output;
        WasdInputHistory history{};
        WasdMotionIntent intent{};
        WasdEventCursor cursor{};
        detail::StopDriver controller;
        InputSnapshot input{};
        std::uint64_t active_id = 0, active_generation = 0, active_input_epoch = 0;
        std::uint64_t last_traced_request = 0;
        AutoStopTargetEvidence active_target_evidence{};
        std::uint8_t software_mask = 0, original_mask = 0;
        bool debt = false, estimated = false, independent = false, target_consumed = false;
        bool independent_acquired = false;
        bool manual_release = false;
        std::uint8_t release_armed_mask = 0;
        bool mask_only = false, masked_hold = false;
        std::int64_t masked_zero_ack_ns = 0;
        Clock::time_point lease_end{};
        Clock::time_point estimated_at{};
        Clock::time_point estimated_outside_since{};
        // 仅 corrected_cycle_timing 使用：MOVING为真实横移（无软件覆盖），COUNTER/ZERO_WAIT为当前请求的固定时序。
        using CyclePhase = AutoStopCyclePhase;
        CyclePhase cycle_phase = CyclePhase::NONE;
        std::uint8_t cycle_dir_mask = 0;
        AutoStopCycleTiming cycle_profile{};
        std::uint64_t cycle_phase_request_id = 0;
        Clock::time_point cycle_deadline{}, cycle_next_shot{};
        std::uint64_t cycle_generation = 0, cycle_tracking_revision = 0;
        bool cycle_first_transition = false;
        bool cycle_from_resume = false;
        // 只有纠正循环自身创建的制动请求可以延续循环段。新激活、切枪或撤销后生成的新编号均从首段开始。
        std::uint64_t cycle_brake_id = 0;

        AutoStopExecutionEvent previous_input{}, previous_wasd{};
        std::uint64_t observed_input_generation = 0, observed_wasd_generation = 0;
        std::uint64_t reported_gap_generation = 0;
        bool previous_input_gap = false;
        Clock::time_point last_block_log{};
        AutoStopBlockReason logged_reason = AutoStopBlockReason::NONE;
        bool have_block_log = false;
        std::uint64_t reported_block_generation = 0;
        AutoStopBlockReason reported_block_reason = AutoStopBlockReason::NONE;
        AutoStopStatus reported_status = AutoStopStatus::DISABLED;
        std::array<bool, 256> previous_release_keys{};
        bool calibrated = false;
        std::uint64_t observed_left_release_epoch = 0;

        explicit RunContext(Impl& owner);

        auto_stop_worker::detail::AutoStopRunMode active_mode() const noexcept;
        void report_hud();
        AutoStopExecutionEvent make_event(AutoStopExecutionKind kind, const char* reason = "none");
        void emit(AutoStopExecutionKind kind, const char* reason = "none");
        AutoStopExecutionEvent backend_begin(AutoStopBackendAction action, std::uint8_t command_mask,
                                             std::uint64_t command_id, std::int64_t started);
        void backend_result(AutoStopExecutionEvent event, const KeyboardReceipt& result);
        void trace_input();
        void trace_wasd(const WasdEvent& input_event);
        void report_block();
        void release_reservation();
        void mark_estimated();
        bool reserve();
        bool clean();
        bool normal_cancellation(bool target_only = false);
        bool tracking_loss_hold(Clock::time_point check_now = Clock::now());
        void clear_cycle_state();
        bool cancel_active(bool force_fault, const char* reason, bool normal_activation_release = false,
                           bool cycle_resume = false, bool manual_finished = false, bool ordinary_transition = false,
                           bool direction_transition = false, bool rescue_input = false);
        bool resolve_cycle_timing(std::uint8_t dir_mask, AutoStopCycleTiming& output_timing) noexcept;
        void install_masks();
        bool send_cycle_mask(std::uint8_t mask, Clock::time_point& ack_time);
        void update_shadow(std::int64_t now, bool current_input);

        // 循环主步骤 (auto_stop_worker_loop.cpp)
        bool handle_movement_blocked();
        bool handle_weapon_without_stop();
        bool handle_rescue_edge(RunStepState& step);
        void handle_manual_release(RunStepState& step);
        bool handle_cycle_resume(const RunStepState& step);
        bool handle_cycle_moving(RunStepState& step);
        void handle_new_request(const RunStepState& step);
        void handle_cycle_counter_wait();
        void handle_active_execution(RunStepState& step);
        void run_loop() noexcept;
    };

    Impl(std::shared_ptr<IMouseController> device, std::shared_ptr<AutoStopOutputArbiter> gate,
        std::function<bool()> permission)
        : mouse(std::move(device)), arbiter(std::move(gate)), allowed(std::move(permission)) {}

    std::shared_ptr<IMouseController> mouse;
    std::shared_ptr<AutoStopOutputArbiter> arbiter;
    std::function<bool()> allowed;
    std::function<std::uint64_t()> allocate_request;
    std::function<source_context::SourceContextSnapshot()> source_context;
    source_context::SourceContextSnapshot previous_source;
    bool source_seen = false;
    std::function<AutoStopWeaponContext()> weapon_context;
    bool weapon_context_seen = false;
    std::uint64_t normal_weapon_generation = 0, normal_target_generation = 0, tracked_request_id = 0;
    Clock::time_point target_until{}, tracking_target_until{}, target_lost_since{};
    std::atomic<std::uint64_t> manual_fire_id{0};
    AutoStopBlockReason target_reason = AutoStopBlockReason::NO_TARGET;
    AutoStopConfig config;
    int command_timeout_ms = 300;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stopping{false}, paused{false};
    std::atomic<bool> movement_suspended{false}, movement_transition{false};
    std::uint64_t movement_generation = 0;
    bool movement_ready = false, movement_prior_recovery_pending = false;
    bool movement_blocked() const noexcept {
        return movement_suspended.load(std::memory_order_acquire) ||
            movement_transition.load(std::memory_order_acquire);
    }
    std::atomic<std::uint64_t> cancel_generation{0};
    std::atomic<std::uint64_t> left_button_release_epoch{0};
    bool starting = false, running = false, fault = false;
    std::uint64_t pending_id = 0, last_request_id = 0, submitted_generation = 0;
    Clock::time_point submitted_at;
    AutoStopSnapshot state;
    std::uint64_t estimated_id = 0, estimated_generation = 0;
    std::uint64_t resume_id = 0, resume_generation = 0;
    Clock::time_point resume_not_before{}, movement_not_before{};
    bool resume_corrected_cycle = false;
    Clock::time_point stationary_up{}, stationary_next{};
    std::uint64_t stationary_generation = 0;
    // 站定窗口和无请求编号的横移也要记住两次轮询之间的跟踪断点。
    std::uint64_t tracking_revision = 0;
    WasdEventCursor stationary_cursor{};
    bool trigger_idle = false;
    WasdEventCursor trigger_idle_cursor;
    std::uint64_t trigger_idle_generation = 0;
    AutoStopTargetEvidence target_evidence, tracking_target_evidence;

    using ExecutionPage = std::array<AutoStopExecutionEvent, kAutoStopExecutionCapacity>;
    struct ExecutionReader {
        std::unique_ptr<ExecutionPage> staged = std::make_unique<ExecutionPage>();
        ExecutionPage history{};
        std::uint64_t copied = 0;
    };
    std::mutex execution_mutex;
    std::unique_ptr<ExecutionPage> execution_page = std::make_unique<ExecutionPage>();
    std::uint64_t execution_sequence = 0;
    std::mutex reader_mutex;
    std::unique_ptr<ExecutionReader> reader;
    std::atomic<bool> diagnostics_enabled{false};
    std::atomic<std::uint64_t> execution_generation{0};
    std::atomic<std::uint64_t> backend_call_sequence{0};

    void append_execution_locked(AutoStopExecutionEvent event) noexcept;
    void record(AutoStopExecutionEvent event) noexcept;
    void execution_context_locked(AutoStopExecutionEvent& event) const noexcept;
    void publish(AutoStopStatus status);
    bool release_key_held(const InputSnapshot& input) const noexcept;
    bool weapon_permission() noexcept;
    bool permission(const InputSnapshot& input) noexcept;
    bool source_permission() noexcept;
    bool manual_permission(const InputSnapshot& input) noexcept;
    void invalidate_tracking_locked(Clock::time_point now) noexcept;
    bool session_permission(bool require_target) noexcept;
    void receipt(const KeyboardReceipt& result, std::int64_t started);
    void run() noexcept;
};

#endif // AUTO_STOP_WORKER_INTERNAL_H
