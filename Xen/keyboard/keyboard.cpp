#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "keyboard/keyboard.h"
#include "keyboard/keyboard_internal.h"
#include "mouse/input_internal.h"

#include "log/log.h"

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include <memory>
#include <utility>

namespace {

std::array<bool, 256> decode_virtual_keys(const InputReportEvent& event) noexcept {
    std::array<bool, 256> keys{};
    mouse::detail::apply_hid_keyboard_report(
        event.keyboard_modifiers,
        event.keyboard_usages.data(),
        event.keyboard_usages.size(),
        keys);
    keys[0x01] = (event.mouse_buttons & 0x01U) != 0;
    keys[0x02] = (event.mouse_buttons & 0x02U) != 0;
    keys[0x04] = (event.mouse_buttons & 0x04U) != 0;
    keys[0x05] = (event.mouse_buttons & 0x08U) != 0;
    keys[0x06] = (event.mouse_buttons & 0x10U) != 0;
    return keys;
}

void block_active_until_release(keyboard::detail::KeyboardEventState& event_state,
                                const KeyboardConfig& config,
                                const std::array<bool, 256>& keys) noexcept {
    for (const int key : config.debug_test_virtual_keys)
        event_state.debug_blocked_until_release[static_cast<std::size_t>(key)] =
            keys[static_cast<std::size_t>(key)];
    for (const int key : config.anomaly_mark_virtual_keys)
        event_state.anomaly_blocked_until_release[static_cast<std::size_t>(key)] =
            keys[static_cast<std::size_t>(key)];
    for (const auto* group : {&config.grenade_align_virtual_keys,
                              &config.grenade_throw_virtual_keys,
                              &config.grenade_cancel_virtual_keys})
        for (const int key : *group)
            event_state.grenade_blocked_until_release[static_cast<std::size_t>(key)] =
                keys[static_cast<std::size_t>(key)];
}

} // namespace

struct KeyboardListener::Impl {
    explicit Impl(const KeyboardConfig& value,
                  std::shared_ptr<IMouseController> device_value = {})
        : config(value), device(std::move(device_value)) {}

    KeyboardConfig config;
    std::shared_ptr<IMouseController> device;
    KeyboardStatus status = KeyboardStatus::CLOSED;
    keyboard::detail::KeyboardEventState event_state;
    InputMonitorStatus monitor_status = InputMonitorStatus::CLOSED;
    bool input_healthy = false;
    bool have_input_fact = false;
    std::uint64_t last_input_sequence = 0;
    std::uint64_t last_report_epoch = 0;
    std::array<bool, 256> latest_virtual_keys{};
    bool report_stream_subscribed = false;
    InputReportCursor report_cursor{};
};

