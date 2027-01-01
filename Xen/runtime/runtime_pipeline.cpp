#include "runtime/runtime_impl_internal.h"
#include "runtime/collection_frame_internal.h"
#include "runtime/team_filter_internal.h"
#include "runtime/weapon_context_internal.h"
#include "detector/scope_crosshair_guard_internal.h"
#include "log/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

void Runtime::Impl::capture_loop() noexcept {
    const bool probes_enabled = config.runtime.enable_performance_probes;
    runtime::detail::CaptureFramePublisher frame_publisher(frame_queue);
    while (!stop_requested.load(std::memory_order_acquire)) {
        auto write_slot = frame_queue.acquire_write();
        if (!write_slot) {
            std::this_thread::yield();
            continue;
        }
        const auto outcome = frame_publisher.capture_and_publish(
            *capture, write_slot, probes_enabled);
        const CaptureStatus capture_status = outcome.capture_status;
        if (capture_status == CaptureStatus::FRAME) {
            if (!outcome.frame_publish_result ||
                *outcome.frame_publish_result ==
                    runtime::detail::FramePublishResult::INTERNAL_ERROR) {
                fail_runtime("Runtime 帧队列发布失败");
                return;
            }
            if (*outcome.frame_publish_result ==
                runtime::detail::FramePublishResult::INVALID) {
                fail_runtime("Capture 返回不符合 Runtime 契约的 FRAME");
                return;
            }
            if (*outcome.frame_publish_result ==
                runtime::detail::FramePublishResult::STOPPED) {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            ++fps_frame_count;
            const double elapsed =
                std::chrono::duration<double>(now - fps_started).count();
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.capture_status = capture_status;
            current_snapshot.captured_frames =
                frame_publisher.published_frames();
            current_snapshot.last_profile.capture_ms =
                write_slot->timing.capture_ms;
            current_snapshot.source_dropped_frames =
                write_slot->timing.source_dropped_frames;
            current_snapshot.duplication_recoveries =
                write_slot->timing.duplication_recoveries;
            current_snapshot.transport_dropped_frames =
                write_slot->timing.transport_dropped_frames;
            current_snapshot.transport_invalid_packets =
                write_slot->timing.transport_invalid_packets;
            current_snapshot.source_received_frames =
                write_slot->timing.source_received_frames;
            current_snapshot.source_sequence =
                write_slot->timing.source_sequence;
            current_snapshot.source_sequence_valid =
                write_slot->timing.source_sequence_valid;
            current_snapshot.source_fps = write_slot->timing.source_fps;
            current_snapshot.source_timecode =
                write_slot->timing.source_timecode;
            current_snapshot.source_timecode_valid =
                write_slot->timing.source_timecode_valid;
            current_snapshot.source_timestamp =
                write_slot->timing.source_timestamp;
            current_snapshot.source_timestamp_valid =
                write_slot->timing.source_timestamp_valid;
            current_snapshot.encoded_width = write_slot->encoded_width;
            current_snapshot.encoded_height = write_slot->encoded_height;
            current_snapshot.source_width = write_slot->source_width;
            current_snapshot.source_height = write_slot->source_height;
            current_snapshot.capture_roi_width = write_slot->width;
            current_snapshot.capture_roi_height = write_slot->height;
            current_snapshot.capture_roi_x = write_slot->roi_x;
            current_snapshot.capture_roi_y = write_slot->roi_y;
            current_snapshot.source_pixels_per_pixel_x =
                write_slot->source_pixels_per_pixel_x;
            current_snapshot.source_pixels_per_pixel_y =
                write_slot->source_pixels_per_pixel_y;
            if (elapsed >= 1.0) {
                current_snapshot.capture_fps =
                    static_cast<double>(fps_frame_count) / elapsed;
                fps_started = now;
                fps_frame_count = 0;
            }
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            current_snapshot.capture_status = capture_status;
        }
        if (capture_status == CaptureStatus::NO_FRAME) continue;
        fail_runtime(capture->last_error().empty()
            ? "Capture 运行失败" : capture->last_error());
        return;
    }
}

Runtime::Impl::SnapshotUpdateResult Runtime::Impl::update_pipeline_snapshot(
        const CapturedFrame& frame,
        std::uint64_t frame_detector_generation,
        const PipelineProfile& profile,
        const RuntimeServiceProfile& service,
        std::uint64_t sample_overwritten_frames,
        const AimResult& aim_result,
        std::span<const Detection> detections,
        const AimFrame& aim_frame,
        float aim_control_center_x,
        float aim_control_center_y,
        MouseStatus mouse_status,
        bool mouse_sent,
        bool aim_lock_active,
        std::uint32_t filtered_phantom_heads) {
    SnapshotUpdateResult result;
    const bool probes_enabled = config.runtime.enable_performance_probes;
    const auto snapshot_started = probes_enabled
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    const auto preview_stats = preview_channel.stats();
    const auto snapshot_lock_requested = probes_enabled
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    std::unique_lock<std::mutex> lock(snapshot_mutex);
    if (probes_enabled) {
        result.snapshot_lock_wait_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                snapshot_lock_requested).count();
    }
    current_snapshot.last_sequence = frame.timing.sequence;
    current_snapshot.last_profile = profile;
    current_snapshot.detection_status = profile.detector.status;
    current_snapshot.aim_status = aim_result.status;
    current_snapshot.mouse_status = mouse_status;
    current_snapshot.last_aim = aim_result;
    const std::uint64_t runtime_overwritten_frames =
        frame_queue.overwritten_frames();
    current_snapshot.overwritten_frames = runtime_overwritten_frames;
    ++current_snapshot.processed_frames;
    if (profile.detector.status != DetectionStatus::SUCCESS ||
        aim_result.status != AimStatus::SUCCESS) {
        ++current_snapshot.failed_frames;
    }
    if (mouse_sent) ++current_snapshot.mouse_commands;
    current_snapshot.filtered_phantom_head_count += filtered_phantom_heads;
    current_snapshot.output_armed = safety_gate.output_armed();
    current_snapshot.visual_output_blocked = safety_gate.visual_output_blocked();
    current_snapshot.input_healthy = safety_gate.input_healthy();
    current_snapshot.aim_hold_active = safety_gate.hold_active();
    current_snapshot.emergency_stopped =
        safety_gate.emergency_stopped();

    const auto debug_ring_started = probes_enabled
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    // 重载可以在旧帧推理完成后、收尾发布前切换模型并重新开启报告。
    // 与模型切换共用 snapshot_mutex 校验归属，旧帧仍更新基本处理计数，
    // 但不能进入新模型分段；不把 Detector 锁延长到 Aim/Mouse 收尾。
    if (diagnostics_enabled &&
        frame_detector_generation == current_snapshot.detector_generation) {
        RuntimePipelineSample sample;
        sample.sequence = frame.timing.sequence;
        sample.aim_observation_epoch = aim_frame.observation_epoch;
        sample.background_motion_x = aim_frame.background_motion_x;
        if (profile.control_timing_valid) sample.aim_motion.capture(aim_frame);
        sample.frame_timing = runtime::detail::make_frame_timing_evidence(
            frame.timing, aim_frame, profile.control_timing_valid);
        sample.geometry.encoded_width = frame.encoded_width;
        sample.geometry.encoded_height = frame.encoded_height;
        sample.geometry.source_width = frame.source_width;
        sample.geometry.source_height = frame.source_height;
        sample.geometry.roi_width = frame.width;
        sample.geometry.roi_height = frame.height;
        sample.geometry.roi_x = frame.roi_x;
        sample.geometry.roi_y = frame.roi_y;
        sample.geometry.source_pixels_per_pixel_x =
            frame.source_pixels_per_pixel_x;
        sample.geometry.source_pixels_per_pixel_y =
            frame.source_pixels_per_pixel_y;
        sample.profile = profile;
        sample.capture_stages = frame.timing.capture_stages;
        sample.service = service;
        sample.source_dropped_frames = frame.timing.source_dropped_frames;
        sample.transport_dropped_frames =
            frame.timing.transport_dropped_frames;
        sample.transport_invalid_packets =
            frame.timing.transport_invalid_packets;
        sample.runtime_overwritten_frames = sample_overwritten_frames;
        sample.detection_status = profile.detector.status;
        sample.aim_status = aim_result.status;
        sample.mouse_status = mouse_status;
        sample.mouse_sent = mouse_sent;
        sample.aim_lock_active = aim_lock_active;
        sample.aim_control_center_x = aim_control_center_x;
        sample.aim_control_center_y = aim_control_center_y;
        sample.aim_acquisition_range_radius =
            aim_result.acquisition_range_radius;
        sample.aim_active_range_radius = aim_result.active_range_radius;
        sample.aim_has_target = aim_result.has_target;
        sample.aim_has_command = aim_result.has_command;
        sample.aim_range_locked = aim_result.range_locked;
        sample.aim_range_allows_control = aim_result.range_allows_control;
        sample.aim_target = aim_result.target;
        sample.aim_control = aim_result.control;
        sample.aim_command = aim_result.command;
        if (aim_result.has_target) {
            sample.aim_base_point_inside_box =
                aim_result.target.base_aim_x >= aim_result.target.x1 &&
                aim_result.target.base_aim_x <= aim_result.target.x2 &&
                aim_result.target.base_aim_y >= aim_result.target.y1 &&
                aim_result.target.base_aim_y <= aim_result.target.y2;
            sample.aim_prediction_point_outside_box =
                aim_result.target.lead_active &&
                (aim_result.target.aim_x < aim_result.target.x1 ||
                 aim_result.target.aim_x > aim_result.target.x2 ||
                 aim_result.target.aim_y < aim_result.target.y1 ||
                 aim_result.target.aim_y > aim_result.target.y2);
        }
        if (aim_result.has_command) {
            const double desired_x =
                (aim_result.target.aim_x - aim_control_center_x) *
                frame.source_pixels_per_pixel_x *
                config.aim.counts_per_pixel_x;
            const double desired_y =
                (aim_result.target.aim_y - aim_control_center_y) *
                frame.source_pixels_per_pixel_y *
                config.aim.counts_per_pixel_y;
            const double command_x = aim_result.command.dx_counts;
            const double command_y = aim_result.command.dy_counts;
            const double error_magnitude = std::hypot(
                (aim_result.target.aim_x - aim_control_center_x) *
                    frame.source_pixels_per_pixel_x,
                (aim_result.target.aim_y - aim_control_center_y) *
                    frame.source_pixels_per_pixel_y);
            const double hold_band = std::max(
                2.0, static_cast<double>(config.aim.deadzone_pixels) * 1.5);
            const double effective_max_counts = aim_frame.is_sniper
                ? std::max(config.aim.max_counts_per_frame, 22.0f)
                : config.aim.max_counts_per_frame;
            sample.aim_command_toward_target =
                (error_magnitude <= hold_band ||
                 command_x * desired_x + command_y * desired_y > 0.0) &&
                std::hypot(command_x, command_y) <=
                    effective_max_counts + 0.001;
        }
        if (profile.detector.status == DetectionStatus::SUCCESS) {
            runtime::detail::summarize_detections(
                detections, config.aim, sample);
        }
        if (probes_enabled) {
            result.pending_token = debug_samples.push_pending(sample);
        } else {
            debug_samples.push(sample);
        }
        current_snapshot.debug_samples_dropped = debug_samples.dropped();
    }
    if (probes_enabled) {
        result.debug_ring_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                debug_ring_started).count();
    }
    current_snapshot.preview_enabled = preview_stats.enabled;
    current_snapshot.preview_sampled_frames =
        preview_stats.sampled_frames;
    current_snapshot.preview_dropped_frames =
        preview_stats.dropped_frames;

    const auto profile_window_started = probes_enabled
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    latency_window.observe(profile, aim_result.status, mouse_status, mouse_sent);
    const auto& pipeline_latency = latency_window.pipeline();
    const auto& control_latency = latency_window.control();
    current_snapshot.pipeline_p50_ms = pipeline_latency.p50;
    current_snapshot.pipeline_p95_ms = pipeline_latency.p95;
    current_snapshot.control_latency_available = control_latency.count != 0;
    current_snapshot.control_latency_sample_count = control_latency.count;
    current_snapshot.control_latency_last_ms = control_latency.last;
    current_snapshot.control_latency_p50_ms = control_latency.p50;
    current_snapshot.control_latency_p95_ms = control_latency.p95;
    if (probes_enabled) {
        result.profile_window_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                profile_window_started).count();
    }
    // 两阶段样本完成前保留同一关闭边界，避免封尾漏读后污染下一段。
    if (result.pending_token) result.publication_lock = std::move(lock);
    else lock.unlock();
    if (probes_enabled) {
        result.snapshot_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - snapshot_started)
                .count();
    }
    return result;
}

