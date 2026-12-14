#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "auto_stop/auto_stop_worker.h"
#include "mouse/mouse.h"
#include "trigger/trigger_worker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr std::uint8_t kActivationKey = 0x78; // F9，仅测试配置；本探针不合成该键。
constexpr auto kTotalMs = 2500;

std::string trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool read_mouse_config(const std::string& path, MouseConfig& config) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::map<std::string, std::string> values;
    std::string line, section;
    bool first = true;
    while (std::getline(input, line)) {
        if (first && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        first = false;
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            section = line;
            continue;
        }
        if (section != "[mouse]") continue;
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        values[trim(line.substr(0, equals))] = trim(line.substr(equals + 1));
    }
    if (values["backend"] != "kmbox_net") return false;
    config.backend = MouseBackend::KMBOX_NET;
    config.allow_send_input = values["allow_send_input"] == "true" ||
        values["allow_send_input"] == "1";
    config.kmbox_ip = values["kmbox_ip"];
    config.kmbox_port = std::stoi(values["kmbox_port"]);
    config.kmbox_uuid = values["kmbox_uuid"];
    if (values.contains("kmbox_connect_timeout_ms"))
        config.kmbox_connect_timeout_ms = std::stoi(values["kmbox_connect_timeout_ms"]);
    if (values.contains("kmbox_command_timeout_ms"))
        config.kmbox_command_timeout_ms = std::stoi(values["kmbox_command_timeout_ms"]);
    return config.allow_send_input && !config.kmbox_ip.empty() && config.kmbox_port > 0 &&
        !config.kmbox_uuid.empty();
}

// 只用于 P4-B 影子联合探针：物理模式直接读真实 KMBOX monitor；合成模式把测试序列
// 同时发给真实 KMBOX 输出和影子输入；control 模式用同一合成输入触发生产 worker
// 的真实有界自动急停输出。它不进入生产配置或自动测试集合。
class ShadowProbeMouse final : public IMouseController {
public:
    ShadowProbeMouse(std::unique_ptr<IMouseController> real, bool synthetic, bool control,
                     bool trigger_hold = false)
        : real_(std::move(real)), synthetic_(synthetic), control_(control),
          trigger_hold_(trigger_hold) {}

