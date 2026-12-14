#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "auto_stop/auto_stop_worker.h"
#include "mouse/mouse.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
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
// 同时发给真实 KMBOX 输出和影子输入。它不进入生产配置或自动测试集合。
class ShadowProbeMouse final : public IMouseController {
public:
    ShadowProbeMouse(std::unique_ptr<IMouseController> real, bool synthetic)
        : real_(std::move(real)), synthetic_(synthetic) {}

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
    // 探针只验证影子：拒绝 worker 产生的一切真实输出并计数。真实输出只由
    // 合成模式的 tick 直接调用 real_ 发出；close 负责最终释放。
    ButtonReceipt set_right_button(bool down) noexcept override {
        ++worker_outputs_;
        return rejected_button();
    }
    KeyboardReceipt set_space_key(bool down) noexcept override {
        ++worker_outputs_;
        return rejected_keyboard();
    }
    bool supports_left_ctrl_key() const noexcept override {
        return real_->supports_left_ctrl_key();
    }
    KeyboardReceipt set_left_ctrl_key(bool down) noexcept override {
        ++worker_outputs_;
        return rejected_keyboard();
    }
    bool supports_left_shift_key() const noexcept override {
        return real_->supports_left_shift_key();
    }
    KeyboardReceipt set_left_shift_key(bool down) noexcept override {
        ++worker_outputs_;
        return rejected_keyboard();
    }
    bool left_button_faulted() const noexcept override {
        return real_->left_button_faulted();
    }
    bool left_button_cleanup_required() const noexcept override {
        return real_->left_button_cleanup_required();
    }
    ButtonReceipt set_left_button(bool down) noexcept override {
        ++worker_outputs_;
        return rejected_button();
    }
    KeyboardReceipt set_wasd_keyboard(std::uint8_t mask) noexcept override {
        ++worker_outputs_;
        return rejected_keyboard();
    }
    KeyboardReceipt set_wasd_mask(std::uint8_t key, bool masked) noexcept override {
        ++worker_outputs_;
        return rejected_keyboard();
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
        close_cleanup_.store(static_cast<int>(real_->cleanup_wasd_keyboard().disposition));
        real_->close();
    }
    MouseStatus status() const noexcept override { return real_->status(); }
    std::string last_error() const override { return real_->last_error(); }

    std::uint64_t wasd_acks() const noexcept { return wasd_acks_.load(); }
    std::uint64_t ctrl_acks() const noexcept { return ctrl_acks_.load(); }
    std::uint64_t output_failures() const noexcept { return output_failures_.load(); }
    std::uint64_t worker_outputs() const noexcept { return worker_outputs_.load(); }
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
        // 不在 worker 运行期间释放 W/Ctrl：AutoStopWorker 的人工松键路径可能启动
        // 真实反向制动。探针结束由 worker.stop 后的 close 负责释放。
        const int stage = elapsed < 1000 ? 0 : elapsed < 2000 ? 1 : 2;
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
    mutable std::mutex mutex_;
    bool subscribed_ = false;
    std::uint64_t epoch_ = 0, sequence_ = 0;
    std::chrono::steady_clock::time_point start_{};
    int stage_ = -1;
    std::uint8_t held_ = 0;
    bool ctrl_ = false;
    std::vector<WasdEvent> events_;
    std::atomic<std::uint64_t> wasd_acks_{0}, ctrl_acks_{0}, output_failures_{0}, worker_outputs_{0};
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
    if (config_path.empty() || (mode != "synthetic" && mode != "physical") ||
        !allow_physical_output || confirmation != "XEN_P4_KMBOX_SHADOW_PROBE" || bad_arguments) {
        std::cout << "usage: kmbox_shadow_probe --config INI --mode synthetic|physical "
                     "--allow-physical-output --confirm XEN_P4_KMBOX_SHADOW_PROBE "
                     "[--duration-ms N]\n";
        return 2;
    }
    if (duration_ms <= 0) duration_ms = mode == "synthetic" ? kTotalMs + 1000 : 10000;
    if (mode == "synthetic" && duration_ms < kTotalMs) duration_ms = kTotalMs;
    const bool synthetic = mode == "synthetic";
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
    auto mouse = std::make_shared<ShadowProbeMouse>(std::move(real), synthetic);
    if (!mouse->open()) {
        std::cout << "open_failed status=" << static_cast<int>(mouse->status()) << '\n';
        return 3;
    }
    std::atomic<std::uint64_t> next_id{0};
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    // Worker 的许可恒为 false：它只负责更新只读影子遥测，绝不发起真实输出；
    // 合成模式的真实输入只由探针 tick 发出。
    AutoStopWorker worker(mouse, arbiter, [] { return false; },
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
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    worker.stop();
    mouse->close();
    std::cout << "wasd_acks=" << mouse->wasd_acks() << " ctrl_acks=" << mouse->ctrl_acks()
              << " output_failures=" << mouse->output_failures()
              << " worker_output_attempts=" << mouse->worker_outputs()
              << " close_cleanup_disposition=" << mouse->close_cleanup_disposition() << '\n';
    return 0;
}