void Runtime::Impl::pipeline_loop() noexcept {
    // start 在创建线程前分配代次；stop 回收本线程前不会启动下一代 Runtime。
    const auto frame_runtime_generation = runtime_generation;
    std::uint64_t last_sequence = 0;
    runtime::detail::RuntimeObservationClock observation_clock;
    runtime::detail::CameraMotionEstimator camera_motion;
    struct CameraMotionAsyncWorker {
        runtime::detail::CameraMotionEstimator& estimator;
        std::mutex mutex;
        std::condition_variable cv;
        const CapturedFrame* job_captured = nullptr;
        const AimFrame* job_meta = nullptr;
        bool job_clock_reset = false;
        bool job_pending = false;
        bool job_done = true;
        bool stop = false;
        std::thread worker;

        explicit CameraMotionAsyncWorker(runtime::detail::CameraMotionEstimator& est)
            : estimator(est) {
            worker = std::thread([this]() noexcept {
                for (;;) {
                    const CapturedFrame* captured = nullptr;
                    const AimFrame* meta = nullptr;
                    bool clock_reset = false;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [this]() { return stop || job_pending; });
                        if (stop && !job_pending) return;
                        captured = job_captured;
                        meta = job_meta;
                        clock_reset = job_clock_reset;
                        job_pending = false;
                    }
                    estimator.prepare(*captured, *meta, clock_reset);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        job_done = true;
                    }
                    cv.notify_one();
                }
            });
        }
        ~CameraMotionAsyncWorker() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stop = true;
            }
            cv.notify_one();
            if (worker.joinable()) worker.join();
        }
        void start(const CapturedFrame* captured, const AimFrame* meta, bool clock_reset) noexcept {
            {
                std::lock_guard<std::mutex> lock(mutex);
                job_captured = captured;
                job_meta = meta;
                job_clock_reset = clock_reset;
                job_pending = true;
                job_done = false;
            }
            cv.notify_one();
        }
        void wait() noexcept {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this]() { return job_done; });
        }
    } bg_worker(camera_motion);
    runtime::detail::CollectionFrameGate collection_frame_gate;
    runtime::detail::AimWeaponSessionGate aim_weapon_session;
    runtime::detail::AimPartGate aim_part_gate;
    weapon::WeaponSnapshot last_sampled_weapon_snapshot;
    weapon::Clock::time_point last_sampled_weapon_at{};
    const auto sample_aim_weapon_session = [this, &aim_weapon_session, &last_sampled_weapon_snapshot, &last_sampled_weapon_at] {
        // 函数实参不保证从左到右求值；必须先读状态，再取用于有效期检查的时间。
        const auto current_weapon = config.gsi.enabled ? gsi_receiver->snapshot() : weapon::WeaponSnapshot{};
        const auto now = weapon::Clock::now();
        last_sampled_weapon_snapshot = current_weapon;
        last_sampled_weapon_at = now;
        const auto source = source_context::disabled_focused_snapshot();
        return aim_weapon_session.update(current_weapon, config.gsi.enabled, source, false,
            safety_gate.hold_active(), now, config.team_filter.enabled);
    };
    const bool probes_enabled = config.runtime.enable_performance_probes;
    std::chrono::steady_clock::time_point last_phantom_head_log_at{};
    std::chrono::steady_clock::time_point last_whiteout_log_at{};
    std::chrono::steady_clock::time_point last_smoke_log_at{};
    std::chrono::steady_clock::time_point last_molotov_log_at{};
    std::uint64_t last_aim_target_track_id = 0;
    std::uint64_t last_trigger_shot_command_id = 0;
    bool prev_physical_left_down = false;
    std::chrono::steady_clock::time_point last_pistol_shot_at{};
    cv::Mat gpu_readback_bgr;
    std::uint64_t gpu_readback_sequence = 0;
    bool gpu_readback_valid = false;
    while (!stop_requested.load(std::memory_order_acquire)) {
        std::uint64_t overwritten_frames_at_consume = 0;
        const auto frame = frame_queue.wait_latest(
            last_sequence, stop_requested,
            &overwritten_frames_at_consume);
        if (!frame) continue;
        last_sequence = frame->timing.sequence;
        const auto ensure_cpu_frame = [&](CapturedFrame& cpu_view) -> bool {
            if (frame->storage == CapturedFrameStorage::CPU_BGR) return true;
            if (gpu_readback_sequence != frame->timing.sequence) {
                gpu_readback_sequence = frame->timing.sequence;
                gpu_readback_valid = capture &&
                    capture->readback_frame(*frame, gpu_readback_bgr) &&
                    !gpu_readback_bgr.empty();
            }
            if (!gpu_readback_valid) return false;
            cpu_view = *frame;
            cpu_view.bgr = gpu_readback_bgr;
            cpu_view.bgr_storage.reset();
            cpu_view.native_storage.reset();
            cpu_view.native_synchronization.reset();
            cpu_view.native_fence.reset();
            cpu_view.native_fence_value = 0;
            cpu_view.storage = CapturedFrameStorage::CPU_BGR;
            return true;
        };
        const auto pipeline_started = std::chrono::steady_clock::now();
        PipelineProfile profile;
        profile.capture_ms = frame->timing.capture_ms;
        profile.source_time_basis = frame->timing.source_time_basis;
        profile.source_clock_status = frame->timing.source_clock_status;
        profile.source_clock_uncertainty_ms =
            frame->timing.source_clock_uncertainty_ms;
        profile.source_clock_round_trip_ms =
            frame->timing.source_clock_round_trip_ms;
        profile.source_clock_rate = frame->timing.source_clock_rate;
        profile.source_clock_mapping_age_ms =
            frame->timing.source_clock_mapping_age_ms;
        profile.source_clock_sample_count =
            frame->timing.source_clock_sample_count;
        profile.source_clock_session_id =
            frame->timing.source_clock_session_id;
        if (frame->timing.source_time_timing_valid) {
            profile.source_timing_valid = true;
            profile.source_to_capture_ms =
                std::chrono::duration<double, std::milli>(
                    frame->timing.captured_at -
                    frame->timing.source_time_at).count();
        }
        profile.queue_ms = std::chrono::duration<double, std::milli>(
            pipeline_started - frame->timing.captured_at).count();

        std::vector<Detection> detections;
        std::uint64_t frame_detector_generation = 0;
        bool bg_async_started = false;
        double bg_wait_ms = 0.0;
        runtime::detail::RuntimeObservationClock preview_clock = observation_clock;
        AimFrame bg_meta{};
        bool bg_clock_reset = false;
        if (aim_reset_requested.exchange(
                false, std::memory_order_acq_rel)) {
            aim->reset();
            camera_motion.reset();
            aim_part_gate.reset();
            last_aim_target_track_id = 0;
        }
        CapturedFrame scope_repaired_frame;
        cv::Mat scope_repaired_bgr;
        const CapturedFrame* infer_and_motion_frame = frame.get();
        auto scope_state = detector::detail::ScopeCrosshairState::UNSCOPED;
        if (frame->storage == CapturedFrameStorage::CPU_BGR) {
            const auto scope_guard =
                detector::detail::evaluate_and_repair_scope_crosshair(
                    frame->bgr, scope_repaired_bgr);
            scope_state = scope_guard.state;
            if (scope_state != detector::detail::ScopeCrosshairState::UNSCOPED &&
                !scope_repaired_bgr.empty()) {
                scope_repaired_frame = *frame;
                scope_repaired_frame.bgr = scope_repaired_bgr;
                infer_and_motion_frame = &scope_repaired_frame;
            }
            preview_clock = observation_clock;
            bg_clock_reset = preview_clock.apply(frame->timing, bg_meta);
            bg_meta.roi_width = frame->width;
            bg_meta.roi_height = frame->height;
            bg_meta.source_pixels_per_roi_pixel_x =
                static_cast<float>(frame->source_pixels_per_pixel_x);
            bg_meta.source_pixels_per_roi_pixel_y =
                static_cast<float>(frame->source_pixels_per_pixel_y);
            bg_worker.start(infer_and_motion_frame, &bg_meta, bg_clock_reset);
            bg_async_started = true;
        }
        {
            // profile() 必须与同一次 detect() 使用同一代 Detector；重载只会
            // 在两帧之间取得此锁并交换指针。
            std::lock_guard<std::mutex> lock(detector_mutex);
            if (frame->storage == CapturedFrameStorage::D3D11_BGRA8 ||
                frame->storage ==
                    CapturedFrameStorage::D3D11_BGRA8_DIRECTML) {
                detections = detector->detect_d3d11({
                    frame->native_storage,
                    frame->native_synchronization,
                    frame->native_fence,
                    frame->native_fence_value,
                    frame->width,
                    frame->height});
            } else {
                detections = detector->detect(infer_and_motion_frame->bgr);
            }
            profile.detector = detector->profile();
            frame_detector_generation = active_detector_generation;
        }
        if (bg_async_started) {
            const auto bg_wait_started = std::chrono::steady_clock::now();
            bg_worker.wait();
            bg_wait_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - bg_wait_started).count();
            if (profile.detector.status != DetectionStatus::SUCCESS) {
                camera_motion.discard_prepared();
            }
        }
        if (profile.detector.status != DetectionStatus::SUCCESS) {
            if (auto stop = auto_stop_worker.load()) {
                stop->publish_target({}); stop->publish_tracking_target({});
            }
            if (auto trigger = trigger_worker.load()) trigger->publish(std::make_shared<TriggerObservation>());
        }
        AimResult aim_result;
        AimFrame aim_frame;
        bool mouse_sent = false;
        double mouse_elapsed_ms = 0.0;
        std::uint32_t filtered_phantom_heads = 0;
        if (profile.detector.status == DetectionStatus::SUCCESS) {
            // WARMING→VALID 会从辅机 frame-ready 切到更早的 NDI
            // submission 时刻；source session 重启或拟合更新也可能让
            // 映射跳回。跨时间基准的旧轨迹不能混算 dt，先重置再消费。
            const auto frame_weapon_session = sample_aim_weapon_session();
            const bool aim_dispatch_requested =
                safety_gate.can_dispatch() && frame_weapon_session.allowed;
            runtime::detail::PreparedAimFrame prepared;
            if (bg_async_started) {
                observation_clock = preview_clock;
                prepared = runtime::detail::finalize_aim_frame_from_prepared(
                    std::move(bg_meta), bg_clock_reset, *frame, std::move(detections),
                    camera_motion, aim_dispatch_requested, bg_wait_ms);
            } else {
                CapturedFrame motion_cpu_frame;
                const CapturedFrame* motion_frame = frame.get();
                if (frame->storage != CapturedFrameStorage::CPU_BGR &&
                    aim_dispatch_requested &&
                    ensure_cpu_frame(motion_cpu_frame)) {
                    motion_frame = &motion_cpu_frame;
                }
                prepared = runtime::detail::prepare_aim_frame(
                    *motion_frame, std::move(detections), observation_clock,
                    camera_motion, aim_dispatch_requested);
            }
            if (prepared.reset_aim || frame_weapon_session.reset_aim) {
                if (auto stop = auto_stop_worker.load()) {
                    stop->publish_target({}); stop->publish_tracking_target({});
                }
                aim->reset();
                aim_part_gate.reset();
                last_aim_target_track_id = 0;
            }
            aim_frame = std::move(prepared.frame);
            bool physical_left_down = false;
            if (mouse) {
                InputSnapshot input;
                if (mouse->poll_input(input)) {
                    physical_left_down = input.virtual_keys[1];
                }
            }
            if (config.team_filter.enabled) {
                // 背景运动先使用完整检测掩码；控制过滤不污染采集预标注。
                detections = std::move(aim_frame.detections);
                const auto cone_provider = radar_teammate_in_front_cone_provider.load(std::memory_order_acquire);
                const bool teammate_in_front = cone_provider && *cone_provider ? (*cone_provider)() : false;
                aim_frame.detections = runtime::detail::enemy_detections(detections, config.team_filter,
                    frame_weapon_session.team, frame_weapon_session.game_phase, frame_weapon_session.team_valid,
                    config.aim.person_class_ids, config.aim.head_class_ids, teammate_in_front);
            }
            filtered_phantom_heads = runtime::detail::filter_giant_phantom_heads(
                aim_frame.detections, config.aim, config.team_filter,
                aim_frame.roi_width, aim_frame.roi_height,
                !config.team_filter.enabled ? &detections : nullptr);
            if (filtered_phantom_heads > 0) {
                const auto log_now = std::chrono::steady_clock::now();
                if (last_phantom_head_log_at == std::chrono::steady_clock::time_point{} ||
                    log_now - last_phantom_head_log_at >= std::chrono::seconds(1)) {
                    LOG_INFO("runtime", "巨型幻影头框已过滤: count={}, roi={}x{}",
                             filtered_phantom_heads, aim_frame.roi_width, aim_frame.roi_height);
                    last_phantom_head_log_at = log_now;
                }
            }
            if (!aim_frame.detections.empty() || !detections.empty()) {
                CapturedFrame whiteout_cpu_frame;
                const cv::Mat* scene_bgr = nullptr;
                if (!frame->bgr.empty()) {
                    scene_bgr = &frame->bgr;
                } else if (gpu_readback_sequence == frame->timing.sequence && gpu_readback_valid) {
                    scene_bgr = &gpu_readback_bgr;
                } else if (!aim_frame.detections.empty() && ensure_cpu_frame(whiteout_cpu_frame)) {
                    scene_bgr = &whiteout_cpu_frame.bgr;
                }
                if (scene_bgr && !scene_bgr->empty()) {
                    detector::detail::GsiSceneHints gsi_hints;
                    if (config.gsi.enabled &&
                        last_sampled_weapon_snapshot.identity_match &&
                        last_sampled_weapon_snapshot.player_playing &&
                        last_sampled_weapon_at < last_sampled_weapon_snapshot.valid_until) {
                        gsi_hints.valid = true;
                        if (last_sampled_weapon_snapshot.player_flashed) {
                            gsi_hints.has_flashed = true;
                            gsi_hints.flashed = *last_sampled_weapon_snapshot.player_flashed;
                        }
                        if (last_sampled_weapon_snapshot.player_smoked) {
                            gsi_hints.has_smoked = true;
                            gsi_hints.smoked = *last_sampled_weapon_snapshot.player_smoked;
                        }
                        if (last_sampled_weapon_snapshot.player_burning) {
                            gsi_hints.burning = *last_sampled_weapon_snapshot.player_burning;
                        }
                    }
                    detector::detail::SceneStateMetrics scene_metrics;
                    const bool guarding_aim = !aim_frame.detections.empty();
                    auto& guard_target = guarding_aim ? aim_frame.detections : detections;
                    const bool guard_modified = runtime::detail::apply_scene_state_guard(
                            *scene_bgr, guard_target, &scene_metrics, gsi_hints);
                    const auto log_now = std::chrono::steady_clock::now();
                    if (guard_modified) {
                        if (scene_metrics.flashbang_whiteout) {
                            aim_frame.detections.clear();
                            detections.clear();
                            if (last_whiteout_log_at == std::chrono::steady_clock::time_point{} ||
                                log_now - last_whiteout_log_at >= std::chrono::seconds(1)) {
                                LOG_INFO("runtime",
                                         "闪光白屏态已抑制检测输出: mean_luma={:.1f}, std={:.1f}, bright_ratio={:.2f}",
                                         scene_metrics.mean_luma, scene_metrics.luma_stddev,
                                         scene_metrics.bright_pixel_ratio);
                                last_whiteout_log_at = log_now;
                            }
                        } else if (scene_metrics.dense_smoke_occluded &&
                                   scene_metrics.smoke_suppressed_count > 0) {
                            // 与巨型幻影头过滤语义一致：仅在未启用 team_filter 时同步清理 detections，避免污染采集预标注。
                            if (!config.team_filter.enabled && guarding_aim && !detections.empty()) {
                                std::erase_if(detections, [](const Detection& d) noexcept {
                                    return d.confidence < detector::detail::kSmokeLowConfSuppressThreshold;
                                });
                            }
                            if (last_smoke_log_at == std::chrono::steady_clock::time_point{} ||
                                log_now - last_smoke_log_at >= std::chrono::seconds(1)) {
                                LOG_INFO("runtime",
                                         "浓烟盲区态已抑制低置信框: suppressed={}, mean_luma={:.1f}, std={:.1f}, low_sat={:.2f}",
                                         scene_metrics.smoke_suppressed_count, scene_metrics.mean_luma,
                                         scene_metrics.luma_stddev, scene_metrics.low_sat_gray_ratio);
                                last_smoke_log_at = log_now;
                            }
                        }
                    }
                    if (!scene_metrics.flashbang_whiteout &&
                        (scene_metrics.molotov_glare_ratio >= detector::detail::kMolotovGlareLogThreshold ||
                         gsi_hints.burning > 0)) {
                        if (last_molotov_log_at == std::chrono::steady_clock::time_point{} ||
                            log_now - last_molotov_log_at >= std::chrono::seconds(2)) {
                            LOG_INFO("runtime",
                                     "火焰强光诊断: molotov_glare_ratio={:.2f}, gsi_burning={}, mean_luma={:.1f}, std={:.1f}",
                                     scene_metrics.molotov_glare_ratio, gsi_hints.burning, scene_metrics.mean_luma,
                                     scene_metrics.luma_stddev);
                            last_molotov_log_at = log_now;
                        }
                    }
                }
            }
            // 部位偏好使用过滤后的检测：步枪/霰弹枪按准星到头框距离动态选头或身体，
            // 并结合帧时间与目标轨 ID 在单帧头框漏检时保持约 16ms。
            aim_frame.preferred_part = aim_part_gate.update(
                frame_weapon_session.weapon_class, physical_left_down,
                aim_frame.detections, aim_frame.control_center_x, aim_frame.control_center_y,
                config.aim, aim_frame.roi_width, aim_frame.roi_height,
                pipeline_started, last_aim_target_track_id,
                frame_weapon_session.is_headshot_sniper);
            profile.background_motion_ms = prepared.background_motion_ms;
            if (config.recoil.enabled && !config.recoil.mixed_aim) aim_frame.lock_active = false;
            // 在计算前等待正在执行的短事务；辅助动作计时不占通道。
            // 不先算好命令再等锁，也不把正常短事务竞争当作零执行继续推进控制。
            runtime::detail::AimOutputSlot output_slot;
            if (runtime::detail::aim_frame_dispatch_allowed(aim_frame, safety_gate.can_dispatch()) && output_arbiter) {
                const int timeout_ms = config.mouse.backend == MouseBackend::MAKCU
                    ? config.mouse.makcu_command_timeout_ms : config.mouse.kmbox_command_timeout_ms;
                output_slot = runtime::detail::acquire_aim_output_slot(
                    aim_frame, safety_gate, *output_arbiter, std::chrono::milliseconds(timeout_ms + 5));
                if (output_slot.rejection.reason != AimDispatchRejection::NONE) {
                    record_aim_rejection(output_slot, frame->timing.source_time_timing_valid);
                    if (output_slot.rejection.reason == AimDispatchRejection::OUTPUT_FAULT) {
                        aim_reset_requested.store(true, std::memory_order_release);
                        set_error("Aim共享输出故障，已急停");
                    }
                }
            }
            const auto control_weapon_session = sample_aim_weapon_session();
            if (control_weapon_session.reset_aim) aim_reset_requested.store(true, std::memory_order_release);
            aim_frame.lock_active = runtime::detail::aim_frame_dispatch_allowed(aim_frame, safety_gate.can_dispatch(),
                frame_weapon_session, control_weapon_session);
            aim_frame.control_at = std::chrono::steady_clock::now();
            profile.control_timing_valid = true;
            profile.capture_to_control_ms = std::chrono::duration<double, std::milli>(
                aim_frame.control_at - frame->timing.captured_at).count();
            if (profile.source_timing_valid) profile.source_to_control_ms = std::chrono::duration<double, std::milli>(
                aim_frame.control_at - frame->timing.source_time_at).count();
            if (config.recoil.enabled) {
                if (!config.recoil.mixed_aim) aim_frame.lock_active = false;
                else aim_frame.external_motion = motion_ledger->snapshot(RecoilClock::now());
            }
            if (const auto recoil_target = recoil_worker.load()) {
                for (const auto& completion : recoil_target->consume_completed_tracking()) {
                    if (completion.aim_sequence != 0) {
                        (void)aim->record_backend_completed_command(
                            completion.aim_sequence,
                            completion.effective_at != std::chrono::steady_clock::time_point{}
                                ? completion.effective_at : std::chrono::steady_clock::now(),
                            completion.dx_counts, completion.dy_counts);
                    }
                }
            }
            aim_frame.recoil_y_owned = output_arbiter && output_arbiter->recoil_y_owned();
            aim_frame.is_single_tap_pistol = frame_weapon_session.is_single_tap_pistol;
            aim_frame.is_pistol = frame_weapon_session.is_pistol;
            aim_frame.is_fast_pistol = frame_weapon_session.is_fast_pistol;
            aim_frame.is_sniper = (frame_weapon_session.weapon_class == weapon::WeaponClass::SNIPER);
            aim_frame.is_headshot_sniper = frame_weapon_session.is_headshot_sniper;
            aim_frame.is_bolt_sniper = frame_weapon_session.is_bolt_sniper;
            bool shot_edge = physical_left_down && !prev_physical_left_down;
            prev_physical_left_down = physical_left_down;
            if (const auto trig = trigger_worker.load()) {
                const auto fs = trig->firing_signal();
                if (fs.confirmed_down && fs.id != 0 && fs.id != last_trigger_shot_command_id) {
                    last_trigger_shot_command_id = fs.id;
                    shot_edge = true;
                }
            }
            if (shot_edge) {
                last_pistol_shot_at = pipeline_started;
            }
            aim_frame.shot_fired_edge = shot_edge;
            if (const auto stop = auto_stop_worker.load()) {
                aim_frame.cycle_moving = (stop->snapshot().cycle_phase == AutoStopCyclePhase::MOVING);
            }
            if (aim_frame.is_single_tap_pistol && last_pistol_shot_at != std::chrono::steady_clock::time_point{}) {
                const float elapsed_ms = static_cast<float>(
                    std::chrono::duration<double, std::milli>(pipeline_started - last_pistol_shot_at).count());
                if (elapsed_ms >= 0.0f && elapsed_ms <= 650.0f) {
                    aim_frame.time_to_next_shot_ms = std::max(0.0f, 600.0f - elapsed_ms);
                }
            }
            aim_result = aim->process(aim_frame);
            last_aim_target_track_id = aim_result.has_target ? aim_result.target.track_id : 0;
            profile.aim = aim_result.profile;
            // 主链顺序重排：在 Aim::process 之后发布 TriggerObservation，共享同帧 Track::id 与相对速度。
            if (auto trigger = trigger_worker.load()) {
                auto observation = std::make_shared<TriggerObservation>();
                observation->detections = aim_frame.detections;
                observation->center_x = aim_frame.control_center_x;
                observation->center_y = aim_frame.control_center_y;
                observation->roi_width = aim_frame.roi_width;
                observation->roi_height = aim_frame.roi_height;
                observation->epoch = aim_frame.observation_epoch;
                observation->team_epoch = frame_weapon_session.team_epoch;
                observation->sequence = aim_frame.sequence;
                if (aim_result.status == AimStatus::SUCCESS && aim_result.has_target) {
                    observation->aim_track_id = aim_result.target.track_id;
                    observation->aim_target_x1 = aim_result.target.x1;
                    observation->aim_target_y1 = aim_result.target.y1;
                    observation->aim_target_x2 = aim_result.target.x2;
                    observation->aim_target_y2 = aim_result.target.y2;
                    observation->aim_velocity_x = aim_result.target.velocity_x;
                    observation->aim_velocity_y = aim_result.target.velocity_y;
                    observation->aim_target_confirmed = aim_result.target.state == TrackState::CONFIRMED;
                    observation->aim_target_predicted = aim_result.target.predicted;
                    observation->aim_lock_active = aim_frame.lock_active && aim_result.range_allows_control;
                    observation->aim_point_x = aim_result.target.aim_x;
                    observation->aim_point_y = aim_result.target.aim_y;
                }
                if (frame_weapon_session.is_bolt_sniper) {
                    observation->sniper_scope_ready = true;
                }
                const bool clock_sync_expected =
                    (config.capture.backend != CaptureBackend::NDI &&
                     config.capture.backend != CaptureBackend::XUDP_JPEG) ||
                    !config.capture.ndi_clock_sync_url.empty();
                const bool use_source_time = frame->timing.source_time_timing_valid &&
                    clock_sync_expected;
                if (use_source_time) {
                    observation->observed_at = frame->timing.source_time_at;
                    observation->timing_valid = std::isfinite(frame->timing.source_clock_uncertainty_ms) &&
                        frame->timing.source_clock_uncertainty_ms >= 0.0 &&
                        frame->timing.source_clock_uncertainty_ms <= config.trigger.max_observation_age_ms;
                    if (observation->timing_valid) observation->uncertainty = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::duration<double, std::milli>(frame->timing.source_clock_uncertainty_ms));
                } else {
                    observation->observed_at = frame->timing.captured_at;
                    observation->uncertainty = std::chrono::nanoseconds::zero();
                    observation->timing_valid = frame->timing.captured_at != std::chrono::steady_clock::time_point{};
                }
                observation->valid = true;
                trigger->publish(std::move(observation));
            }
            if (auto stop = auto_stop_worker.load()) {
                // 同帧选中目标决定准入和保持；不以原始集合中的任意残留框延续旧接管。
                const auto permits = runtime::detail::auto_stop_target_permits(
                    aim_frame, aim_result, config.aim, frame->timing, std::chrono::steady_clock::now());
                const auto stop_observed_at = frame->timing.source_time_timing_valid
                    ? frame->timing.source_time_at : frame->timing.captured_at;
                const AutoStopTargetEvidence stop_evidence{aim_frame.observation_epoch, aim_frame.sequence,
                    stop_observed_at != std::chrono::steady_clock::time_point{}
                        ? std::chrono::duration_cast<std::chrono::nanoseconds>(stop_observed_at.time_since_epoch()).count() : 0};
                stop->publish_target(permits.admission_until, permits.reason, stop_evidence);
                stop->publish_tracking_target(permits.tracking_until, stop_evidence);
            }

            if (aim_result.status == AimStatus::SUCCESS &&
                aim_result.has_command) {
                const MouseMoveCommand command{
                    aim_result.command.dx_counts,
                    aim_result.command.dy_counts};
                const auto dispatch_weapon_session = sample_aim_weapon_session();
                if (dispatch_weapon_session.reset_aim) aim_reset_requested.store(true, std::memory_order_release);
                bool dispatch_allowed = runtime::detail::aim_frame_dispatch_allowed(
                    aim_frame, safety_gate.can_dispatch(), frame_weapon_session, dispatch_weapon_session) &&
                    (!config.recoil.enabled || config.recoil.mixed_aim);
                if (output_arbiter) dispatch_allowed = dispatch_allowed && output_slot.guard.owns_lock() &&
                    aim_frame.recoil_y_owned == output_arbiter->recoil_y_owned();
                if (dispatch_allowed && config.recoil.enabled) {
                    const double frame_cmd_limit = aim_frame.is_sniper
                        ? std::max<double>(config.aim.max_counts_per_frame, 22.0)
                        : static_cast<double>(config.aim.max_counts_per_frame);
                    dispatch_allowed = motion_ledger->revision() == aim_frame.external_motion.revision &&
                        motion_ledger->permits(command, RecoilClock::now(), frame_cmd_limit);
                }
                auto mouse_backend_completed =
                    std::chrono::steady_clock::now();
                MouseMoveReceipt mouse_receipt;
                // 压枪占Y期间把追踪(X及可选低通Y纠偏)交给压枪线程，与下一条压枪命令在独占输出门内合并；
                // 追踪位移由Aim自身记账，外部位移账本只记录压枪配方。
                const auto recoil_target = recoil_worker.load();
                const bool fuse_tracking = dispatch_allowed && config.recoil.enabled && config.recoil.mixed_aim &&
                    aim_frame.recoil_y_owned && recoil_target != nullptr &&
                    (command.dx_counts != 0 || command.dy_counts != 0);
                if (dispatch_allowed && !fuse_tracking && !runtime::detail::aim_output_fresh_before_send(
                        aim_frame, safety_gate, output_slot, mouse_backend_completed)) {
                    dispatch_allowed = false;
                    record_aim_rejection(output_slot, frame->timing.source_time_timing_valid);
                }
                if (fuse_tracking) {
                    recoil_target->submit_tracking(command.dx_counts, command.dy_counts, aim_result.command.sequence);
                    mouse_sent = true;
                } else if (dispatch_allowed) {
                    const auto mouse_started = mouse_backend_completed;
                    mouse_receipt = mouse->move(command);
                    mouse_sent = mouse_receipt.succeeded;
                    if (config.recoil.enabled) {
                        if (!motion_ledger->record(command, mouse_receipt, false)) output_arbiter->latch_output_fault();
                    }
                    mouse_backend_completed =
                        mouse_receipt.backend_completed_at ==
                            std::chrono::steady_clock::time_point{}
                            ? std::chrono::steady_clock::now()
                            : mouse_receipt.backend_completed_at;
                    mouse_elapsed_ms =
                        std::chrono::duration<double, std::milli>(
                            mouse_backend_completed - mouse_started)
                            .count();
                    profile.mouse_backend_completion_timing_valid = true;
                    profile.control_to_mouse_backend_completion_ms =
                        std::chrono::duration<double, std::milli>(
                            mouse_backend_completed -
                            aim_frame.control_at).count();
                    profile.capture_to_mouse_backend_completion_ms =
                        std::chrono::duration<double, std::milli>(
                            mouse_backend_completed -
                            frame->timing.captured_at).count();
                    if (profile.source_timing_valid) {
                        profile.source_to_mouse_backend_completion_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_backend_completed -
                                frame->timing.source_time_at).count();
                    }
                    if (mouse_receipt.protocol_ack_received &&
                        mouse_receipt.protocol_ack_received_at !=
                            std::chrono::steady_clock::time_point{}) {
                        profile.mouse_protocol_ack_timing_valid = true;
                        profile.control_to_mouse_protocol_ack_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_receipt.protocol_ack_received_at -
                                aim_frame.control_at).count();
                        profile.capture_to_mouse_protocol_ack_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_receipt.protocol_ack_received_at -
                                frame->timing.captured_at).count();
                        if (profile.source_timing_valid) {
                            profile.source_to_mouse_protocol_ack_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.protocol_ack_received_at -
                                    frame->timing.source_time_at).count();
                        }
                    }
                    if (mouse_receipt.physical_effect_observed &&
                        mouse_receipt.physical_effect_at !=
                            std::chrono::steady_clock::time_point{}) {
                        profile.mouse_physical_effect_timing_valid = true;
                        profile.control_to_mouse_physical_effect_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_receipt.physical_effect_at -
                                aim_frame.control_at).count();
                        profile.capture_to_mouse_physical_effect_ms =
                            std::chrono::duration<double, std::milli>(
                                mouse_receipt.physical_effect_at -
                                frame->timing.captured_at).count();
                        if (profile.source_timing_valid) {
                            profile.source_to_mouse_physical_effect_ms =
                                std::chrono::duration<double, std::milli>(
                                    mouse_receipt.physical_effect_at -
                                    frame->timing.source_time_at).count();
                        }
                    }
                }
                // Aim 先记录预计算命令，Mouse 返回后再用同一序号原位确认（优先采用协议收发中位生效时刻）。
                // 融合追踪路径则异步由 RecoilWorker 实际发送后通过 consume_completed_tracking 回填真实回执。
                if (!fuse_tracking) {
                    const auto aim_effective_at =
                        (mouse_sent && mouse_receipt.estimated_effect_at() != std::chrono::steady_clock::time_point{})
                            ? mouse_receipt.estimated_effect_at()
                            : mouse_backend_completed;
                    const bool backend_completion_recorded =
                        aim->record_backend_completed_command(
                            aim_result.command.sequence,
                            aim_effective_at,
                            mouse_sent ? command.dx_counts : 0,
                            mouse_sent ? command.dy_counts : 0);
                    if (!backend_completion_recorded) {
                        safety_gate.block_visual_output();
                        aim_reset_requested.store(
                            true, std::memory_order_release);
                        set_error("Aim 后端完成反馈与预计算历史不一致");
                        LOG_ERROR("runtime", "Aim后端反馈拒绝：seq={}，frame_allowed={}，dispatch_allowed={}，sent={}，command=({}, {})，control_ns={}，completed_ns={}",
                            aim_result.command.sequence, aim_frame.lock_active, dispatch_allowed, mouse_sent,
                            command.dx_counts, command.dy_counts,
                            std::chrono::duration_cast<std::chrono::nanoseconds>(aim_frame.control_at.time_since_epoch()).count(),
                            std::chrono::duration_cast<std::chrono::nanoseconds>(aim_effective_at.time_since_epoch()).count());
                    }
                }
                if (dispatch_allowed && !mouse_sent) {
                    safety_gate.emergency_stop();
                    aim_reset_requested.store(true,
                                              std::memory_order_release);
                    set_error(mouse->last_error());
                }
            }
            // 预览、遥测及下一帧图像处理不占后端时隙。
            if (output_slot.guard.owns_lock()) output_slot.guard.unlock();
            runtime::detail::finish_aim_output_slot(*aim, output_slot);
        } else {
            aim_result.status = AimStatus::NOT_RUN;
            camera_motion.reset();
            aim_reset_requested.store(true, std::memory_order_release);
        }
        const auto finished = std::chrono::steady_clock::now();
        profile.mouse_ms = mouse_elapsed_ms;
        profile.total_ms = std::chrono::duration<double, std::milli>(
            finished - frame->timing.captured_at).count();
        const std::span<const Detection> preview_detections =
            profile.detector.status == DetectionStatus::SUCCESS && detections.empty() &&
                !config.team_filter.enabled
                ? std::span<const Detection>(aim_frame.detections)
                : std::span<const Detection>(detections);
        // 本帧输出已经完成，采集只复制被选中的同帧像素，不等待编码/磁盘。
        // 此开销位于service尾部，仍会影响下一帧服务时间，不能称作零开销。
        const auto collection_source = source_context::disabled_focused_snapshot();
        const bool collect_frame = collection_frame_gate.accept(
            false, collection_source, frame->timing,
            std::chrono::steady_clock::now(),
            (config.capture.backend == CaptureBackend::NDI ||
             config.capture.backend == CaptureBackend::XUDP_JPEG) &&
                !config.capture.ndi_clock_sync_url.empty());
        if (data_collector && collect_frame) {
            CapturedFrame collection_cpu_frame;
            const CapturedFrame* collection_frame = frame.get();
            if (frame->storage == CapturedFrameStorage::CPU_BGR ||
                ensure_cpu_frame(collection_cpu_frame)) {
                if (frame->storage != CapturedFrameStorage::CPU_BGR) {
                    collection_frame = &collection_cpu_frame;
                }
                if (startup_adapter.before_collection_offer)
                    startup_adapter.before_collection_offer(frame_detector_generation, profile.detector.status);
                const auto collection_weapon = config.gsi.enabled
                    ? gsi_receiver->snapshot() : weapon::WeaponSnapshot{};
                data_collector->offer(*collection_frame, preview_detections,
                    profile.detector.status, frame_detector_generation,
                    runtime::detail::collection_game_context_allowed(config.gsi.enabled,
                        collection_weapon, std::chrono::steady_clock::now()), frame_runtime_generation);
            }
        }
        const float control_center_x = frame->source_pixels_per_pixel_x > 0.0
            ? static_cast<float>(
                (frame->source_width * 0.5 - frame->roi_x) /
                frame->source_pixels_per_pixel_x)
            : 0.0f;
        const float control_center_y = frame->source_pixels_per_pixel_y > 0.0
            ? static_cast<float>(
                (frame->source_height * 0.5 - frame->roi_y) /
                frame->source_pixels_per_pixel_y)
            : 0.0f;
        RuntimeServiceProfile service;
        const auto preview_now = std::chrono::steady_clock::now();
        const bool preview_due = frame->storage != CapturedFrameStorage::CPU_BGR &&
            preview_channel.should_sample(preview_now);
        service.preview_attempted =
            frame->storage == CapturedFrameStorage::CPU_BGR || preview_due;
        if (frame->storage == CapturedFrameStorage::CPU_BGR || preview_due) {
            const auto preview_started = probes_enabled
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
            CapturedFrame preview_cpu_frame;
            const cv::Mat* preview_bgr = frame->storage == CapturedFrameStorage::CPU_BGR
                ? &frame->bgr
                : (ensure_cpu_frame(preview_cpu_frame) ? &preview_cpu_frame.bgr : nullptr);
            if (preview_bgr) {
                service.preview_published = preview_channel.publish(
                    *preview_bgr, frame->timing.sequence,
                    control_center_x, control_center_y,
                    profile.detector.status, aim_result.status,
                    preview_detections, aim_result,
                    std::chrono::steady_clock::now());
            }
            if (probes_enabled) {
                service.preview_ms =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() -
                        preview_started).count();
            }
        }
        SnapshotUpdateResult snapshot_result = update_pipeline_snapshot(
            *frame, frame_detector_generation, profile, service, overwritten_frames_at_consume,
            aim_result, preview_detections, aim_frame,
            aim_frame.control_center_x, aim_frame.control_center_y,
            mouse->status(), mouse_sent, aim_frame.lock_active,
            filtered_phantom_heads);
        if (probes_enabled) {
            const auto tail_finished = std::chrono::steady_clock::now();
            service.valid = true;
            service.snapshot_ms = snapshot_result.snapshot_ms;
            service.snapshot_lock_wait_ms =
                snapshot_result.snapshot_lock_wait_ms;
            service.debug_ring_ms = snapshot_result.debug_ring_ms;
            service.profile_window_ms =
                snapshot_result.profile_window_ms;
            service.service_tail_ms =
                std::chrono::duration<double, std::milli>(
                    tail_finished - finished).count();
            service.pipeline_service_ms =
                std::chrono::duration<double, std::milli>(
                    tail_finished - pipeline_started).count();
            service.pipeline_complete_ms =
                std::chrono::duration<double, std::milli>(
                    tail_finished - frame->timing.captured_at).count();
            const bool publication_failed = snapshot_result.pending_token && !debug_samples.finalize(
                    snapshot_result.pending_token,
                    [&service](RuntimePipelineSample& sample) noexcept {
                        sample.service = service;
                    });
            if (snapshot_result.publication_lock.owns_lock()) snapshot_result.publication_lock.unlock();
            if (publication_failed) {
                fail_runtime("性能探针样本两阶段发布失败");
                return;
            }
        }
    }
}