    bool open() noexcept override { return real_->open(); }
    MouseMoveReceipt move(const MouseMoveCommand& command) noexcept override {
        return real_->move(command);
    }
    MouseMoveReceipt scroll_wheel(int wheel) noexcept override {
        return real_->scroll_wheel(wheel);
    }
    bool poll_input(InputSnapshot& snapshot) noexcept override {
        if (!synthetic_) return real_->poll_input(snapshot);
        std::lock_guard<std::mutex> lock(mutex_);
        tick_locked();
        snapshot = {};
        snapshot.status = InputMonitorStatus::READY;
        snapshot.state_valid = true;
        snapshot.sequence = sequence_;
        snapshot.virtual_keys['W'] = (held_ & 1U) != 0;
        snapshot.virtual_keys['A'] = (held_ & 2U) != 0;
        snapshot.virtual_keys['S'] = (held_ & 4U) != 0;
        snapshot.virtual_keys['D'] = (held_ & 8U) != 0;
        snapshot.virtual_keys[0x11] = ctrl_;
        if (trigger_hold_ && start_ != std::chrono::steady_clock::time_point{} &&
            std::chrono::steady_clock::now() - start_ >= std::chrono::milliseconds(1200))
            snapshot.virtual_keys[kActivationKey] = true;
        return true;
    }
    bool output_owner_exclusive() const noexcept override {
        return real_->output_owner_exclusive();
    }
    bool supports_wasd_keyboard() const noexcept override {
        return real_->supports_wasd_keyboard();
    }
    bool supports_left_button() const noexcept override {
        return real_->supports_left_button();
    }
    // shadow/synthetic 模式只验证影子：拒绝 worker 输出并计数。control 模式
    // 只用于有界自动急停回归，允许 worker 输出并统计真实设备回执。
    ButtonReceipt set_right_button(bool down) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_button();
        const auto receipt = real_->set_right_button(down);
        track_worker_button(receipt);
        return receipt;
    }
    KeyboardReceipt set_space_key(bool down) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_keyboard();
        const auto receipt = real_->set_space_key(down);
        track_worker_keyboard(receipt);
        return receipt;
    }
    bool supports_left_ctrl_key() const noexcept override {
        return real_->supports_left_ctrl_key();
    }
    KeyboardReceipt set_left_ctrl_key(bool down) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_keyboard();
        const auto receipt = real_->set_left_ctrl_key(down);
        track_worker_keyboard(receipt);
        return receipt;
    }
    bool supports_left_shift_key() const noexcept override {
        return real_->supports_left_shift_key();
    }
    KeyboardReceipt set_left_shift_key(bool down) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_keyboard();
        const auto receipt = real_->set_left_shift_key(down);
        track_worker_keyboard(receipt);
        return receipt;
    }
    bool left_button_faulted() const noexcept override {
        return real_->left_button_faulted();
    }
    bool left_button_cleanup_required() const noexcept override {
        return real_->left_button_cleanup_required();
    }
    ButtonReceipt set_left_button(bool down) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_button();
        const auto receipt = real_->set_left_button(down);
        track_worker_button(receipt);
        if (receipt.disposition == ButtonDisposition::ACKNOWLEDGED)
            (down ? left_downs_ : left_ups_).fetch_add(1, std::memory_order_relaxed);
        return receipt;
    }
    KeyboardReceipt set_wasd_keyboard(std::uint8_t mask) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_keyboard();
        const auto receipt = real_->set_wasd_keyboard(mask);
        track_worker_keyboard(receipt);
        return receipt;
    }
    KeyboardReceipt set_wasd_mask(std::uint8_t key, bool masked) noexcept override {
        ++worker_outputs_;
        if (!control_) return rejected_keyboard();
        const auto receipt = real_->set_wasd_mask(key, masked);
        track_worker_keyboard(receipt);
        return receipt;
    }
    KeyboardReceipt cleanup_wasd_keyboard() noexcept override {
        return real_->cleanup_wasd_keyboard();
    }
    bool set_wasd_event_subscription(bool enabled) noexcept override {
        if (!synthetic_) return real_->set_wasd_event_subscription(enabled);
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled) {
            if (!subscribed_) {
                subscribed_ = true;
                epoch_ = 1;
                sequence_ = 0;
                events_.clear();
                start_ = std::chrono::steady_clock::now();
                stage_ = 0;
                held_ = 0;
                ctrl_ = false;
                append_event_locked(0);
            }
            return true;
        }
        subscribed_ = false;
        release_output_locked();
        return true;
    }
    bool read_wasd_events(WasdEventCursor& cursor, WasdEventBatch& batch) noexcept override {
        if (!synthetic_) return real_->read_wasd_events(cursor, batch);
        std::lock_guard<std::mutex> lock(mutex_);
        tick_locked();
        batch = {};
        batch.subscribed = subscribed_;
        if (!subscribed_) return true;
        if (cursor.epoch != epoch_) {
            batch.gap = cursor.epoch != 0;
            cursor = {epoch_, 0};
        }
        if (cursor.sequence > sequence_) {
            batch.gap = true;
            cursor.sequence = 0;
        }
        const auto oldest = sequence_ > events_.size() ? sequence_ - events_.size() + 1 : 1;
        if (cursor.sequence + 1 < oldest) {
            batch.gap = true;
            cursor.sequence = oldest - 1;
        }
        while (cursor.sequence < sequence_ && batch.count < batch.events.size()) {
            ++cursor.sequence;
            batch.events[batch.count++] = events_[(cursor.sequence - 1) % events_.size()];
        }
        return true;
    }
    bool set_input_report_subscription(bool enabled) noexcept override {
        return real_->set_input_report_subscription(enabled);
    }
    bool freeze_input_reports() noexcept override {
        return real_->freeze_input_reports();
    }
    bool read_input_reports(InputReportCursor& cursor, InputReportBatch& batch) noexcept override {
        return real_->read_input_reports(cursor, batch);
    }
    bool set_movement_report_subscription(bool enabled) noexcept override {
        return real_->set_movement_report_subscription(enabled);
    }
    bool read_movement_reports(InputReportCursor& cursor, InputReportBatch& batch) noexcept override {
        return real_->read_movement_reports(cursor, batch);
    }
    bool begin_movement_trace() noexcept override { return real_->begin_movement_trace(); }
    bool read_movement_trace(MovementTraceBatch& batch) noexcept override {
        return real_->read_movement_trace(batch);
    }
    void end_movement_trace() noexcept override { real_->end_movement_trace(); }
    void close() noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            release_output_locked();
            subscribed_ = false;
        }
        if (control_) (void)real_->set_left_button(false);
        close_cleanup_.store(static_cast<int>(real_->cleanup_wasd_keyboard().disposition));
        real_->close();
    }
    MouseStatus status() const noexcept override { return real_->status(); }
    std::string last_error() const override { return real_->last_error(); }

    std::uint64_t wasd_acks() const noexcept { return wasd_acks_.load(); }
    std::uint64_t ctrl_acks() const noexcept { return ctrl_acks_.load(); }
    std::uint64_t output_failures() const noexcept { return output_failures_.load(); }
    std::uint64_t worker_outputs() const noexcept { return worker_outputs_.load(); }
    std::uint64_t worker_output_acks() const noexcept { return worker_output_acks_.load(); }
    std::uint64_t worker_output_failures() const noexcept { return worker_output_failures_.load(); }
    std::uint64_t left_downs() const noexcept { return left_downs_.load(); }
    std::uint64_t left_ups() const noexcept { return left_ups_.load(); }
    int close_cleanup_disposition() const noexcept { return close_cleanup_.load(); }