KeyboardListener::KeyboardListener(const KeyboardConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

KeyboardListener::KeyboardListener(
        const KeyboardConfig& config,
        std::shared_ptr<IMouseController> device)
    : impl_(std::make_unique<Impl>(config, std::move(device))) {}

KeyboardListener::~KeyboardListener() {
    close();
}

KeyboardListener::KeyboardListener(KeyboardListener&& other) noexcept
    = default;

KeyboardListener& KeyboardListener::operator=(KeyboardListener&& other) noexcept {
    if (this != &other) {
        close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool KeyboardListener::open() noexcept {
    if (!impl_ || !valid_keyboard_config(impl_->config)) {
        if (impl_) impl_->status = KeyboardStatus::FAILURE;
        return false;
    }
    Log::register_module("keyboard", LogLevel::INFO);
    impl_->event_state = {};
    impl_->monitor_status = impl_->device
        ? InputMonitorStatus::WAITING
        : InputMonitorStatus::UNVERIFIED;
    impl_->input_healthy = false;
    impl_->have_input_fact = false;
    impl_->last_input_sequence = 0;
    impl_->last_report_epoch = 0;
    impl_->latest_virtual_keys.fill(false);
    impl_->report_cursor = {};
    impl_->report_stream_subscribed =
        impl_->device && impl_->device->set_keyboard_report_subscription(true);
    impl_->status = KeyboardStatus::READY;
    LOG_INFO("keyboard", "全局按键轮询已启用: hold_keys={}, emergency_keys={}, toggle_keys={}, stream={}",
             impl_->config.aim_hold_virtual_keys.size(),
             impl_->config.emergency_virtual_keys.size(),
             impl_->config.runtime_toggle_virtual_keys.size(),
             impl_->report_stream_subscribed);
    return true;
}

KeyboardPollResult KeyboardListener::poll() noexcept {
    KeyboardPollResult result;
    if (!impl_) {
        result.monitor_status = InputMonitorStatus::FAILURE;
        return result;
    }
    const auto publish_state = [&]() noexcept {
        result.monitor_status = impl_->monitor_status;
        result.input_healthy = impl_->input_healthy;
        result.sequence = impl_->have_input_fact
            ? impl_->last_input_sequence : 0;
    };
    publish_state();
    if (impl_->status != KeyboardStatus::READY) return result;
    try {
        if (!impl_->device) {
            // GetAsyncKeyState 的全零结果无法区分释放与查询失败；无 owned
            // input source 时只报告 UNVERIFIED，不推进任何语义按键事实。
            impl_->monitor_status = InputMonitorStatus::UNVERIFIED;
            impl_->input_healthy = false;
            publish_state();
            return result;
        }

        if (impl_->report_stream_subscribed) {
            InputReportBatch batch;
            if (!impl_->device->read_keyboard_reports(impl_->report_cursor, batch)) {
                impl_->monitor_status = InputMonitorStatus::FAILURE;
                impl_->input_healthy = false;
                impl_->status = KeyboardStatus::FAILURE;
                publish_state();
                return result;
            }
            impl_->monitor_status = batch.status;
            bool new_input_fact = false;
            if (batch.gap) {
                impl_->input_healthy = false;
                impl_->have_input_fact = false;
                impl_->last_input_sequence = 0;
            }
            for (std::size_t i = 0; i < batch.count; ++i) {
                const auto& event = batch.events[i];
                if (!event.state_valid) {
                    impl_->input_healthy = false;
                    continue;
                }
                const bool epoch_changed =
                    impl_->last_report_epoch != 0 && event.epoch != impl_->last_report_epoch;
                if (epoch_changed) {
                    impl_->have_input_fact = false;
                    impl_->last_input_sequence = 0;
                }
                impl_->last_report_epoch = event.epoch;
                if (impl_->have_input_fact && event.sequence <= impl_->last_input_sequence) {
                    continue;
                }
                const auto keys = decode_virtual_keys(event);
                if (!impl_->input_healthy || epoch_changed) {
                    block_active_until_release(impl_->event_state, impl_->config, keys);
                }
                new_input_fact = true;
                impl_->have_input_fact = true;
                impl_->last_input_sequence = event.sequence;
                impl_->latest_virtual_keys = keys;
                const auto polled = keyboard::detail::update_keyboard_events(
                    impl_->event_state, impl_->config, keys);
                for (std::size_t index = 0; index < polled.count; ++index) {
                    result.events.push_back(polled.events[index]);
                }
                impl_->input_healthy = batch.status == InputMonitorStatus::READY;
            }
            if (batch.status != InputMonitorStatus::READY) {
                impl_->input_healthy = false;
            }
            result.new_input_fact = new_input_fact;
            if (impl_->input_healthy && impl_->have_input_fact) {
                result.capture_virtual_keys = impl_->latest_virtual_keys;
                result.capture_state_valid = true;
            }
            publish_state();
            return result;
        }

        InputSnapshot snapshot;
        if (!impl_->device->poll_input(snapshot)) {
            impl_->monitor_status = InputMonitorStatus::FAILURE;
            impl_->input_healthy = false;
            impl_->status = KeyboardStatus::FAILURE;
            publish_state();
            return result;
        }

        impl_->monitor_status = snapshot.status;
        bool new_input_fact = false;
        if (snapshot.state_valid &&
            (!impl_->have_input_fact ||
             snapshot.sequence > impl_->last_input_sequence)) {
            new_input_fact = true;
            impl_->have_input_fact = true;
            impl_->last_input_sequence = snapshot.sequence;

            // 初次健康建立或故障恢复不能把缓存按住状态当成调试启动边沿。
            if (!impl_->input_healthy || snapshot.status != InputMonitorStatus::READY) {
                block_active_until_release(
                    impl_->event_state, impl_->config, snapshot.virtual_keys);
            }
            const auto polled = keyboard::detail::update_keyboard_events(
                impl_->event_state, impl_->config, snapshot.virtual_keys);
            result.events.reserve(polled.count);
            for (std::size_t index = 0; index < polled.count; ++index) {
                result.events.push_back(polled.events[index]);
            }
        }

        // READY 的同序号可维持 change-only monitor 的健康；发生过故障后，
        // 同一缓存序号不能恢复健康，必须等新的有效输入事实。
        const bool current_sequence = snapshot.state_valid &&
            impl_->have_input_fact &&
            snapshot.sequence == impl_->last_input_sequence;
        if (snapshot.status == InputMonitorStatus::READY &&
            current_sequence &&
            (new_input_fact || impl_->input_healthy)) {
            impl_->input_healthy = true;
        } else {
            impl_->input_healthy = false;
        }
        result.new_input_fact = new_input_fact;
        if (impl_->input_healthy) {
            result.capture_virtual_keys = snapshot.virtual_keys;
            result.capture_state_valid = true;
        }
        publish_state();
    } catch (...) {
        impl_->status = KeyboardStatus::FAILURE;
        impl_->monitor_status = InputMonitorStatus::FAILURE;
        impl_->input_healthy = false;
        result.events.clear();
        result.new_input_fact = false;
        publish_state();
    }
    return result;
}

void KeyboardListener::close() noexcept {
    if (!impl_) return;
    if (impl_->device && impl_->report_stream_subscribed) {
        impl_->device->set_keyboard_report_subscription(false);
    }
    impl_->report_stream_subscribed = false;
    impl_->report_cursor = {};
    impl_->event_state = {};
    impl_->monitor_status = InputMonitorStatus::CLOSED;
    impl_->input_healthy = false;
    impl_->have_input_fact = false;
    impl_->last_input_sequence = 0;
    impl_->last_report_epoch = 0;
    impl_->latest_virtual_keys.fill(false);
    impl_->status = KeyboardStatus::CLOSED;
}

KeyboardStatus KeyboardListener::status() const noexcept {
    return impl_ ? impl_->status : KeyboardStatus::FAILURE;
}