private:
    static constexpr std::size_t kEventCapacity = 64;
    static KeyboardReceipt rejected_keyboard() noexcept {
        KeyboardReceipt receipt;
        receipt.disposition = KeyboardDisposition::REJECTED;
        return receipt;
    }
    static ButtonReceipt rejected_button() noexcept {
        ButtonReceipt receipt;
        receipt.disposition = ButtonDisposition::REJECTED;
        return receipt;
    }
    void track_worker_keyboard(const KeyboardReceipt& receipt) noexcept {
        if (receipt.disposition == KeyboardDisposition::ACKNOWLEDGED) ++worker_output_acks_;
        else ++worker_output_failures_;
    }
    void track_worker_button(const ButtonReceipt& receipt) noexcept {
        if (receipt.disposition == ButtonDisposition::ACKNOWLEDGED) ++worker_output_acks_;
        else ++worker_output_failures_;
    }
    void append_event_locked(std::uint8_t mask) {
        WasdEvent event;
        event.held_mask = mask;
        event.state_valid = true;
        event.epoch = epoch_;
        event.sequence = ++sequence_;
        event.received_at_steady_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        events_.push_back(event);
        if (events_.size() > kEventCapacity) events_.erase(events_.begin());
    }
    void tick_locked() {
        if (!subscribed_) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_).count();
        // shadow/synthetic 模式保持到 stop，避免触发生产人工松键制动。
        // control 模式在 2 s 释放 W，用于验证真实自动急停输出；结束时 close 释放。
        const int stage = control_ ? (elapsed < 1000 ? 0 : elapsed < 2000 ? 1 : 3) :
            (elapsed < 1000 ? 0 : elapsed < 2000 ? 1 : 2);
        if (stage == stage_) return;
        stage_ = stage;
        const std::uint8_t target = stage == 1 || stage == 2 ? 1 : 0;
        const bool target_ctrl = stage == 2;
        const auto wasd = real_->set_wasd_keyboard(target);
        const auto ctrl = real_->set_left_ctrl_key(target_ctrl);
        if (wasd.disposition == KeyboardDisposition::ACKNOWLEDGED) ++wasd_acks_;
        else ++output_failures_;
        if (ctrl.disposition == KeyboardDisposition::ACKNOWLEDGED) ++ctrl_acks_;
        else ++output_failures_;
        held_ = target;
        ctrl_ = target_ctrl;
        append_event_locked(held_);
    }
    void release_output_locked() {
        if (held_ == 0 && !ctrl_) return;
        (void)real_->set_wasd_keyboard(0);
        (void)real_->set_left_ctrl_key(false);
        held_ = 0;
        ctrl_ = false;
    }

    std::unique_ptr<IMouseController> real_;
    bool synthetic_ = false;
    bool control_ = false;
    bool trigger_hold_ = false;
    mutable std::mutex mutex_;
    bool subscribed_ = false;
    std::uint64_t epoch_ = 0, sequence_ = 0;
    std::chrono::steady_clock::time_point start_{};
    int stage_ = -1;
    std::uint8_t held_ = 0;
    bool ctrl_ = false;
    std::vector<WasdEvent> events_;
    std::atomic<std::uint64_t> wasd_acks_{0}, ctrl_acks_{0}, output_failures_{0}, worker_outputs_{0};
    std::atomic<std::uint64_t> worker_output_acks_{0}, worker_output_failures_{0};
    std::atomic<std::uint64_t> left_downs_{0}, left_ups_{0};
    std::atomic<int> close_cleanup_{-1};
};

void print_snapshot(int elapsed_ms, const AutoStopSnapshot& snapshot) {
    std::cout << elapsed_ms << ',' << static_cast<int>(snapshot.status) << ','
              << (snapshot.speed_shadow_enabled ? 1 : 0) << ','
              << (snapshot.speed_shadow_model_valid ? 1 : 0) << ','
              << (snapshot.speed_shadow_mode_stable ? 1 : 0) << ','
              << (snapshot.speed_shadow_would_allow ? 1 : 0) << ','
              << snapshot.speed_shadow_horizontal_speed << ','
              << snapshot.speed_shadow_accurate_speed << ','
              << static_cast<int>(snapshot.block_reason) << '\n';
}

} // namespace

int main(int argc, char** argv) {
    std::string config_path, mode, confirmation;
    bool allow_physical_output = false;
    bool bad_arguments = false;
    int duration_ms = 0;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--config" && i + 1 < argc) config_path = argv[++i];
            else if (option == "--mode" && i + 1 < argc) mode = argv[++i];
            else if (option == "--confirm" && i + 1 < argc) confirmation = argv[++i];
            else if (option == "--duration-ms" && i + 1 < argc) duration_ms = std::stoi(argv[++i]);
            else if (option == "--allow-physical-output") allow_physical_output = true;
            else bad_arguments = true;
        }
    } catch (...) { bad_arguments = true; }
    if (config_path.empty() ||
        (mode != "synthetic" && mode != "physical" && mode != "control" && mode != "p4c") ||
        !allow_physical_output || confirmation != "XEN_P4_KMBOX_SHADOW_PROBE" || bad_arguments) {
        std::cout << "usage: kmbox_shadow_probe --config INI --mode synthetic|physical|control|p4c "
                     "--allow-physical-output --confirm XEN_P4_KMBOX_SHADOW_PROBE "
                     "[--duration-ms N]\n";
        return 2;
    }
    if (duration_ms <= 0) {
        if (mode == "synthetic") duration_ms = kTotalMs + 1000;
        else if (mode == "control" || mode == "p4c") duration_ms = 4500;
        else duration_ms = 10000;
    }
    if (mode == "synthetic" && duration_ms < kTotalMs) duration_ms = kTotalMs;
    if ((mode == "control" || mode == "p4c") && duration_ms < 3000) duration_ms = 3000;
    const bool p4c = mode == "p4c";
    const bool synthetic = mode != "physical";
    const bool control = mode == "control" || p4c;
    const bool auto_stop_output = mode == "control";
    MouseConfig mouse_config;
    if (!read_mouse_config(config_path, mouse_config)) {
        std::cout << "config_error=mouse_section_or_kmbox_fields\n";
        return 2;
    }
    auto real = MouseDeviceFactory::create(mouse_config);
    if (!real) {
        std::cout << "create_failed\n";
        return 3;
    }
    auto mouse = std::make_shared<ShadowProbeMouse>(std::move(real), synthetic, control, p4c);
    if (!mouse->open()) {
        std::cout << "open_failed status=" << static_cast<int>(mouse->status()) << '\n';
        return 3;
    }
    std::atomic<std::uint64_t> next_id{0};
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    // shadow/p4c 模式的自动急停输出许可默认 false；control 模式只用于有界自动急停回归。
    AutoStopWorker worker(mouse, arbiter, [auto_stop_output] { return auto_stop_output; },
        [&] { return ++next_id; }, [] { return true; },
        [] { return AutoStopWeaponContext{true, true, 1, "ak47", 67, true}; });
    AutoStopConfig config{true, kActivationKey};
    config.experimental_hud_model = true;
    config.calibrated_speed_shadow = true;
    config.use_counterpulse_timing = true;
    if (!worker.start(config)) {
        std::cout << "worker_start_failed status=" << static_cast<int>(mouse->status()) << '\n';
        mouse->close();
        return 4;
    }
    std::unique_ptr<TriggerWorker> trigger;
    std::atomic<std::uint64_t> trigger_next_id{0};
    std::uint64_t trigger_sequence = 0;
    if (p4c) {
        TriggerConfig trigger_config;
        trigger_config.enabled = true;
        trigger_config.fire_enabled = true;
        trigger_config.hold_virtual_key = kActivationKey;
        trigger_config.fire_delay_ms = 0;
        trigger_config.max_observation_age_ms = 200;
        trigger_config.press_duration_ms = 20;
        trigger_config.shot_interval_ms = 120;
        trigger_config.require_stop = false;
        trigger_config.allow_estimated_stop = false;
        trigger_config.calibrated_speed_allow = true;
        trigger = std::make_unique<TriggerWorker>(mouse, arbiter, [] { return true; },
            [] { return true; }, [&] { return ++trigger_next_id; },
            [&](std::uint64_t id) { return worker.request(id); },
            [&](std::uint64_t id) { worker.cancel(id); },
            [] {
                TriggerContext context;
                context.generation = 1;
                context.required = true;
                context.valid = true;
                context.trust_generation = 1;
                context.session_trusted = true;
                context.source_context_epoch = 1;
                context.weapon_class = weapon::WeaponClass::RIFLE;
                return context;
            },
            [] { return std::uint64_t{0}; },
            std::function<void(std::uint64_t, TriggerTime)>{},
            std::function<bool(std::uint64_t)>{},
            std::function<bool(const InputSnapshot&)>{},
            [&] {
                const auto snapshot = worker.snapshot();
                return snapshot.speed_shadow_enabled && snapshot.speed_shadow_model_valid &&
                    snapshot.speed_shadow_would_allow;
            });
        if (!trigger->start(trigger_config)) {
            std::cout << "trigger_start_failed status=" << static_cast<int>(mouse->status()) << '\n';
            worker.stop();
            mouse->close();
            return 5;
        }
    }
    std::cout << "mode=" << mode << " output_exclusive="
              << (mouse->output_owner_exclusive() ? 1 : 0)
              << " wasd_supported=" << (mouse->supports_wasd_keyboard() ? 1 : 0) << '\n';
    std::cout << "time_ms,status,shadow_enabled,model_valid,mode_stable,would_allow,speed,threshold,block_reason\n";
    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - started).count() < duration_ms) {
        const auto elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count());
        print_snapshot(elapsed, worker.snapshot());
        if (trigger) {
            if (elapsed >= 1500 && mouse->left_downs() == 0) {
                auto observation = std::make_shared<TriggerObservation>();
                observation->valid = observation->timing_valid = true;
                observation->epoch = 1;
                observation->sequence = ++trigger_sequence;
                observation->observed_at = TriggerClock::now();
                observation->roi_width = observation->roi_height = 300;
                observation->center_x = observation->center_y = 150;
                observation->detections.push_back({100, 100, 200, 200, 0.9f, 0});
                trigger->publish(observation);
            }
            const auto trigger_snapshot = trigger->snapshot();
            std::cout << "trigger " << elapsed << " phase=" << static_cast<int>(trigger_snapshot.phase)
                      << " reason=" << TriggerReasonName(trigger_snapshot.reason)
                      << " gate_required=" << trigger_snapshot.speed_gate_required
                      << " gate_allow=" << trigger_snapshot.speed_gate_observed_allow
                      << " button=" << trigger_snapshot.button_may_be_down
                      << " left_downs=" << mouse->left_downs() << '\n';
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (trigger) {
        trigger->cancel();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (trigger->snapshot().button_may_be_down && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        trigger->stop();
    }
    worker.stop();
    mouse->close();
    std::cout << "wasd_acks=" << mouse->wasd_acks() << " ctrl_acks=" << mouse->ctrl_acks()
              << " output_failures=" << mouse->output_failures()
              << " worker_output_attempts=" << mouse->worker_outputs()
              << " worker_output_acks=" << mouse->worker_output_acks()
              << " worker_output_failures=" << mouse->worker_output_failures()
              << " left_downs=" << mouse->left_downs() << " left_ups=" << mouse->left_ups()
              << " close_cleanup_disposition=" << mouse->close_cleanup_disposition() << '\n';
    return 0;
}
