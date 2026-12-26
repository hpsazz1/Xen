#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <WinSock2.h>
#include <WS2tcpip.h>

#ifdef ERROR
#undef ERROR
#endif

#include "capture/capture.h"
#include "capture/ndi_internal.h"
#include "capture/network_internal.h"
#include "capture/udp_internal.h"
#include "capture/xudp_internal.h"
#include "clock_sync/clock_sync.h"
#include "keyboard/keyboard.h"
#include "keyboard/keyboard_internal.h"
#include "log/log.h"
#include "mouse/input_report_internal.h"
#include "mouse/mouse.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#if XEN_HAS_NDI
#include <Processing.NDI.Lib.h>
#endif

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

class FakeInputDevice final : public IMouseController {
public:
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(
            const MouseMoveCommand&) noexcept override { return {}; }
    bool poll_input(InputSnapshot& snapshot) noexcept override {
        snapshot = snapshot_;
        return true;
    }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::DISABLED; }
    std::string last_error() const override { return {}; }

    InputSnapshot snapshot_;
};

void test_mouse_disabled_by_default() {
    MouseConfig config;
    auto mouse = MouseDeviceFactory::create(
        config, MouseOutputOwnerScope::CURRENT_PROCESS_TEST);
    expect(mouse && mouse->open(), "Win32 Mouse 后端应可初始化");
    expect(mouse && mouse->status() == MouseStatus::DISABLED,
           "物理输出默认必须为 DISABLED");
    expect(mouse && !mouse->move({1, 1}),
           "未显式允许 SendInput 时不得提交命令");
}

void test_ndi_silence_watchdog_tracks_first_frame_and_reopen() {
    using Watchdog = capture::detail::NdiSilenceWatchdog;
    const auto started = Watchdog::Clock::time_point{};
    Watchdog watchdog;
    watchdog.reset(started);

    expect(!watchdog.received_valid_frame() &&
               watchdog.timeout_ms(10000, 2000) == 10000,
           "NDI receiver 创建后、首帧前必须使用完整发现预算");
    expect(!watchdog.expired(started + std::chrono::milliseconds(9999),
                             10000, 2000) &&
               watchdog.expired(started + std::chrono::milliseconds(10000),
                                10000, 2000),
           "NDI 首帧发现预算必须在精确边界到期");

    const auto first_frame = started + std::chrono::milliseconds(4000);
    watchdog.record_valid_frame(first_frame);
    expect(watchdog.received_valid_frame() &&
               watchdog.timeout_ms(10000, 2000) == 2000,
           "NDI 收到有效首帧后必须切换为断流预算");
    expect(!watchdog.expired(first_frame + std::chrono::milliseconds(1999),
                             10000, 2000) &&
               watchdog.expired(first_frame + std::chrono::milliseconds(2000),
                                10000, 2000),
           "NDI 首帧后的断流预算必须从最后有效帧开始计算");

    const auto reopened = started + std::chrono::seconds(30);
    watchdog.reset(reopened);
    expect(!watchdog.received_valid_frame() &&
               watchdog.timeout_ms(10000, 2000) == 10000 &&
               !watchdog.expired(reopened + std::chrono::milliseconds(2000),
                                 10000, 2000),
           "NDI 同进程重新打开后必须重新进入首帧发现阶段");
}

void test_ndi_session_state_owns_discovery_and_connection_reasons() {
    using capture::detail::NdiSessionFailureReason;
    using capture::detail::NdiSessionStage;
    using capture::detail::NdiSessionState;
    using capture::detail::NdiSourceView;

    NdiSessionState state;
    const std::array<NdiSourceView, 1> exact_source{{
        {"Wanted Source", "ndi://wanted"}}};
    state.reset("Wanted Source");
    expect(state.observe_sources({}) &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::ZERO_SOURCES &&
               !state.observe_sources({}),
           "NDI 零源必须有稳定 owned reason，重复快照不得形成状态迁移");
    expect(state.observe_sources(exact_source) &&
               state.snapshot().stage == NdiSessionStage::SOURCE_SELECTED,
           "NDI 首次 wait 无变化后仍必须读取后续快照并选中精确源");

    const std::array<NdiSourceView, 1> other_source{{
        {"Other Source", "ndi://other"}}};
    state.reset("Wanted Source");
    expect(state.observe_sources(other_source) &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::SOURCE_NAME_NOT_FOUND &&
               state.snapshot().candidate_source_names ==
                   std::vector<std::string>{"Other Source"},
           "NDI 精确名称未匹配必须区别于零源并保留候选名");

    const std::array<NdiSourceView, 2> multiple_sources{{
        {"Source B", "ndi://b"}, {"Source A", "ndi://a"}}};
    state.reset("Auto");
    expect(state.observe_sources(multiple_sources) &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::SOURCE_SELECTION_AMBIGUOUS &&
               state.snapshot().candidate_source_names ==
                   std::vector<std::string>{"Source A", "Source B"},
           "NDI Auto 多源必须拒绝歧义并确定性拥有候选名");

    std::string selected_name = "Wanted Source";
    std::string selected_url = "ndi://wanted";
    const std::array<NdiSourceView, 1> selected_source{{
        {selected_name, selected_url}}};
    state.reset("Wanted Source");
    expect(state.observe_sources(selected_source) &&
               state.snapshot().stage == NdiSessionStage::SOURCE_SELECTED &&
               state.snapshot().selected_source.has_value(),
           "NDI 精确源必须推进到已选择层");
    selected_name.assign("mutated");
    selected_url.assign("mutated");
    expect(state.snapshot().selected_source->name == "Wanted Source" &&
               state.snapshot().selected_source->url == "ndi://wanted",
           "NDI 选源结果必须拥有 SDK 快照字符串，不能保存借用指针");

    expect(state.record_receiver_created(false) &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::RECEIVER_CREATE_FAILED,
           "NDI Receiver 创建失败不得回退为发现失败");
    state.observe_sources({});
    expect(state.terminal_reason() ==
               NdiSessionFailureReason::RECEIVER_CREATE_FAILED,
           "NDI 曾精确选源但 Receiver 创建失败后，不得被后续零源快照降级");

    state.reset("Wanted Source");
    state.observe_sources(exact_source);
    expect(state.record_receiver_created(true) &&
               state.snapshot().stage == NdiSessionStage::RECEIVER_CREATED &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::RECEIVER_CONNECT_TIMEOUT,
           "NDI Receiver 句柄创建不得冒充活动连接");
    expect(state.record_active_connections(1) &&
               state.snapshot().stage == NdiSessionStage::ACTIVE_CONNECTION &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::FIRST_FRAME_TIMEOUT &&
               !state.record_active_connections(1),
           "NDI 活动连接必须独立推进且重复轮询不得重复迁移");
    expect(state.record_valid_frame() &&
               state.snapshot().stage == NdiSessionStage::FIRST_VIDEO_FRAME,
           "NDI 首个有效视频帧必须形成独立完成证据");
    expect(state.record_receiver_error() &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::RECEIVER_CONNECTION_LOST,
           "NDI 首帧后的 receiver error 必须归为连接丢失");
    state.observe_sources(exact_source);
    state.record_receiver_created(true);
    state.record_active_connections(1);
    expect(state.record_valid_frame() &&
               state.snapshot().stage == NdiSessionStage::FIRST_VIDEO_FRAME &&
               !state.snapshot().receiver_connection_lost,
           "NDI receiver error 后必须允许同一会话重连并恢复首帧证据");

    state.reset("Wanted Source");
    expect(state.snapshot().stage == NdiSessionStage::DISCOVERING &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::ZERO_SOURCES,
           "NDI 同进程 reopen 必须清除上一会话的连接和首帧状态");
}

void test_ndi_receive_loop_watchdog_covers_receiver_errors() {
    using capture::detail::NdiReceiveLoopAction;
    using capture::detail::NdiReceiveLoopEvent;
    using capture::detail::NdiSessionFailureReason;
    using capture::detail::NdiSessionState;
    using capture::detail::NdiSilenceWatchdog;
    using capture::detail::NdiSourceView;

    constexpr int discovery_timeout_ms = 1000;
    constexpr int disconnect_timeout_ms = 200;
    const auto started = NdiSilenceWatchdog::Clock::time_point{};
    const std::array<NdiSourceView, 1> exact_source{{
        {"Wanted Source", "ndi://wanted"}}};

    NdiSessionState state;
    NdiSilenceWatchdog watchdog;
    state.reset("Wanted Source");
    state.observe_sources(exact_source);
    state.record_receiver_created(true);
    watchdog.reset(started);

    const auto single_none = capture::detail::advance_ndi_receive_loop(
        NdiReceiveLoopEvent::NON_VIDEO_FRAME, state, watchdog,
        started + std::chrono::milliseconds(1), discovery_timeout_ms,
        disconnect_timeout_ms);
    expect(single_none.action == NdiReceiveLoopAction::KEEP_RECEIVING &&
               state.terminal_reason() ==
                   NdiSessionFailureReason::RECEIVER_CONNECT_TIMEOUT,
           "NDI 单次 none 不得销毁已创建的 Receiver 或提前终止首帧等待");

    capture::detail::NdiReceiveLoopDecision error_decision;
    for (int elapsed_ms = 250;
         elapsed_ms <= discovery_timeout_ms;
         elapsed_ms += 250) {
        error_decision = capture::detail::advance_ndi_receive_loop(
            NdiReceiveLoopEvent::RECEIVER_ERROR, state, watchdog,
            started + std::chrono::milliseconds(elapsed_ms),
            discovery_timeout_ms, disconnect_timeout_ms);
        if (error_decision.action ==
                NdiReceiveLoopAction::RECONNECT_RECEIVER) {
            state.observe_sources(exact_source);
            state.record_receiver_created(true);
        }
    }
    expect(error_decision.action == NdiReceiveLoopAction::ACCESS_LOST &&
               error_decision.terminal_reason ==
                   NdiSessionFailureReason::RECEIVER_CONNECT_TIMEOUT,
           "NDI 连续 receiver error 越过首帧预算后必须有界 ACCESS_LOST，"
           "且不得降级为未知发现原因");

    state.reset("Wanted Source");
    state.observe_sources(exact_source);
    state.record_receiver_created(true);
    watchdog.reset(started);
    const auto reconnect = capture::detail::advance_ndi_receive_loop(
        NdiReceiveLoopEvent::RECEIVER_ERROR, state, watchdog,
        started + std::chrono::milliseconds(250), discovery_timeout_ms,
        disconnect_timeout_ms);
    expect(reconnect.action == NdiReceiveLoopAction::RECONNECT_RECEIVER &&
               reconnect.terminal_reason ==
                   NdiSessionFailureReason::RECEIVER_CONNECT_TIMEOUT,
           "NDI 截止前 receiver error 必须保留阶段 reason 并允许重连");
    state.observe_sources(exact_source);
    state.record_receiver_created(true);
    state.record_active_connections(1);
    state.record_valid_frame();
    const auto first_frame_at =
        started + std::chrono::milliseconds(900);
    watchdog.record_valid_frame(first_frame_at);
    const auto recovered = capture::detail::advance_ndi_receive_loop(
        NdiReceiveLoopEvent::NON_VIDEO_FRAME, state, watchdog,
        started + std::chrono::milliseconds(discovery_timeout_ms),
        discovery_timeout_ms, disconnect_timeout_ms);
    expect(recovered.action == NdiReceiveLoopAction::KEEP_RECEIVING,
           "NDI 截止前恢复首帧后必须切换到断流预算，不得按旧发现截止终止");
}

void test_invalid_keyboard_config() {
    KeyboardConfig config;
    config.aim_hold_virtual_keys = {0};
    KeyboardListener keyboard(config);
    expect(!keyboard.open() && keyboard.status() == KeyboardStatus::FAILURE,
           "非法虚拟键配置必须失败关闭");

    config.aim_hold_virtual_keys = {0x02};
    config.emergency_virtual_keys = {0x02};
    KeyboardListener conflicting_keyboard(config);
    expect(!conflicting_keyboard.open() &&
               conflicting_keyboard.status() == KeyboardStatus::FAILURE,
           "按住启用键与急停键相同时必须失败关闭");

    config.emergency_virtual_keys = {0x100};
    KeyboardListener out_of_range_keyboard(config);
    expect(!out_of_range_keyboard.open() &&
               out_of_range_keyboard.status() == KeyboardStatus::FAILURE,
           "超出 Win32 虚拟键范围的配置必须失败关闭");
}

void test_keyboard_event_state_machine() {
    KeyboardConfig config;
    config.aim_hold_virtual_keys = {0x02, 0x05};
    config.emergency_virtual_keys = {0x23, 0x06};
    config.runtime_toggle_virtual_keys = {0x77, 0x04};
    keyboard::detail::KeyboardEventState state;
    std::array<bool, 256> keys{};
    auto polled = keyboard::detail::update_keyboard_events(
        state, config, keys);
    expect(polled.count == 0, "初始未按键状态不应产生事件");

    keys[0x05] = true;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 1 &&
               polled.events[0].type ==
                   KeyboardEventType::AIM_HOLD_CHANGED &&
               polled.events[0].active,
           "按住启用键按下必须产生 active=true 边沿");
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 0, "持续按住不得重复产生启用事件");
    // 同一按键可同时作为其他模块许可；持续电平不能在输入分发层变成事件洪泛。
    std::size_t repeated_events = 0;
    for (int sample = 0; sample < 100000; ++sample)
        repeated_events += keyboard::detail::update_keyboard_events(state, config, keys).count;
    expect(repeated_events == 0, "持续按住十万次采样不得反复产生瞄准事件或积累待处理事件");

    keys[0x06] = true;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 1 &&
               polled.events[0].type == KeyboardEventType::EMERGENCY_STOP,
           "急停按下必须产生一次上升沿事件");
    keys[0x05] = false;
    keys[0x02] = true;
    keys[0x04] = true;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 1 &&
               polled.events[0].type == KeyboardEventType::RUNTIME_TOGGLE,
           "同组另一按住键接替时不得释放，鼠标中键应触发运行切换");

    keys[0x06] = false;
    keys[0x04] = false;
    keys[0x02] = false;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 1 &&
               polled.events[0].type ==
                   KeyboardEventType::AIM_HOLD_CHANGED &&
               !polled.events[0].active,
           "按住组全部释放后必须产生 active=false 边沿");

    keys[0x23] = true;
    keys[0x77] = true;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 2 &&
               polled.events[0].type == KeyboardEventType::EMERGENCY_STOP &&
               polled.events[1].type == KeyboardEventType::RUNTIME_TOGGLE,
           "键盘急停和运行切换上升沿必须按安全优先顺序报告");
    keys[0x23] = false;
    keys[0x77] = false;
    keyboard::detail::update_keyboard_events(state, config, keys);
    keys[0x77] = true;
    polled = keyboard::detail::update_keyboard_events(state, config, keys);
    expect(polled.count == 1 &&
               polled.events[0].type == KeyboardEventType::RUNTIME_TOGGLE,
           "同一个 F8 释放后再次按下必须产生第二次运行切换上升沿");
}

void test_debug_test_hotkey() {
    KeyboardConfig config; config.debug_test_virtual_keys = {0x79};
    auto device = std::make_shared<FakeInputDevice>();
    device->snapshot_.status = InputMonitorStatus::READY; device->snapshot_.state_valid = true;
    device->snapshot_.sequence = 1;
    config.debug_test_enabled = true;
    KeyboardListener listener(config,device); expect(listener.open(), "调试绑定应可初始化");
    device->snapshot_.virtual_keys[0x79] = true;
    expect(listener.poll().events.empty(), "启动时已按住测试键不能直接执行");
    device->snapshot_.virtual_keys[0x79] = false; ++device->snapshot_.sequence; listener.poll();
    device->snapshot_.virtual_keys[0x79] = true; ++device->snapshot_.sequence;
    auto event = listener.poll();
    expect(event.events.size() == 1 && event.events[0].type == KeyboardEventType::DEBUG_TEST, "释放重按产生一次调试事件");
    for (int i=0;i<5;++i) { ++device->snapshot_.sequence; expect(listener.poll().events.empty(), "长按测试键不能重复执行"); }
    device->snapshot_.status = InputMonitorStatus::STALE; device->snapshot_.state_valid = false; listener.poll();
    device->snapshot_.status = InputMonitorStatus::READY; device->snapshot_.state_valid = true; ++device->snapshot_.sequence;
    expect(listener.poll().events.empty(), "健康恢复仍按住不能重新启动");
    device->snapshot_.virtual_keys[0x79] = false; ++device->snapshot_.sequence; listener.poll();
    device->snapshot_.virtual_keys[0x79] = true; ++device->snapshot_.sequence;
    event = listener.poll(); expect(event.events.size() == 1 && event.events[0].type == KeyboardEventType::DEBUG_TEST, "恢复后释放重按才允许新事件");
    config.debug_test_enabled = false;
    keyboard::detail::KeyboardEventState state;
    expect(keyboard::detail::update_keyboard_events(state,config,device->snapshot_.virtual_keys).count == 0, "独立开关关闭不得产生调试事件");
    for (const bool enabled : {false, true}) {
        config.debug_test_enabled = enabled;
        for (const int key : {0, 256, 1, 0x57, 0x41, 0x53, 0x44}) {
            config.debug_test_virtual_keys = {key};
            expect(!valid_keyboard_config(config), "调试开关不放宽虚拟键范围及左键、WASD限制");
        }
        config.debug_test_virtual_keys = {0x79, 0x79};
        expect(!valid_keyboard_config(config), "禁用或启用调试均拒绝组内重复绑定");
        config.debug_test_virtual_keys = {0x77};
        expect(valid_keyboard_config(config) == !enabled,
               "禁用调试的旧F8允许复用，重新启用时仍拒绝运行切换冲突");
    }
    config.debug_test_virtual_keys = {0x05}; expect(valid_keyboard_config(config), "未被占用侧键应与现有快捷键一致支持");
}

void test_disabled_debug_binding_reused_by_enabled_keyboard_events() {
    for (const auto expected_event : {
             KeyboardEventType::RUNTIME_TOGGLE,
             KeyboardEventType::AIM_HOLD_CHANGED,
             KeyboardEventType::EMERGENCY_STOP,
             KeyboardEventType::ANOMALY_MARK}) {
        KeyboardConfig config;
        config.debug_test_enabled = false;
        config.debug_test_virtual_keys = {'J'};
        switch (expected_event) {
            case KeyboardEventType::RUNTIME_TOGGLE:
                config.runtime_toggle_virtual_keys = {'J'}; break;
            case KeyboardEventType::AIM_HOLD_CHANGED:
                config.aim_hold_virtual_keys = {'J'}; break;
            case KeyboardEventType::EMERGENCY_STOP:
                config.emergency_virtual_keys = {'J'}; break;
            case KeyboardEventType::ANOMALY_MARK:
                config.anomaly_mark_virtual_keys = {'J'}; break;
            default: break;
        }
        auto device = std::make_shared<FakeInputDevice>();
        device->snapshot_.status = InputMonitorStatus::READY;
        device->snapshot_.state_valid = true;
        device->snapshot_.sequence = 1;
        KeyboardListener listener(config, device);
        const bool opened = listener.open();
        expect(opened && listener.status() == KeyboardStatus::READY,
               "禁用调试旧键被启用功能复用时监听器必须正常打开");
        if (opened) {
            const auto initial = listener.poll();
            expect(initial.input_healthy && initial.events.empty(),
                   "合法共键配置应先建立健康的释放基线");
            device->snapshot_.virtual_keys['J'] = true;
            ++device->snapshot_.sequence;
            const auto pressed = listener.poll();
            expect(pressed.input_healthy && pressed.events.size() == 1 &&
                       pressed.events[0].type == expected_event && pressed.events[0].active,
                   "复用J仅产生已启用功能事件，不产生禁用调试事件");
            ++device->snapshot_.sequence;
            expect(listener.poll().events.empty(), "复用J持续按住不重复产生事件");
            device->snapshot_.virtual_keys['J'] = false;
            ++device->snapshot_.sequence;
            const auto released = listener.poll();
            expect(expected_event == KeyboardEventType::AIM_HOLD_CHANGED
                       ? released.events.size() == 1 &&
                             released.events[0].type == expected_event && !released.events[0].active
                       : released.events.empty(),
                   "复用J释放只产生瞄准许可必要的释放边沿");
            listener.close();
        }
        config.debug_test_enabled = true;
        KeyboardListener conflicting_listener(config, device);
        expect(!conflicting_listener.open() &&
                   conflicting_listener.status() == KeyboardStatus::FAILURE,
               "重新启用调试必须在监听器打开前拒绝复用键冲突");
    }
}
void test_keyboard_listener_uses_selected_device() {
    auto device = std::make_shared<FakeInputDevice>();
    device->snapshot_.status = InputMonitorStatus::READY;
    device->snapshot_.state_valid = true;
    device->snapshot_.sequence = 1;
    KeyboardListener listener(KeyboardConfig{}, device);
    expect(listener.open(), "共享输入设备监听器必须可初始化");

    device->snapshot_.virtual_keys[0x02] = true;
    auto polled = listener.poll();
    expect(polled.input_healthy && polled.new_input_fact &&
               polled.sequence == 1 && polled.events.size() == 1U &&
               polled.events[0].type ==
                   KeyboardEventType::AIM_HOLD_CHANGED &&
               polled.events[0].active,
           "所选设备右键必须产生瞄准按住事件");

    for (const InputMonitorStatus status : {
             InputMonitorStatus::WAITING,
             InputMonitorStatus::STALE,
             InputMonitorStatus::FAILURE,
             InputMonitorStatus::CLOSED}) {
        device->snapshot_.status = status;
        device->snapshot_.state_valid = false;
        polled = listener.poll();
        expect(polled.events.empty() && !polled.input_healthy &&
                   !polled.new_input_fact && polled.sequence == 1,
               "所选设备非 READY 状态不得猜测释放或清除最近输入事实");
    }

    device->snapshot_ = {};
    device->snapshot_.status = InputMonitorStatus::FAILURE;
    device->snapshot_.state_valid = true;
    device->snapshot_.sequence = 1;
    polled = listener.poll();
    expect(polled.events.empty() && !polled.input_healthy &&
               !polled.new_input_fact,
           "故障状态的同序号缓存不得伪造瞄准释放事件");

    device->snapshot_.sequence = 2;
    polled = listener.poll();
    expect(polled.events.size() == 1U &&
               polled.events[0].type ==
                   KeyboardEventType::AIM_HOLD_CHANGED &&
               !polled.events[0].active && polled.new_input_fact &&
               !polled.input_healthy,
           "故障同时携带严格新序号时，真实释放事实仍必须到达");

    device->snapshot_ = {};
    device->snapshot_.status = InputMonitorStatus::READY;
    device->snapshot_.state_valid = true;
    device->snapshot_.sequence = 3;
    device->snapshot_.virtual_keys[0x23] = true;
    device->snapshot_.virtual_keys[0x77] = true;
    polled = listener.poll();
    expect(polled.input_healthy && polled.events.size() == 2U &&
               polled.events[0].type ==
                   KeyboardEventType::EMERGENCY_STOP &&
               polled.events[1].type ==
                   KeyboardEventType::RUNTIME_TOGGLE,
           "所选设备 End/F8 必须按急停优先顺序生成事件");

    KeyboardListener unverified_listener(KeyboardConfig{});
    expect(unverified_listener.open(),
           "无 owned input source 的 Listener 仍应允许 UI 生命周期初始化");
    polled = unverified_listener.poll();
    expect(polled.monitor_status == InputMonitorStatus::UNVERIFIED &&
               !polled.input_healthy && polled.events.empty(),
           "GetAsyncKeyState fallback 不得声明可验证输入或按键事实");

    // 验证 MouseMoveReceipt::estimated_effect_at() 中位估算与回退语义
    {
        const auto t0 = std::chrono::steady_clock::now();
        MouseMoveReceipt ack_receipt;
        ack_receipt.succeeded = true;
        ack_receipt.protocol_ack_received = true;
        ack_receipt.protocol_send_at = t0;
        ack_receipt.protocol_ack_received_at = t0 + std::chrono::microseconds(600);
        ack_receipt.backend_completed_at = t0 + std::chrono::microseconds(800);
        expect(ack_receipt.estimated_effect_at() == t0 + std::chrono::microseconds(300),
               "MouseMoveReceipt 具备 send/ack 时应估算中位生效时刻");
        MouseMoveReceipt fallback_receipt;
        fallback_receipt.succeeded = true;
        fallback_receipt.backend_completed_at = t0 + std::chrono::microseconds(500);
        expect(fallback_receipt.estimated_effect_at() == fallback_receipt.backend_completed_at,
               "MouseMoveReceipt 无协议 ACK 时应回退 backend_completed_at");
    }

    // 验证环形事件流消费在单次 poll() 内完整保留快按上升+下降沿
    class StreamInputDevice final : public IMouseController {
    public:
        bool open() noexcept override { return true; }
        MouseMoveReceipt move(const MouseMoveCommand&) noexcept override { return {}; }
        bool poll_input(InputSnapshot&) noexcept override { return false; }
        void close() noexcept override {}
        MouseStatus status() const noexcept override { return MouseStatus::READY; }
        std::string last_error() const override { return {}; }
        bool set_keyboard_report_subscription(bool enabled) noexcept override {
            return buffer.subscribe(enabled);
        }
        bool read_keyboard_reports(InputReportCursor& cursor, InputReportBatch& batch) noexcept override {
            buffer.read(cursor, batch);
            return true;
        }
        void push_key_j(bool down) noexcept {
            InputReportEvent ev;
            ev.state_valid = true;
            ev.received_at_steady_ns = 1000;
            if (down) ev.keyboard_usages[0] = 0x0d; // HID usage 'J'
            buffer.publish(ev);
        }
        mouse::detail::MovementReportBuffer buffer;
    };
    {
        KeyboardConfig stream_cfg;
        stream_cfg.aim_hold_virtual_keys = {'J'};
        auto stream_dev = std::make_shared<StreamInputDevice>();
        KeyboardListener stream_listener(stream_cfg, stream_dev);
        expect(stream_listener.open(), "支持环形流的设备监听器必须可打开");
        stream_dev->push_key_j(false); // 建立基线
        (void)stream_listener.poll();
        stream_dev->push_key_j(true);  // 同帧内先按下
        stream_dev->push_key_j(false); // 同帧内立刻松开
        const auto batch_poll = stream_listener.poll();
        expect(batch_poll.input_healthy && batch_poll.new_input_fact &&
                   batch_poll.events.size() == 2U &&
                   batch_poll.events[0].type == KeyboardEventType::AIM_HOLD_CHANGED &&
                   batch_poll.events[0].active &&
                   batch_poll.events[1].type == KeyboardEventType::AIM_HOLD_CHANGED &&
                   !batch_poll.events[1].active,
               "环形事件流必须在单次 poll() 内无损保留快按上升与下降沿");
        stream_listener.close();
    }
}

void test_invalid_capture_config() {
    CaptureConfig config;
    config.roi_width = 0;
    auto capture = create_capture(config);
    expect(capture && !capture->open(),
           "非法 ROI 必须在访问 DXGI 设备前被拒绝");
    expect(capture && capture->status() == CaptureStatus::INVALID_CONFIG,
           "非法 Capture 配置应返回明确状态");
}

void fill_udp_slot(
        const std::shared_ptr<capture::detail::UdpDecodedFrame>& slot,
        std::uint64_t sequence,
        unsigned char marker) {
    expect(slot != nullptr, "UDP 解码池应提供可写槽");
    if (!slot) return;
    slot->bgr.create(2, 2, CV_8UC3);
    slot->bgr.setTo(cv::Scalar(marker, marker, marker));
    slot->timing.sequence = sequence;
    slot->timing.captured_at = std::chrono::steady_clock::now();
    slot->source_width = 2;
    slot->source_height = 2;
}

void test_udp_latest_frame_pool() {
    capture::detail::UdpLatestFramePool pool;
    auto first = pool.acquire_write();
    fill_udp_slot(first, 1, 10);
    first->timing.capture_stages.ndi_valid = true;
    pool.publish(first);
    auto second = pool.acquire_write();
    fill_udp_slot(second, 2, 20);
    second->timing.capture_stages.ndi_valid = true;
    pool.publish(second);

    CapturedFrame output;
    expect(pool.take_latest(0, output) && output.timing.sequence == 2,
           "UDP 队列必须跳过未消费旧帧并返回最新帧");
    expect(output.timing.source_dropped_frames == 1,
           "覆盖未消费 UDP 帧时必须累计源端丢帧");
    expect(output.timing.capture_stages.ndi_valid &&
               std::isfinite(
                   output.timing.capture_stages.pool_publish_ms) &&
               output.timing.capture_stages.pool_publish_ms >= 0.0,
           "网络最新帧池必须在发布锁内固化可读取的 publish 耗时");
    expect(output.bgr_storage &&
           output.bgr.at<cv::Vec3b>(0, 0)[0] == 20,
           "UDP 输出必须通过 storage 所有权保持解码槽有效");
    expect(!pool.take_latest(2, output),
           "同一 UDP 帧不得被重复交付");

    first.reset();
    second.reset();
    auto third = pool.acquire_write();
    fill_udp_slot(third, 3, 30);
    if (third) third->timing.capture_stages = {};
    pool.publish(third);
    expect(third && !third->timing.capture_stages.ndi_valid &&
               third->timing.capture_stages.pool_publish_ms == 0.0,
           "未启用性能探针时网络池不得制造伪造的分段耗时");
    expect(output.bgr.at<cv::Vec3b>(0, 0)[0] == 20,
           "发布新帧不得覆写消费者仍持有的 UDP 缓冲");
}

void test_udp_pool_is_bounded() {
    capture::detail::UdpLatestFramePool pool;
    std::array<std::shared_ptr<capture::detail::UdpDecodedFrame>,
               capture::detail::UdpLatestFramePool::kSlotCount> writers;
    for (auto& writer : writers) writer = pool.acquire_write();
    expect(!pool.acquire_write(),
           "UDP 解码池满载时必须拒绝写槽而不是扩容");
    pool.record_drop();
    expect(pool.dropped_frames() == 1,
           "UDP 解码池满载丢弃必须可观测");
    writers.front().reset();
    expect(pool.acquire_write() != nullptr,
           "释放 UDP 槽后必须能够继续接收新帧");
}

void test_udp_frame_geometry() {
    CaptureConfig config;
    config.backend = CaptureBackend::UDP_MJPEG;
    config.roi_width = 320;
    config.roi_height = 320;

    capture::detail::UdpFrameGeometry geometry;
    config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
    config.udp_source_width = 2560;
    config.udp_source_height = 1440;
    expect(capture::detail::resolve_udp_frame_geometry(
               config, 320, 320, geometry),
           "主机中心 1:1 预裁剪几何必须可解析");
    expect(geometry.source_width == 2560 &&
               geometry.source_height == 1440 &&
               geometry.source_roi_x == 1120.0 &&
               geometry.source_roi_y == 560.0 &&
               geometry.decoded_roi_width == 320 &&
               geometry.decoded_roi_height == 320 &&
               geometry.source_pixels_per_pixel_x == 1.0 &&
               geometry.source_pixels_per_pixel_y == 1.0,
           "2560x1440 主机中心 320x320 ROI 必须映射到 (1120,560)");

    config.udp_frame_layout = UdpFrameLayout::FULL_FRAME_SCALED;
    expect(capture::detail::resolve_udp_frame_geometry(
               config, 640, 360, geometry),
           "缩放完整帧几何必须可解析");
    expect(geometry.source_roi_x == 640.0 &&
               geometry.source_roi_y == 80.0 &&
               geometry.source_pixels_per_pixel_x == 4.0 &&
               geometry.source_pixels_per_pixel_y == 4.0,
           "640x360 完整帧中心 320x320 ROI 必须按主机像素比例映射");

    config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
    config.udp_source_width = 300;
    expect(!capture::detail::resolve_udp_frame_geometry(
               config, 320, 320, geometry),
           "完整 FOV 小于 OBS 预裁剪帧时必须安全失败");
}

void test_xen_metadata_geometry() {
    capture::detail::XenFrameMetadata metadata;
    expect(capture::detail::parse_xen_frame_metadata(
               "<xen version=\"1\" source_width=\"2560\" "
               "source_height=\"1440\" roi_x=\"1120\" roi_y=\"560\" "
               "roi_width=\"320\" roi_height=\"320\"/>", metadata),
           "NDI Xen metadata 必须能被严格解析");
    expect(metadata.source_width == 2560 && metadata.source_height == 1440 &&
               metadata.roi_x == 1120 && metadata.roi_y == 560 &&
               metadata.roi_width == 320 && metadata.roi_height == 320,
           "NDI metadata 的主机 FOV 与 ROI 坐标必须保持原值");
    capture::detail::NetworkGeometryConfig config;
    config.layout = NetworkFrameLayout::CENTER_CROP_1_TO_1;
    config.roi_width = 160;
    config.roi_height = 160;
    capture::detail::NetworkFrameGeometry geometry;
    expect(!capture::detail::resolve_network_frame_geometry(
               config, 320, 320, geometry, &metadata),
           "metadata ROI 与本地 Detector ROI 尺寸不一致时必须拒绝");
    expect(!capture::detail::parse_xen_frame_metadata(
               "<xen version=\"1\" source_width=\"2560\" "
               "source_height=\"1440\" roi_x=\"1120\" roi_y=\"560\" "
               "roi_width=\"320\" roi_height=\"320\" extra=\"1\"/>",
               metadata),
           "NDI metadata 出现未知属性时必须拒绝而不是猜测");
}

void test_invalid_udp_capture_config() {
    CaptureConfig config;
    config.backend = CaptureBackend::UDP_MJPEG;
    config.udp_url.clear();
    auto capture = create_capture(config);
    expect(capture && !capture->open(),
           "空 UDP 地址必须在访问网络前被拒绝");
    expect(capture && capture->status() == CaptureStatus::INVALID_CONFIG,
           "非法 UDP Capture 配置应返回明确状态");
    expect(std::string(CaptureBackendName(config.backend)) == "UDP_MJPEG",
           "UDP Capture 后端名称必须稳定可观测");

    config.udp_url = "udp://127.0.0.1:5000";
    config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
    auto missing_source = create_capture(config);
    expect(missing_source && !missing_source->open() &&
               missing_source->status() == CaptureStatus::INVALID_CONFIG,
           "中心预裁剪模式缺少主机完整 FOV 时必须在监听前失败");
}

capture::detail::XudpFrameDescriptor make_xudp_descriptor(
        std::uint64_t frame_id,
        std::size_t frame_size,
        std::uint32_t encoded_width = 320,
        std::uint32_t encoded_height = 320) {
    capture::detail::XudpFrameDescriptor descriptor;
    descriptor.stream_id = 0x0102030405060708ULL;
    descriptor.frame_id = frame_id;
    descriptor.frame_size = static_cast<std::uint32_t>(frame_size);
    descriptor.encoded_width = encoded_width;
    descriptor.encoded_height = encoded_height;
    descriptor.source_width = 2560;
    descriptor.source_height = 1440;
    descriptor.source_roi_x = 1120;
    descriptor.source_roi_y = 560;
    descriptor.source_roi_width = 320;
    descriptor.source_roi_height = 320;
    descriptor.frame_rate_n = 60000;
    descriptor.frame_rate_d = 1001;
    descriptor.sent_timestamp_ns = 123456789ULL + frame_id;
    return descriptor;
}

using XudpRange = std::pair<std::size_t, std::size_t>;

std::vector<std::vector<std::uint8_t>> make_xudp_packets(
        const capture::detail::XudpFrameDescriptor& descriptor,
        std::span<const std::uint8_t> payload,
        std::span<const XudpRange> ranges = {}) {
    std::vector<XudpRange> default_ranges;
    if (ranges.empty()) {
        const std::size_t first = payload.size() / 3;
        const std::size_t second = payload.size() / 3;
        default_ranges = {
            {0, first},
            {first, second},
            {first + second, payload.size() - first - second}};
        ranges = default_ranges;
    }
    std::array<std::uint8_t, capture::detail::kXudpSha256Bytes> sha256{};
    expect(capture::detail::compute_xudp_frame_sha256(
               descriptor, payload, sha256),
           "XUDP 测试帧 SHA-256 必须可计算");

    std::vector<std::vector<std::uint8_t>> packets;
    packets.reserve(ranges.size());
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        const auto [offset, size] = ranges[index];
        capture::detail::XudpPacketHeader header;
        header.frame = descriptor;
        header.fragment_index = static_cast<std::uint16_t>(index);
        header.fragment_count = static_cast<std::uint16_t>(ranges.size());
        header.fragment_offset = static_cast<std::uint32_t>(offset);
        header.fragment_payload_size = static_cast<std::uint32_t>(size);
        header.frame_sha256 = sha256;
        std::vector<std::uint8_t> packet;
        const bool in_bounds = offset <= payload.size() &&
                               size <= payload.size() - offset;
        expect(in_bounds && capture::detail::serialize_xudp_packet(
                   header, in_bounds ? payload.subspan(offset, size)
                                     : std::span<const std::uint8_t>{},
                   packet),
               "XUDP 测试分片必须可序列化");
        packets.push_back(std::move(packet));
    }
    return packets;
}

std::vector<std::uint8_t> make_xudp_incomplete_packet(
        const capture::detail::XudpFrameDescriptor& descriptor) {
    capture::detail::XudpPacketHeader header;
    header.frame = descriptor;
    header.fragment_index = 0;
    header.fragment_count = 2;
    header.fragment_offset = 0;
    header.fragment_payload_size = 1;
    const std::array<std::uint8_t, 1> payload{{0x5a}};
    std::vector<std::uint8_t> packet;
    expect(capture::detail::serialize_xudp_packet(
               header, payload, packet),
           "XUDP 大帧资源测试首片必须可序列化");
    return packet;
}

capture::detail::XudpConsumeResult consume_xudp_packets(
        capture::detail::XudpFrameAssembler& assembler,
        const std::vector<std::vector<std::uint8_t>>& packets,
        std::span<const std::size_t> order,
        capture::detail::XudpCompletedFrame& completed) {
    auto result = capture::detail::XudpConsumeResult::IGNORED;
    for (const std::size_t index : order) {
        result = assembler.consume_packet(
            packets[index], std::chrono::steady_clock::now(), completed);
        if (result == capture::detail::XudpConsumeResult::FRAME) {
            // 协议层合成payload测试显式接受；真实JPEG验证由回环入口覆盖。
            expect(assembler.accept_frame(completed), "XUDP complete protocol fixture accepts once");
        }
    }
    return result;
}

void test_xudp_packetizer_boundaries() {
    std::vector<std::uint8_t> payload(3000);
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<std::uint8_t>(index % 251U);
    }
    const auto descriptor = make_xudp_descriptor(8, payload.size(), 320, 320);
    capture::detail::XudpFramePacketizer packetizer;
    expect(packetizer.prepare_frame(descriptor, payload, 1400) &&
               packetizer.fragment_count() == 3,
           "XUDP Packetizer 必须按 1400 字节数据报上限计算三个连续分片");

    std::size_t expected_offset = 0;
    for (std::size_t index = 0; index < packetizer.fragment_count(); ++index) {
        std::vector<std::uint8_t> packet;
        capture::detail::XudpPacketHeader header;
        std::span<const std::uint8_t> fragment;
        const bool serialized = packetizer.serialize_fragment(
            index, payload, packet);
        expect(serialized && packet.size() <= 1400 &&
                   capture::detail::parse_xudp_packet(
                       packet, header, fragment) &&
                   header.fragment_index == index &&
                   header.fragment_count == packetizer.fragment_count() &&
                   header.fragment_offset == expected_offset &&
                   header.fragment_payload_size == fragment.size(),
               "XUDP Packetizer 分片必须连续、不重叠且不超过数据报上限");
        expected_offset += fragment.size();
    }
    expect(expected_offset == payload.size(),
           "XUDP Packetizer 全部分片必须恰好覆盖完整帧");

    const std::vector<std::uint8_t> relocated_payload = payload;
    std::vector<std::uint8_t> packet;
    expect(!packetizer.serialize_fragment(0, relocated_payload, packet),
           "XUDP Packetizer 必须拒绝 prepare 后更换 payload 地址");
    expect(!packetizer.prepare_frame(
               descriptor, payload, capture::detail::kXudpHeaderBytes),
           "XUDP Packetizer 必须拒绝无法容纳 payload 的数据报上限");
}

void test_xudp_serialization_and_reassembly() {
    const std::vector<std::uint8_t> payload{
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    const auto descriptor = make_xudp_descriptor(9, payload.size(), 2, 3);
    const std::array<XudpRange, 1> single_range{{{0, payload.size()}}};
    const auto single = make_xudp_packets(descriptor, payload, single_range);
    expect(single.size() == 1 &&
               single[0].size() ==
                   capture::detail::kXudpHeaderBytes + payload.size(),
           "XUDP 数据报必须使用固定 124 字节头");
    if (single.empty()) return;
    const auto& bytes = single.front();
    expect(bytes[0] == 'X' && bytes[1] == 'U' && bytes[2] == 'D' &&
               bytes[3] == 'P' && bytes[4] == 0 && bytes[5] == 1 &&
               bytes[12] == 0x01 && bytes[19] == 0x08 &&
               bytes[27] == 9,
           "XUDP magic、版本和 64 位字段必须按大端序编码");

    capture::detail::XudpPacketHeader parsed;
    std::span<const std::uint8_t> parsed_payload;
    expect(capture::detail::parse_xudp_packet(
               bytes, parsed, parsed_payload) &&
               parsed.frame.stream_id == descriptor.stream_id &&
               parsed.frame.frame_id == descriptor.frame_id &&
               parsed.frame.source_roi_x == 1120 &&
               std::equal(parsed_payload.begin(), parsed_payload.end(),
                          payload.begin()),
           "XUDP 大端序序列化与解析必须完整往返");

    const auto packets = make_xudp_packets(descriptor, payload);
    capture::detail::XudpFrameAssembler assembler;
    capture::detail::XudpCompletedFrame completed;
    const std::array<std::size_t, 2> first_order{{2, 0}};
    expect(consume_xudp_packets(
               assembler, packets, first_order, completed) ==
               capture::detail::XudpConsumeResult::INCOMPLETE,
           "XUDP 乱序分片在未齐时必须保持 INCOMPLETE");
    expect(assembler.consume_packet(
               packets[2], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::IGNORED,
           "内容与范围相同的重复 XUDP 分片必须幂等忽略");
    expect(assembler.consume_packet(
               packets[1], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::FRAME &&
               std::equal(completed.jpeg.begin(), completed.jpeg.end(),
                          payload.begin()),
           "XUDP 三个乱序分片必须重组为原始完整帧");
}

void test_xudp_rejects_invalid_fragments() {
    const std::vector<std::uint8_t> payload{
        1, 2, 3, 4, 5, 6};
    const auto descriptor = make_xudp_descriptor(20, payload.size(), 2, 3);
    const auto packets = make_xudp_packets(descriptor, payload);
    capture::detail::XudpCompletedFrame completed;

    capture::detail::XudpFrameAssembler conflict_assembler;
    expect(conflict_assembler.consume_packet(
               packets[0], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::INCOMPLETE,
           "冲突测试首分片必须先进入在途状态");
    auto conflicting_packet = packets[0];
    conflicting_packet.back() ^= 0xff;
    expect(conflict_assembler.consume_packet(
               conflicting_packet, std::chrono::steady_clock::now(),
               completed) ==
               capture::detail::XudpConsumeResult::INVALID_PACKET &&
               conflict_assembler.transport_invalid_packets() == 1,
           "同索引但内容冲突的 XUDP 重复分片必须拒绝");
    expect(conflict_assembler.consume_packet(
               packets[1], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::IGNORED,
           "已判冲突的 XUDP 帧不得由后续分片复活");

    const std::array<XudpRange, 3> gap_ranges{{
        {0, 2}, {3, 2}, {5, 1}}};
    const auto gap_packets = make_xudp_packets(
        make_xudp_descriptor(21, payload.size(), 2, 3), payload, gap_ranges);
    capture::detail::XudpFrameAssembler gap_assembler;
    const std::array<std::size_t, 3> order{{0, 1, 2}};
    expect(consume_xudp_packets(
               gap_assembler, gap_packets, order, completed) ==
               capture::detail::XudpConsumeResult::INVALID_PACKET,
           "分片齐全但覆盖存在缺口时必须拒绝 XUDP 帧");

    const std::array<XudpRange, 3> overlap_ranges{{
        {0, 3}, {2, 2}, {4, 2}}};
    const auto overlap_packets = make_xudp_packets(
        make_xudp_descriptor(22, payload.size(), 2, 3), payload,
        overlap_ranges);
    capture::detail::XudpFrameAssembler overlap_assembler;
    expect(consume_xudp_packets(
               overlap_assembler, overlap_packets, order, completed) ==
               capture::detail::XudpConsumeResult::INVALID_PACKET,
           "分片覆盖发生重叠时必须拒绝 XUDP 帧");

    const std::array<XudpRange, 1> single_range{{{0, payload.size()}}};
    auto tampered_packets = make_xudp_packets(
        make_xudp_descriptor(23, payload.size(), 2, 3), payload,
        single_range);
    tampered_packets[0][92] ^= 0xff;
    capture::detail::XudpFrameAssembler hash_assembler;
    expect(hash_assembler.consume_packet(
               tampered_packets[0], std::chrono::steady_clock::now(),
               completed) ==
               capture::detail::XudpConsumeResult::INVALID_PACKET,
           "帧 SHA-256 与完整 payload 不一致时必须拒绝 XUDP 帧");
}

void test_xudp_sequence_and_geometry() {
    const std::vector<std::uint8_t> payload{1, 2, 3, 4, 5, 6};
    capture::detail::XudpFrameAssembler assembler;
    capture::detail::XudpCompletedFrame completed;
    const std::array<std::size_t, 3> order{{0, 1, 2}};
    const auto frame1 = make_xudp_packets(
        make_xudp_descriptor(1, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(assembler, frame1, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME,
           "XUDP 序号测试第一帧必须完整发布");
    const auto frame2 = make_xudp_packets(
        make_xudp_descriptor(2, payload.size(), 2, 3), payload);
    expect(assembler.consume_packet(
               frame2[0], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::INCOMPLETE,
           "XUDP 第二帧缺片时必须保持在途状态");
    const auto frame3 = make_xudp_packets(
        make_xudp_descriptor(3, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(assembler, frame3, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME &&
               completed.source_received_frames == 2 &&
               completed.transport_dropped_frames == 1,
           "源帧号从 1 跳到 3 时必须统计一帧传输丢失");

    capture::detail::XudpFrameAssembler bounded_assembler;
    const auto frame10 = make_xudp_packets(
        make_xudp_descriptor(10, payload.size(), 2, 3), payload);
    const auto frame11 = make_xudp_packets(
        make_xudp_descriptor(11, payload.size(), 2, 3), payload);
    const auto frame12 = make_xudp_packets(
        make_xudp_descriptor(12, payload.size(), 2, 3), payload);
    const auto frame13 = make_xudp_packets(
        make_xudp_descriptor(13, payload.size(), 2, 3), payload);
    expect(bounded_assembler.consume_packet(
               frame10[0], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::INCOMPLETE &&
               bounded_assembler.consume_packet(
                   frame11[0], std::chrono::steady_clock::now(), completed) ==
                   capture::detail::XudpConsumeResult::INCOMPLETE &&
               bounded_assembler.consume_packet(
                   frame12[0], std::chrono::steady_clock::now(), completed) ==
                   capture::detail::XudpConsumeResult::INCOMPLETE &&
               bounded_assembler.consume_packet(
                   frame13[0], std::chrono::steady_clock::now(), completed) ==
                   capture::detail::XudpConsumeResult::INCOMPLETE,
           "第四个 XUDP 在途帧必须复用固定槽而不是扩容失败");
    expect(bounded_assembler.consume_packet(
               frame10[1], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::IGNORED,
           "三槽满载后迟到旧帧不得挤掉更新的在途帧");
    expect(bounded_assembler.consume_packet(
               frame13[1], std::chrono::steady_clock::now(), completed) ==
               capture::detail::XudpConsumeResult::INCOMPLETE &&
               bounded_assembler.consume_packet(
                   frame13[2], std::chrono::steady_clock::now(), completed) ==
                   capture::detail::XudpConsumeResult::FRAME,
           "三槽淘汰最旧帧后必须仍可完成最新 XUDP 帧");

    capture::detail::XudpFrameAssembler stream_assembler;
    const auto old_stream_frame1 = make_xudp_packets(
        make_xudp_descriptor(1, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(
               stream_assembler, old_stream_frame1, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME,
           "XUDP 旧发送会话首帧必须发布");
    auto new_stream_descriptor =
        make_xudp_descriptor(1, payload.size(), 2, 3);
    ++new_stream_descriptor.stream_id;
    const auto new_stream_frame1 = make_xudp_packets(
        new_stream_descriptor, payload);
    expect(consume_xudp_packets(
               stream_assembler, new_stream_frame1, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME,
           "发送端重启更换 stream_id 后必须接受新流首帧");
    const auto delayed_old_frame = make_xudp_packets(
        make_xudp_descriptor(2, payload.size(), 2, 3), payload);
    expect(stream_assembler.consume_packet(
               delayed_old_frame[0], std::chrono::steady_clock::now(),
               completed) == capture::detail::XudpConsumeResult::IGNORED,
           "新流建立后旧 stream_id 的迟到包必须忽略而不能切回旧流");

    CaptureConfig config;
    config.backend = CaptureBackend::XUDP_JPEG;
    config.roi_width = 320;
    config.roi_height = 320;
    capture::detail::NetworkFrameGeometry geometry;
    const auto roi_descriptor = make_xudp_descriptor(1, 100);
    expect(capture::detail::resolve_xudp_frame_geometry(
               config, roi_descriptor, geometry) &&
               geometry.source_width == 2560 &&
               geometry.source_height == 1440 &&
               geometry.source_roi_x == 1120.0 &&
               geometry.source_roi_y == 560.0 &&
               geometry.source_pixels_per_pixel_x == 1.0 &&
               geometry.source_pixels_per_pixel_y == 1.0,
           "XUDP 320x320 主机 ROI 必须固定映射到 (1120,560)");

    auto scaled_descriptor = make_xudp_descriptor(2, 100, 640, 360);
    scaled_descriptor.source_roi_x = 0;
    scaled_descriptor.source_roi_y = 0;
    scaled_descriptor.source_roi_width = 2560;
    scaled_descriptor.source_roi_height = 1440;
    expect(capture::detail::resolve_xudp_frame_geometry(
               config, scaled_descriptor, geometry) &&
               geometry.source_roi_x == 640.0 &&
               geometry.source_roi_y == 80.0 &&
               geometry.source_pixels_per_pixel_x == 4.0 &&
               geometry.source_pixels_per_pixel_y == 4.0,
           "XUDP 缩放完整帧必须按 (4,4) 比例还原主机坐标");
}

void test_xudp_incomplete_challenger_preserves_active_stream() {
    const std::vector<std::uint8_t> payload{1, 2, 3, 4, 5, 6};
    const std::array<std::size_t, 3> order{{0, 1, 2}};
    capture::detail::XudpFrameAssembler assembler;
    capture::detail::XudpCompletedFrame completed;

    const auto active_frame1 = make_xudp_packets(
        make_xudp_descriptor(1, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(
               assembler, active_frame1, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME,
           "XUDP 活动流首帧必须完整发布");

    auto challenger_descriptor =
        make_xudp_descriptor(1, payload.size(), 2, 3);
    ++challenger_descriptor.stream_id;
    const auto challenger_frame = make_xudp_packets(
        challenger_descriptor, payload);
    expect(assembler.consume_packet(
               challenger_frame[0], std::chrono::steady_clock::now(),
               completed) == capture::detail::XudpConsumeResult::INCOMPLETE,
           "XUDP 新 stream 的单个合法分片只能建立待确认流");

    const auto active_frame2 = make_xudp_packets(
        make_xudp_descriptor(2, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(
               assembler, active_frame2, order, completed) ==
               capture::detail::XudpConsumeResult::FRAME &&
               completed.descriptor.stream_id ==
                   make_xudp_descriptor(2, payload.size(), 2, 3).stream_id &&
               completed.descriptor.frame_id == 2,
           "未完成的新 stream 不得驱逐仍可产出完整帧的活动流");
}

void test_xudp_challenger_shares_three_slot_payload_budget() {
    capture::detail::XudpFrameAssembler assembler;
    capture::detail::XudpCompletedFrame completed;
    for (std::uint64_t frame_id = 10; frame_id < 13; ++frame_id) {
        const auto packet = make_xudp_incomplete_packet(
            make_xudp_descriptor(
                frame_id, capture::detail::kXudpMaxFrameBytes));
        expect(assembler.consume_packet(
                   packet, std::chrono::steady_clock::now(), completed) ==
                   capture::detail::XudpConsumeResult::INCOMPLETE,
               "XUDP 三个最大在途帧必须占满既有固定槽");
    }

    auto challenger_descriptor = make_xudp_descriptor(
        1, capture::detail::kXudpMaxFrameBytes);
    ++challenger_descriptor.stream_id;
    const auto challenger_packet =
        make_xudp_incomplete_packet(challenger_descriptor);
    expect(assembler.consume_packet(
               challenger_packet, std::chrono::steady_clock::now(),
               completed) == capture::detail::XudpConsumeResult::INCOMPLETE,
           "XUDP 待确认流首片必须保持 probation");
    expect(assembler.retained_payload_capacity_bytes() <=
               3 * capture::detail::kXudpMaxFrameBytes,
           "XUDP challenger 必须复用三槽 payload budget，不能暗增第四个 8MiB buffer");
}

#if XEN_HAS_NDI

unsigned short reserve_loopback_port();

bool wait_for_capture_frame(ICapture& capture,
                            std::uint64_t after_sequence,
                            CapturedFrame& frame);

class NdiClockSourceFixture final {
public:
    bool open() {
        const unsigned short port = reserve_loopback_port();
        if (port == 0) return false;
        url_ = "udp://127.0.0.1:" + std::to_string(port);
        if (!server_.open({url_})) return false;
        worker_ = std::thread([this]() {
            while (!stop_.load(std::memory_order_acquire)) {
                server_.serve_once(20);
            }
        });
        return true;
    }

    ~NdiClockSourceFixture() {
        stop_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
        server_.close();
    }

    const std::string& url() const noexcept { return url_; }

private:
    clock_sync::Server server_;
    std::atomic<bool> stop_{false};
    std::thread worker_;
    std::string url_;
};

void send_ndi_test_frame(NDIlib_send_instance_t sender,
                         cv::Scalar color,
                         const std::string& metadata) {
    cv::Mat frame(320, 320, CV_8UC4,
                  cv::Scalar(color[0], color[1], color[2], 255.0));
    NDIlib_video_frame_v2_t video{};
    video.xres = frame.cols;
    video.yres = frame.rows;
    video.FourCC = NDIlib_FourCC_type_BGRX;
    video.frame_rate_N = 240;
    video.frame_rate_D = 1;
    video.frame_format_type = NDIlib_frame_format_type_progressive;
    video.timecode = NDIlib_send_timecode_synthesize;
    video.p_data = frame.data;
    video.line_stride_in_bytes = static_cast<int>(frame.step);
    video.p_metadata = metadata.c_str();
    NDIlib_send_send_video_v2(sender, &video);
}

void test_ndi_loopback() {
    NdiClockSourceFixture clock_source;
    const bool clock_source_ready = clock_source.open();
    expect(clock_source_ready,
           "NDI 回环必须启动独立源机时钟旁路");

    CaptureConfig config;
    config.backend = CaptureBackend::NDI;
    config.ndi_source_name = "Auto";
    config.ndi_discovery_timeout_ms = 500;
    config.ndi_receive_timeout_ms = 50;
    config.ndi_disconnect_timeout_ms = 500;
    config.ndi_clock_sync_url = clock_source.url();
    config.ndi_clock_sync_interval_ms = 50;
    config.ndi_clock_sync_timeout_ms = 40;
    config.ndi_clock_mapping_max_age_ms = 500;
    config.enable_performance_probes = true;
    config.ndi_frame_layout = NetworkFrameLayout::CENTER_CROP_1_TO_1;
    config.ndi_require_frame_metadata = true;
    config.roi_width = 320;
    config.roi_height = 320;
    config.acquire_timeout_ms = 20;

    auto capture = create_capture(config);
    expect(capture && capture->open(),
           "NDI Capture 必须能在真实 SDK 下打开");
    if (!capture || capture->status() == CaptureStatus::UNSUPPORTED) return;

    NDIlib_send_create_t sender_settings{};
    sender_settings.p_ndi_name = "Xen NDI Loopback Sender";
    sender_settings.clock_video = false;
    sender_settings.clock_audio = false;
    NDIlib_send_instance_t sender = NDIlib_send_create(&sender_settings);
    expect(sender != nullptr, "NDI 回环测试发送端必须创建成功");
    if (!sender) {
        capture->close();
        return;
    }
    const std::string metadata =
        "<xen version=\"1\" source_width=\"2560\" "
        "source_height=\"1440\" roi_x=\"1120\" roi_y=\"560\" "
        "roi_width=\"320\" roi_height=\"320\"/>";
    for (int index = 0; index < 20; ++index) {
        send_ndi_test_frame(
            sender, cv::Scalar(24.0, 96.0, 208.0), metadata);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    CapturedFrame frame;
    const bool received_first = wait_for_capture_frame(*capture, 0, frame);
    expect(received_first && frame.bgr.cols == 320 &&
               frame.bgr.rows == 320 && frame.bgr.type() == CV_8UC3,
           "NDI BGRX 回环必须输出 320x320 BGR ROI");
    expect(received_first && frame.source_width == 2560 &&
               frame.source_height == 1440 && frame.roi_x == 1120.0 &&
               frame.roi_y == 560.0 &&
               frame.source_pixels_per_pixel_x == 1.0 &&
               frame.source_pixels_per_pixel_y == 1.0,
           "NDI metadata 必须将辅机接收帧映射到主机 (1120,560)");
    expect(received_first && frame.timing.source_fps == 240.0 &&
               frame.timing.source_received_frames > 0,
           "NDI 240 Hz 帧必须携带 SDK 源帧率与接收统计");
    expect(received_first && frame.timing.source_timestamp_valid &&
               frame.timing.source_time_basis ==
                   SourceTimeBasis::NDI_SDK_SUBMISSION,
           "NDI 帧必须保留 SDK submission 原始时间和明确语义");
    const auto valid_timing = [](double value) {
        return std::isfinite(value) && value >= 0.0;
    };
    expect(received_first && frame.timing.capture_stages.ndi_valid &&
               !frame.timing.capture_stages.runtime_handoff_valid &&
               valid_timing(frame.timing.capture_stages.receive_call_ms) &&
               valid_timing(frame.timing.capture_stages.metadata_ms) &&
               valid_timing(frame.timing.capture_stages.geometry_ms) &&
               valid_timing(frame.timing.capture_stages.pool_acquire_ms) &&
               valid_timing(frame.timing.capture_stages.color_convert_ms) &&
               valid_timing(frame.timing.capture_stages.pool_publish_ms) &&
               frame.timing.capture_stages.runtime_capture_grab_ms == 0.0 &&
               frame.timing.capture_stages.runtime_queue_publish_ms == 0.0,
           "NDI 性能探针必须发布有限非负的 Capture 分段耗时，且不伪造 Runtime 交接耗时");
    const cv::Scalar first_mean = received_first
        ? cv::mean(frame.bgr) : cv::Scalar{};

    bool received_second = false;
    bool performance_query_observed =
        received_first &&
        frame.timing.capture_stages.performance_query_sampled;
    bool performance_query_valid = !performance_query_observed ||
        valid_timing(frame.timing.capture_stages.performance_query_ms);
    bool queue_probe_observed = received_first &&
        frame.timing.capture_stages.queue_depth_sampled;
    bool queue_probe_valid = !queue_probe_observed ||
        (valid_timing(frame.timing.capture_stages.queue_query_ms) &&
         frame.timing.capture_stages.queued_video_frames >= 0 &&
         frame.timing.capture_stages.queued_audio_frames >= 0 &&
         frame.timing.capture_stages.queued_metadata_frames >= 0);
    bool source_mapping_observed =
        received_first && frame.timing.source_time_timing_valid;
    bool source_mapping_valid = !source_mapping_observed ||
        (frame.timing.source_clock_status == SourceClockStatus::VALID &&
         frame.timing.source_clock_sample_count >= 3 &&
         valid_timing(frame.timing.source_clock_uncertainty_ms) &&
         frame.timing.source_time_at <= frame.timing.captured_at);
    std::uint64_t after_sequence = frame.timing.sequence;
    const auto probe_deadline = std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < probe_deadline &&
           (!received_second || !performance_query_observed ||
            !queue_probe_observed || !source_mapping_observed)) {
        send_ndi_test_frame(
            sender, cv::Scalar(208.0, 48.0, 20.0), metadata);
        if (wait_for_capture_frame(*capture, after_sequence, frame)) {
            received_second = true;
            after_sequence = frame.timing.sequence;
            const auto& stages = frame.timing.capture_stages;
            if (stages.performance_query_sampled) {
                performance_query_observed = true;
                performance_query_valid = performance_query_valid &&
                    valid_timing(stages.performance_query_ms);
            }
            if (stages.queue_depth_sampled) {
                queue_probe_observed = true;
                queue_probe_valid = queue_probe_valid &&
                    valid_timing(stages.queue_query_ms) &&
                    stages.queued_video_frames >= 0 &&
                    stages.queued_audio_frames >= 0 &&
                    stages.queued_metadata_frames >= 0;
            }
            if (frame.timing.source_time_timing_valid) {
                source_mapping_observed = true;
                source_mapping_valid = source_mapping_valid &&
                    frame.timing.source_clock_status ==
                        SourceClockStatus::VALID &&
                    frame.timing.source_clock_sample_count >= 3 &&
                    valid_timing(
                        frame.timing.source_clock_uncertainty_ms) &&
                    frame.timing.source_time_at <=
                        frame.timing.captured_at;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const cv::Scalar second_mean = received_second
        ? cv::mean(frame.bgr) : cv::Scalar{};
    expect(received_second &&
               std::abs(first_mean[0] - second_mean[0]) > 100.0,
           "NDI 连续变化帧不得重放首次输入");
    expect(performance_query_observed && performance_query_valid,
           "NDI 探针必须观测并计时周期性 SDK performance 查询");
    expect(queue_probe_observed && queue_probe_valid,
           "NDI 探针必须在首帧或一秒周期内发布合法 SDK queue 深度");
    expect(source_mapping_observed && source_mapping_valid,
           "NDI 240 Hz/320 ROI 回环必须建立 SDK submission 到本机 steady 的有效映射");

    NDIlib_send_destroy(sender);
    bool access_lost = false;
    const auto disconnect_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < disconnect_deadline) {
        const CaptureStatus status = capture->grab(frame);
        if (status == CaptureStatus::ACCESS_LOST) {
            access_lost = true;
            break;
        }
        if (status != CaptureStatus::FRAME &&
            status != CaptureStatus::NO_FRAME) {
            break;
        }
    }
    expect(access_lost,
           "NDI 源断开超过阈值后必须进入 ACCESS_LOST");
    capture->close();
}

#else

void test_ndi_unsupported_without_sdk() {
    CaptureConfig config;
    config.backend = CaptureBackend::NDI;
    auto capture = create_capture(config);
    expect(capture && !capture->open() &&
               capture->status() == CaptureStatus::UNSUPPORTED,
           "未安装 NDI SDK 时选择 NDI 必须明确返回 UNSUPPORTED");
}

#endif

class WinsockSession {
public:
    WinsockSession() {
        WSADATA data{};
        ready_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }

    ~WinsockSession() {
        if (ready_) WSACleanup();
    }

    bool ready() const noexcept { return ready_; }

private:
    bool ready_ = false;
};

unsigned short reserve_loopback_port() {
    const SOCKET socket_handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_handle == INVALID_SOCKET) return 0;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(socket_handle, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) == SOCKET_ERROR) {
        closesocket(socket_handle);
        return 0;
    }
    int address_size = sizeof(address);
    if (getsockname(socket_handle, reinterpret_cast<sockaddr*>(&address),
                    &address_size) == SOCKET_ERROR) {
        closesocket(socket_handle);
        return 0;
    }
    closesocket(socket_handle);
    return ntohs(address.sin_port);
}

bool send_fragmented_jpeg(SOCKET socket_handle,
                          const sockaddr_in& destination,
                          const std::vector<unsigned char>& jpeg) {
    if (jpeg.size() < 4) return false;
    const std::array<std::pair<std::size_t, std::size_t>, 3> fragments{{
        {0, 1},
        {1, jpeg.size() - 2},
        {jpeg.size() - 1, 1},
    }};
    for (const auto [offset, size] : fragments) {
        const int sent = sendto(
            socket_handle,
            reinterpret_cast<const char*>(jpeg.data() + offset),
            static_cast<int>(size), 0,
            reinterpret_cast<const sockaddr*>(&destination),
            sizeof(destination));
        if (sent != static_cast<int>(size)) return false;
    }
    return true;
}

bool send_xudp_datagrams(
        SOCKET socket_handle,
        const sockaddr_in& destination,
        const std::vector<std::vector<std::uint8_t>>& packets,
        std::span<const std::size_t> order) {
    for (const std::size_t index : order) {
        if (index >= packets.size()) return false;
        const auto& packet = packets[index];
        const int sent = sendto(
            socket_handle,
            reinterpret_cast<const char*>(packet.data()),
            static_cast<int>(packet.size()), 0,
            reinterpret_cast<const sockaddr*>(&destination),
            sizeof(destination));
        if (sent != static_cast<int>(packet.size())) return false;
    }
    return true;
}

bool wait_for_capture_frame(ICapture& capture,
                            std::uint64_t after_sequence,
                            CapturedFrame& frame) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const CaptureStatus status = capture.grab(frame);
        if (status == CaptureStatus::FRAME &&
            frame.timing.sequence > after_sequence) {
            return true;
        }
        if (status != CaptureStatus::FRAME &&
            status != CaptureStatus::NO_FRAME) {
            return false;
        }
    }
    return false;
}

void test_empty_datagrams_cannot_extend_valid_frame_deadline(CaptureBackend backend,
                                                           bool restore_valid_frame) {
    WinsockSession winsock;
    const auto port = reserve_loopback_port();
    expect(winsock.ready() && port != 0, "空数据报回归必须取得回环端口");
    if (!winsock.ready() || port == 0) return;
    CaptureConfig config;
    config.backend = backend;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(port);
    config.udp_read_timeout_ms = 100;
    config.udp_disconnect_timeout_ms = 500;
    config.roi_width = 320; config.roi_height = 320;
    config.acquire_timeout_ms = 10;
    auto capture = create_capture(config);
    if (!capture || !capture->open()) { expect(false, "空数据报回归必须打开生产Capture"); return; }
    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sender == INVALID_SOCKET) { expect(false, "空数据报发送器必须打开"); return; }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    destination.sin_port = htons(port);
    std::atomic<bool> sending{true};
    std::atomic<int> empty_sent{0};
    std::thread empty_sender([&] {
        while (sending.load()) {
            if (sendto(sender, "", 0, 0, reinterpret_cast<const sockaddr*>(&destination),
                       sizeof(destination)) == 0) ++empty_sent;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    CapturedFrame frame;
    if (restore_valid_frame) {
        std::vector<std::uint8_t> jpeg;
        cv::imencode(".jpg", cv::Mat(320, 320, CV_8UC3, cv::Scalar(30, 70, 120)), jpeg);
        for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
            const int before = empty_sent.load();
            const auto started = std::chrono::steady_clock::now();
            while (empty_sent.load() < before + 5 &&
                   std::chrono::steady_clock::now() - started < std::chrono::milliseconds(250))
                std::this_thread::yield();
            bool sent = false;
            if (backend == CaptureBackend::UDP_MJPEG) {
                sent = send_fragmented_jpeg(sender, destination, jpeg);
            } else {
                const auto packets = make_xudp_packets(make_xudp_descriptor(sequence, jpeg.size()), jpeg);
                const std::array<std::size_t, 3> order{{0, 1, 2}};
                sent = send_xudp_datagrams(sender, destination, packets, order);
            }
            expect(sent && wait_for_capture_frame(*capture, sequence - 1, frame),
                   "首次等待与有效帧后空数据报在期限内恢复时均须继续发布新JPEG帧");
            frame.bgr.release(); frame.bgr_storage.reset();
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
    while (capture->status() != CaptureStatus::ACCESS_LOST && std::chrono::steady_clock::now() < deadline)
        capture->grab(frame);
    expect(empty_sent.load() > 0 && capture->status() == CaptureStatus::ACCESS_LOST,
           std::string(CaptureBackendName(backend)) + (restore_valid_frame
               ? "恢复有效帧后持续空数据报必须按有效帧期限断流" : "首帧前持续空数据报必须超时"));
    sending = false;
    empty_sender.join();
    closesocket(sender);
    capture->close();
}

void test_udp_mjpeg_loopback() {
    WinsockSession winsock;
    expect(winsock.ready(), "Winsock 必须可用于 UDP 回环测试");
    if (!winsock.ready()) return;
    const unsigned short port = reserve_loopback_port();
    expect(port != 0, "UDP 回环测试必须取得临时端口");
    if (port == 0) return;

    cv::Mat first_source(320, 320, CV_8UC3, cv::Scalar(24, 96, 208));
    cv::Mat second_source(320, 320, CV_8UC3, cv::Scalar(208, 48, 20));
    std::vector<unsigned char> first_jpeg;
    std::vector<unsigned char> second_jpeg;
    expect(cv::imencode(".jpg", first_source, first_jpeg) &&
               cv::imencode(".jpg", second_source, second_jpeg) &&
               !first_jpeg.empty() && !second_jpeg.empty(),
           "UDP 回环测试必须生成两张内容不同的真实 JPEG 帧");
    if (first_jpeg.empty() || second_jpeg.empty()) return;

    CaptureConfig config;
    config.backend = CaptureBackend::UDP_MJPEG;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(port);
    config.udp_read_timeout_ms = 50;
    config.udp_disconnect_timeout_ms = 300;
    config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
    config.udp_source_width = 2560;
    config.udp_source_height = 1440;
    config.roi_width = 320;
    config.roi_height = 320;
    config.acquire_timeout_ms = 20;

    auto capture = create_capture(config);
    const bool opened = capture && capture->open();
    expect(opened, "生产 UDP Capture 必须能打开本机 MJPEG 数据流" +
                       (capture ? ": " + capture->last_error() : ""));
    if (!opened) return;

    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    expect(sender != INVALID_SOCKET, "UDP 回环发送套接字必须创建成功");
    if (sender == INVALID_SOCKET) {
        capture->close();
        return;
    }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    destination.sin_port = htons(port);

    expect(send_fragmented_jpeg(sender, destination, first_jpeg),
           "第一张 JPEG 的 SOI/EOI 跨数据报发送必须成功");
    CapturedFrame frame;
    const bool received_first = wait_for_capture_frame(*capture, 0, frame);
    const std::uint64_t first_sequence = frame.timing.sequence;
    const cv::Scalar first_mean = received_first
        ? cv::mean(frame.bgr) : cv::Scalar{};
    expect(received_first && !frame.bgr.empty() &&
               frame.bgr.type() == CV_8UC3 && frame.bgr.cols == 320 &&
               frame.bgr.rows == 320,
           "UDP Capture 必须重组跨数据报标记并解码 320x320 BGR 帧");
    expect(received_first && frame.source_width == 2560 &&
               frame.source_height == 1440 && frame.encoded_width == 320 &&
               frame.encoded_height == 320 && frame.roi_x == 1120.0 &&
               frame.roi_y == 560.0 &&
               frame.source_pixels_per_pixel_x == 1.0 &&
               frame.source_pixels_per_pixel_y == 1.0,
           "辅机收到的 320x320 帧必须保留主机 2560x1440 中心 ROI 语义");

    expect(send_fragmented_jpeg(sender, destination, second_jpeg),
           "第二张变化 JPEG 的跨数据报发送必须成功");
    const bool received_second = wait_for_capture_frame(
        *capture, first_sequence, frame);
    const cv::Scalar second_mean = received_second
        ? cv::mean(frame.bgr) : cv::Scalar{};
    expect(received_second && frame.timing.sequence > first_sequence &&
               std::abs(first_mean[0] - second_mean[0]) > 100.0,
           "连续 UDP 帧内容变化时输出必须随输入变化，不能重放旧帧");

    closesocket(sender);
    bool access_lost = false;
    const auto disconnect_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < disconnect_deadline) {
        const CaptureStatus status = capture->grab(frame);
        if (status == CaptureStatus::ACCESS_LOST) {
            access_lost = true;
            break;
        }
        if (status != CaptureStatus::FRAME &&
            status != CaptureStatus::NO_FRAME) {
            break;
        }
    }
    expect(access_lost,
           "UDP 长时间无可解码帧时必须进入 ACCESS_LOST 而非无限等待");
    capture->close();
}

void test_xudp_jpeg_loopback() {
    WinsockSession winsock;
    expect(winsock.ready(), "Winsock 必须可用于 XUDP 回环测试");
    if (!winsock.ready()) return;
    const unsigned short port = reserve_loopback_port();
    expect(port != 0, "XUDP 回环测试必须取得临时端口");
    if (port == 0) return;

    cv::Mat first_source(320, 320, CV_8UC3, cv::Scalar(32, 80, 220));
    cv::Mat third_source(320, 320, CV_8UC3, cv::Scalar(220, 40, 16));
    std::vector<std::uint8_t> first_jpeg;
    std::vector<std::uint8_t> third_jpeg;
    expect(cv::imencode(".jpg", first_source, first_jpeg) &&
               cv::imencode(".jpg", third_source, third_jpeg) &&
               !first_jpeg.empty() && !third_jpeg.empty(),
           "XUDP 回环测试必须生成两张内容不同的真实 JPEG 帧");
    if (first_jpeg.empty() || third_jpeg.empty()) return;

    CaptureConfig config;
    config.backend = CaptureBackend::XUDP_JPEG;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(port);
    config.udp_read_timeout_ms = 50;
    config.udp_disconnect_timeout_ms = 300;
    // 这些裸 UDP 字段故意不完整；XUDP 必须只信任协议头中的主机几何。
    config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
    config.udp_source_width = 0;
    config.udp_source_height = 0;
    config.roi_width = 320;
    config.roi_height = 320;
    config.acquire_timeout_ms = 20;

    auto capture = create_capture(config);
    const bool opened = capture && capture->open();
    expect(opened, "生产 XUDP Capture 必须能打开本机协议流" +
                       (capture ? ": " + capture->last_error() : ""));
    if (!opened) return;

    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    expect(sender != INVALID_SOCKET, "XUDP 回环发送套接字必须创建成功");
    if (sender == INVALID_SOCKET) {
        capture->close();
        return;
    }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    destination.sin_port = htons(port);

    const std::array<std::size_t, 3> unordered{{2, 0, 1}};
    const auto first_packets = make_xudp_packets(
        make_xudp_descriptor(1, first_jpeg.size()), first_jpeg);
    expect(send_xudp_datagrams(
               sender, destination, first_packets, unordered),
           "第一张 XUDP JPEG 的乱序分片发送必须成功");
    CapturedFrame frame;
    const bool received_first = wait_for_capture_frame(*capture, 0, frame);
    const std::uint64_t first_sequence = frame.timing.sequence;
    const cv::Scalar first_mean = received_first
        ? cv::mean(frame.bgr) : cv::Scalar{};
    expect(received_first && !frame.bgr.empty() &&
               frame.bgr.type() == CV_8UC3 && frame.bgr.cols == 320 &&
               frame.bgr.rows == 320 && frame.source_width == 2560 &&
               frame.source_height == 1440 && frame.roi_x == 1120.0 &&
               frame.roi_y == 560.0 &&
               frame.source_pixels_per_pixel_x == 1.0 &&
               frame.source_pixels_per_pixel_y == 1.0,
           "XUDP 320x320 帧必须携带主机 2560x1440 的中心 ROI 坐标");
    expect(received_first && frame.timing.source_sequence_valid &&
               frame.timing.source_sequence == 1 &&
               frame.timing.source_received_frames == 1 &&
               std::abs(frame.timing.source_fps - 60000.0 / 1001.0) < 0.001,
           "XUDP 首帧必须发布源帧号、接收计数与源 FPS");

    const auto missing_packets = make_xudp_packets(
        make_xudp_descriptor(2, first_jpeg.size()), first_jpeg);
    const std::array<std::size_t, 1> only_first{{0}};
    expect(send_xudp_datagrams(
               sender, destination, missing_packets, only_first),
           "缺片 XUDP 帧的首分片发送必须成功");
    const std::array<std::uint8_t, 4> malformed{{'B', 'A', 'D', '!'}};
    expect(sendto(
               sender, reinterpret_cast<const char*>(malformed.data()),
               static_cast<int>(malformed.size()), 0,
               reinterpret_cast<const sockaddr*>(&destination),
               sizeof(destination)) == static_cast<int>(malformed.size()),
           "XUDP 异常数据报发送必须成功");

    const auto third_descriptor = make_xudp_descriptor(3, third_jpeg.size());
    const auto third_packets = make_xudp_packets(
        third_descriptor, third_jpeg);
    expect(send_xudp_datagrams(
               sender, destination, third_packets, unordered),
           "第三张 XUDP JPEG 的乱序分片发送必须成功");
    const bool received_third = wait_for_capture_frame(
        *capture, first_sequence, frame);
    const cv::Scalar third_mean = received_third
        ? cv::mean(frame.bgr) : cv::Scalar{};
    expect(received_third && frame.timing.sequence > first_sequence &&
               std::abs(first_mean[0] - third_mean[0]) > 100.0,
           "XUDP 连续有效帧必须随输入变化，不能重放旧帧");
    expect(received_third && frame.timing.source_sequence_valid &&
               frame.timing.source_sequence == 3 &&
               frame.timing.source_received_frames == 2 &&
               frame.timing.transport_dropped_frames == 1 &&
               frame.timing.transport_invalid_packets >= 1 &&
               frame.timing.source_timestamp_valid &&
               frame.timing.source_timestamp ==
                   static_cast<std::int64_t>(
                       third_descriptor.sent_timestamp_ns),
           "XUDP 必须分开报告源帧号缺口、异常包和发送时间戳");

    closesocket(sender);
    bool access_lost = false;
    const auto disconnect_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < disconnect_deadline) {
        const CaptureStatus status = capture->grab(frame);
        if (status == CaptureStatus::ACCESS_LOST) {
            access_lost = true;
            break;
        }
        if (status != CaptureStatus::FRAME &&
            status != CaptureStatus::NO_FRAME) {
            break;
        }
    }
    expect(access_lost,
           "XUDP 长时间无完整有效帧时必须进入 ACCESS_LOST");
    capture->close();
}

void test_xudp_clock_sync_loopback() {
    WinsockSession winsock;
    expect(winsock.ready(), "Winsock 必须可用于 XUDP 时钟同步回环测试");
    if (!winsock.ready()) return;
    const unsigned short xudp_port = reserve_loopback_port();
    const unsigned short clock_port = reserve_loopback_port();
    expect(xudp_port != 0 && clock_port != 0 && xudp_port != clock_port,
           "XUDP 时钟同步回环必须取得两个独立临时端口");
    if (xudp_port == 0 || clock_port == 0 || xudp_port == clock_port) return;

    clock_sync::Server clock_server;
    const std::string clock_url =
        "udp://127.0.0.1:" + std::to_string(clock_port);
    const bool clock_opened = clock_server.open({clock_url});
    expect(clock_opened,
           "XUDP 回环必须启动 clock_sync::Server");
    if (!clock_opened) return;
    std::atomic<bool> stop_clock{false};
    std::thread clock_thread([&]() {
        while (!stop_clock.load(std::memory_order_acquire)) {
            clock_server.serve_once(20);
        }
    });

    std::vector<std::uint8_t> jpeg;
    expect(cv::imencode(".jpg", cv::Mat(320, 320, CV_8UC3, cv::Scalar(64, 128, 192)), jpeg) &&
               !jpeg.empty(),
           "XUDP 时钟同步回环必须生成有效 JPEG");

    CaptureConfig config;
    config.backend = CaptureBackend::XUDP_JPEG;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(xudp_port);
    config.udp_read_timeout_ms = 20;
    config.udp_disconnect_timeout_ms = 1000;
    config.ndi_clock_sync_url = clock_url;
    config.ndi_clock_sync_interval_ms = 50;
    config.ndi_clock_sync_timeout_ms = 40;
    config.ndi_clock_mapping_max_age_ms = 500;
    config.roi_width = 320;
    config.roi_height = 320;
    config.acquire_timeout_ms = 20;

    auto capture = create_capture(config);
    const bool opened = capture && capture->open();
    expect(opened, "启用时钟同步的 XUDP Capture 必须成功打开");
    if (!opened) {
        stop_clock.store(true, std::memory_order_release);
        clock_thread.join();
        clock_server.close();
        return;
    }

    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    expect(sender != INVALID_SOCKET, "XUDP 时钟同步回环发送套接字必须创建成功");
    if (sender != INVALID_SOCKET) {
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        destination.sin_port = htons(xudp_port);
        const std::array<std::size_t, 3> order{{0, 1, 2}};
        CapturedFrame frame;
        bool mapped_valid = false;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(1500);
        std::uint64_t frame_id = 1;
        while (std::chrono::steady_clock::now() < deadline && !mapped_valid) {
            auto descriptor = make_xudp_descriptor(frame_id++, jpeg.size());
            descriptor.sent_timestamp_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
            const auto packets = make_xudp_packets(descriptor, jpeg);
            if (send_xudp_datagrams(sender, destination, packets, order) &&
                capture->grab(frame) == CaptureStatus::FRAME &&
                frame.timing.source_time_timing_valid) {
                mapped_valid =
                    frame.timing.source_time_basis ==
                        SourceTimeBasis::XUDP_CAPTURE &&
                    frame.timing.source_clock_status ==
                        SourceClockStatus::VALID &&
                    frame.timing.source_clock_sample_count >= 3 &&
                    frame.timing.source_time_at <= frame.timing.captured_at;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        expect(mapped_valid,
               "XUDP 接入 clock_sync::Server 后必须把采集 UTC 映射到本机 steady 有效区间");
        closesocket(sender);
    }

    capture->close();
    stop_clock.store(true, std::memory_order_release);
    clock_thread.join();
    clock_server.close();
}

void test_xudp_acceptance_lifetime() {
    capture::detail::XudpFrameAssembler assembler;
    capture::detail::XudpCompletedFrame completed;
    const std::vector<std::uint8_t> payload{1, 2, 3, 4, 5, 6};
    const std::array<std::size_t, 3> order{{0, 1, 2}};
    const auto initial = make_xudp_packets(make_xudp_descriptor(1, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(assembler, initial, order, completed) ==
           capture::detail::XudpConsumeResult::FRAME, "XUDP acceptance lifetime starts with A");
    auto challenger = make_xudp_descriptor(1, payload.size(), 2, 3);
    ++challenger.stream_id;
    const auto packets = make_xudp_packets(challenger, payload);
    for (const auto& packet : packets)
        assembler.consume_packet(packet, std::chrono::steady_clock::now(), completed);
    auto stale = completed;
    expect(assembler.source_received_frames() == 1, "Unaccepted B does not increment accepted count");
    const auto next = make_xudp_packets(make_xudp_descriptor(2, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(assembler, next, order, completed) ==
           capture::detail::XudpConsumeResult::FRAME && !assembler.accept_frame(stale) &&
           !assembler.accept_frame(completed) && assembler.source_received_frames() == 2,
           "Next packet invalidates pending B; accepted A cannot be accepted twice");
    for (const auto& packet : packets)
        assembler.consume_packet(packet, std::chrono::steady_clock::now(), completed);
    assembler.reset();
    expect(!assembler.accept_frame(completed) && assembler.source_received_frames() == 0,
           "Reset invalidates pending acceptance and clears counts");
    expect(consume_xudp_packets(assembler, initial, order, completed) ==
           capture::detail::XudpConsumeResult::FRAME, "Reset permits a fresh A");
    // 活动流完成但解码方拒绝的帧保留高水位，并计入下一有效帧的缺口。
    for (const auto& packet : next)
        assembler.consume_packet(packet, std::chrono::steady_clock::now(), completed);
    expect(consume_xudp_packets(assembler, next, order, completed) ==
           capture::detail::XudpConsumeResult::IGNORED, "Rejected active frame cannot revive by replay");
    const auto third = make_xudp_packets(make_xudp_descriptor(3, payload.size(), 2, 3), payload);
    expect(consume_xudp_packets(assembler, third, order, completed) ==
           capture::detail::XudpConsumeResult::FRAME && completed.source_received_frames == 2 &&
           completed.transport_dropped_frames == 1,
           "Only accepted frames increment received count; rejected active frame remains a gap");
}

void test_xudp_challenger_requires_decodable_frame(int invalid_kind) {
    WinsockSession winsock;
    const auto port = reserve_loopback_port();
    expect(winsock.ready() && port != 0, "XUDP stream validation needs loopback");
    if (!winsock.ready() || port == 0) return;
    CaptureConfig config;
    config.backend = CaptureBackend::XUDP_JPEG;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(port);
    config.udp_read_timeout_ms = 20;
    config.udp_disconnect_timeout_ms = 500;
    config.acquire_timeout_ms = 20;
    config.center_roi = false;
    config.roi_x = 16; config.roi_y = 16;
    config.roi_width = 256; config.roi_height = 256;
    auto capture = create_capture(config);
    const bool opened = capture && capture->open();
    expect(opened, "XUDP stream validation opens actual receiver");
    if (!opened) return;
    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    expect(sender != INVALID_SOCKET, "XUDP stream validation opens local sender");
    if (sender == INVALID_SOCKET) { capture->close(); return; }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    destination.sin_port = htons(port);
    const std::array<std::size_t, 3> order{{2, 0, 1}};
    std::vector<std::uint8_t> jpeg, small_jpeg;
    expect(cv::imencode(".jpg", cv::Mat(320, 320, CV_8UC3, cv::Scalar(40, 80, 120)), jpeg) &&
           cv::imencode(".jpg", cv::Mat(64, 64, CV_8UC3, cv::Scalar(80, 120, 40)), small_jpeg),
           "XUDP stream validation uses actual JPEG encoding");
    auto send_frame = [&](std::uint64_t stream_delta, std::uint64_t id,
                          const std::vector<std::uint8_t>& payload, int width, int height) {
        auto descriptor = make_xudp_descriptor(id, payload.size(), width, height);
        descriptor.stream_id += stream_delta;
        const auto packets = make_xudp_packets(descriptor, payload);
        return send_xudp_datagrams(sender, destination, packets, order);
    };
    CapturedFrame frame;
    expect(send_frame(0, 1, jpeg, 320, 320) && wait_for_capture_frame(*capture, 0, frame),
           "XUDP A first frame publishes before challenger");
    const auto first = frame.timing.sequence;
    frame.bgr.release(); frame.bgr_storage.reset();
    if (invalid_kind >= 0) {
        const std::vector<std::uint8_t> invalid_jpeg(128, 0x53);
        const auto& payload = invalid_kind == 0 ? invalid_jpeg : invalid_kind == 2 ? small_jpeg : jpeg;
        const int width = invalid_kind == 1 ? 321 : invalid_kind == 2 ? 64 : 320;
        const int height = invalid_kind == 2 ? 64 : 320;
        expect(send_frame(1, 1, payload, width, height), "XUDP sends fully hashed invalid B");
        const bool resumed = send_frame(0, 2, jpeg, 320, 320) &&
            wait_for_capture_frame(*capture, first, frame) && frame.timing.source_sequence == 2 &&
            frame.timing.transport_invalid_packets >= 1;
        expect(resumed, "D19 invalid B must preserve A: kind=" + std::to_string(invalid_kind));
        if (!resumed) { closesocket(sender); capture->close(); return; }
        std::cout << "D19 recovered A after invalid B kind=" << invalid_kind << '\n';
    }
    auto previous = frame.timing.sequence;
    frame.bgr.release(); frame.bgr_storage.reset();
    expect(send_frame(1, 2, jpeg, 320, 320) && wait_for_capture_frame(*capture, previous, frame) &&
           frame.timing.source_sequence == 2, "XUDP valid B must still replace A");
    previous = frame.timing.sequence;
    frame.bgr.release(); frame.bgr_storage.reset();
    expect(send_frame(0, 3, jpeg, 320, 320), "XUDP retired A is sent for rejection control");
    bool old_published = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
    while (std::chrono::steady_clock::now() < deadline)
        old_published = (capture->grab(frame) == CaptureStatus::FRAME) || old_published;
    expect(!old_published, "XUDP accepted B permanently rejects delayed A");
    expect(send_frame(1, 3, jpeg, 320, 320) && wait_for_capture_frame(*capture, previous, frame) &&
           frame.timing.source_sequence == 3, "XUDP valid B continues after delayed A");
    closesocket(sender);
    capture->close();
}

class DecodeAllocationObserver final : public cv::MatAllocator {
public:
    DecodeAllocationObserver(int width, int height)
        : previous_(cv::Mat::getDefaultAllocator()), width_(width), height_(height) {
        cv::Mat::setDefaultAllocator(this);
    }
    ~DecodeAllocationObserver() override { cv::Mat::setDefaultAllocator(previous_); }
    cv::UMatData* allocate(int dims, const int* sizes, int type, void* data,
            size_t* step, cv::AccessFlag access, cv::UMatUsageFlags usage) const override {
        if (dims == 2 && sizes[0] == height_ && sizes[1] == width_ && type == CV_8UC3)
            observed.fetch_add(1);
        return previous_->allocate(dims, sizes, type, data, step, access, usage);
    }
    bool allocate(cv::UMatData* data, cv::AccessFlag access,
                  cv::UMatUsageFlags usage) const override {
        return previous_->allocate(data, access, usage);
    }
    void deallocate(cv::UMatData* data) const override { previous_->deallocate(data); }
    mutable std::atomic<int> observed{0};
private:
    cv::MatAllocator* previous_;
    int width_, height_;
};

void test_network_jpeg_header_contract() {
    const std::vector<std::uint8_t> header{
        0xff,0xd8, 0xff,0xe1,0,6,0xff,0xc0,0,0,
        0xff,0xc0,0,11,8,0,96,0,128,1,1,0x11,0, 0xff,0xd9};
    int width = 0, height = 0;
    expect(capture::detail::read_network_jpeg_dimensions(header, width, height) &&
               width == 128 && height == 96,
           "必须跳过APP段内假SOF标记并读取真实帧头");
    for (std::size_t length = 0; length < 23; ++length) {
        width = height = 42;
        expect(!capture::detail::read_network_jpeg_dimensions(
                   std::span(header).first(length), width, height) && width == 0 && height == 0,
               "每个截断帧头都应拒绝且清空输出尺寸");
    }
    for (const auto change : std::array<std::pair<std::size_t, std::uint8_t>, 9>{{
             {0,0}, {11,0xda}, {11,0xd0}, {11,0xc4}, {13,1}, {13,40}, {16,0}, {18,0}, {19,0}}}) {
        auto invalid = header;
        invalid[change.first] = change.second;
        expect(!capture::detail::read_network_jpeg_dimensions(invalid, width, height),
               "错误标记、段长、零尺寸或分量计数必须拒绝");
    }
    auto boundary = header;
    boundary[17] = 0x40; boundary[18] = 0;
    expect(capture::detail::read_network_jpeg_dimensions(boundary, width, height) && width == 16384,
           "既有16384网络维度上界保持可表示，不申请像素");
    boundary[18] = 1;
    expect(!capture::detail::read_network_jpeg_dimensions(boundary, width, height),
           "超过网络维度上界必须在解码前拒绝");
    auto filled = header;
    filled.insert(filled.begin() + 10, {0xff,0xff,0x01});
    expect(capture::detail::read_network_jpeg_dimensions(filled, width, height),
           "合法填充字节及TEM独立标记不应破坏帧头读取");
}

void test_jpeg_rejected_before_decode_allocation(CaptureBackend backend, bool over_dimension) {
    WinsockSession winsock;
    const auto port = reserve_loopback_port();
    expect(winsock.ready() && port != 0, "JPEG前置检查需要任务回环端口");
    if (!winsock.ready() || port == 0) return;
    const int width = over_dimension ? 16385 : 128;
    const int height = over_dimension ? 1 : 96;
    std::vector<unsigned char> invalid, valid, rotated;
    expect(cv::imencode(".jpg", cv::Mat(height, width, CV_8UC3, cv::Scalar::all(96)), invalid) &&
               cv::imencode(".jpg", cv::Mat(32, 32, CV_8UC3, cv::Scalar::all(192)), valid),
           "夹具使用小内存真实JPEG，最大约48KiB像素");
    if (invalid.empty() || valid.empty()) return;
    expect(cv::imencode(".jpg", cv::Mat(32, 64, CV_8UC3, cv::Scalar::all(160)), rotated,
                         {cv::IMWRITE_JPEG_PROGRESSIVE, 1}), "恢复控制生成真实渐进JPEG");
    // 最小EXIF小端TIFF IFD：Orientation(0x0112), SHORT, count=1, value=6。
    const std::vector<unsigned char> orientation{
        0xff,0xe1,0,34,'E','x','i','f',0,0,'I','I',42,0,8,0,0,0,
        1,0,0x12,1,3,0,1,0,0,0,6,0,0,0,0,0,0,0};
    if (rotated.size() < 2) return;
    rotated.insert(rotated.begin() + 2, orientation.begin(), orientation.end());
    const auto rotation_control = cv::imdecode(rotated, cv::IMREAD_COLOR);
    expect(rotation_control.cols == 32 && rotation_control.rows == 64,
           "夹具必须由实际OpenCV应用EXIF方向，不能假设宽高已转置");
    CaptureConfig config;
    config.backend = backend;
    config.udp_url = "udp://127.0.0.1:" + std::to_string(port);
    config.udp_read_timeout_ms = 20;
    config.udp_disconnect_timeout_ms = 500;
    config.acquire_timeout_ms = 10;
    config.roi_width = config.roi_height = 32;
    if (backend == CaptureBackend::UDP_MJPEG && !over_dimension) {
        config.udp_frame_layout = UdpFrameLayout::CENTER_CROP_1_TO_1;
        config.udp_source_width = config.udp_source_height = 64;
    }
    // 全局观察器仅在无其他OpenCV任务的测试进程使用，先安装再起线程，join后恢复。
    DecodeAllocationObserver observer(width, height);
    auto capture = create_capture(config);
    expect(capture && capture->open(), "JPEG前置检查打开生产网络接收器");
    if (!capture || capture->status() != CaptureStatus::READY) return;
    const SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    expect(sender != INVALID_SOCKET, "JPEG前置检查创建本机发送端");
    if (sender == INVALID_SOCKET) { capture->close(); return; }
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    destination.sin_port = htons(port);
    const auto send = [&](const std::vector<unsigned char>& jpeg, std::uint64_t id,
                          int encoded_width = 32, int encoded_height = 32) {
        if (backend == CaptureBackend::UDP_MJPEG)
            return send_fragmented_jpeg(sender, destination, jpeg);
        auto descriptor = make_xudp_descriptor(id, jpeg.size(), encoded_width, encoded_height);
        descriptor.source_width = descriptor.source_height = 64;
        descriptor.source_roi_x = descriptor.source_roi_y = 16;
        descriptor.source_roi_width = descriptor.source_roi_height = 32;
        const auto packets = make_xudp_packets(descriptor, jpeg);
        const std::array<std::size_t, 3> order{{0, 1, 2}};
        return send_xudp_datagrams(sender, destination, packets, order);
    };
    expect(send(invalid, 1), "不符合网络几何的JPEG应实际到达接收器");
    CapturedFrame frame;
    bool published = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto status = capture->grab(frame);
        published = published || status == CaptureStatus::FRAME;
        if (status != CaptureStatus::NO_FRAME && status != CaptureStatus::FRAME) break;
    }
    expect(!published, "不符合帧合同的JPEG不得发布");
    if (backend == CaptureBackend::UDP_MJPEG && !over_dimension) {
        expect(capture->status() == CaptureStatus::INVALID_CONFIG,
               "原UDP几何不匹配的错误类型保持");
        capture->close();
        expect(capture->open(), "UDP几何失败后可显式重新打开");
    }
    expect(send(valid, 2) && wait_for_capture_frame(*capture, 0, frame) &&
               frame.bgr.cols == 32 && frame.bgr.rows == 32,
           "拒绝坏帧后合法JPEG仍经真实解码器恢复");
    if (backend == CaptureBackend::XUDP_JPEG)
        expect(frame.timing.transport_invalid_packets >= 1, "XUDP必须记录坏帧拒绝");
    const auto previous = frame.timing.sequence;
    expect(send(rotated, 3, 32, 64) && wait_for_capture_frame(*capture, previous, frame) &&
               frame.encoded_width == 32 && frame.encoded_height == 64,
           "渐进JPEG与EXIF宽高转置须保持实际网络接收兼容性");
    closesocket(sender);
    capture->close();
    const auto count = observer.observed.load();
    std::cout << "JPEG分配前拒绝 backend=" << static_cast<int>(backend)
              << " size=" << width << 'x' << height << " allocations=" << count << '\n';
    expect(count == 0, "必须在OpenCV分配不合约尺寸前拒绝，而非解码后才验证");
}

} // namespace

int main(int argc, char** argv) {
    LogConfig log_config;
    log_config.enable_console = false;
    log_config.enable_file = false;
    log_config.enable_ringbuf = false;
    Log::init(log_config);
    if (argc == 2 && std::string(argv[1]) == "--jpeg-preflight-only") {
        test_network_jpeg_header_contract();
        for (const auto backend : {CaptureBackend::UDP_MJPEG, CaptureBackend::XUDP_JPEG})
            for (const bool over_dimension : {false, true})
                test_jpeg_rejected_before_decode_allocation(backend, over_dimension);
        Log::shutdown();
        return failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::string(argv[1]) == "--xudp-only") {
        test_udp_latest_frame_pool();
        test_udp_pool_is_bounded();
        test_xudp_packetizer_boundaries();
        test_xudp_serialization_and_reassembly();
        test_xudp_rejects_invalid_fragments();
        test_xudp_sequence_and_geometry();
        test_xudp_incomplete_challenger_preserves_active_stream();
        test_xudp_challenger_shares_three_slot_payload_budget();
        test_xudp_acceptance_lifetime();
        test_xudp_jpeg_loopback();
        test_xudp_clock_sync_loopback();
        for (int kind = -1; kind < 3; ++kind)
            test_xudp_challenger_requires_decodable_frame(kind);
        Log::shutdown();
        return failures == 0 ? 0 : 1;
    }
    // 定向回归仅使用回环UDP，不调用NDI发现或任何真实输入设备。
    const bool timeout_only = argc == 2 && std::string(argv[1]) == "--network-timeout-only";
    for (const auto backend : {CaptureBackend::UDP_MJPEG, CaptureBackend::XUDP_JPEG}) {
        test_empty_datagrams_cannot_extend_valid_frame_deadline(backend, false);
        test_empty_datagrams_cannot_extend_valid_frame_deadline(backend, true);
    }
    if (timeout_only) {
        Log::shutdown();
        return failures == 0 ? 0 : 1;
    }
    test_mouse_disabled_by_default();
    test_ndi_silence_watchdog_tracks_first_frame_and_reopen();
    test_ndi_session_state_owns_discovery_and_connection_reasons();
    test_ndi_receive_loop_watchdog_covers_receiver_errors();
    test_invalid_keyboard_config();
    test_debug_test_hotkey();
    test_disabled_debug_binding_reused_by_enabled_keyboard_events();
    test_keyboard_event_state_machine();
    test_keyboard_listener_uses_selected_device();
    test_invalid_capture_config();
    test_udp_latest_frame_pool();
    test_udp_pool_is_bounded();
    test_udp_frame_geometry();
    test_xen_metadata_geometry();
    test_invalid_udp_capture_config();
    test_xudp_packetizer_boundaries();
    test_xudp_serialization_and_reassembly();
    test_xudp_rejects_invalid_fragments();
    test_xudp_sequence_and_geometry();
    test_xudp_incomplete_challenger_preserves_active_stream();
    test_xudp_challenger_shares_three_slot_payload_budget();
#if XEN_HAS_NDI
    test_ndi_loopback();
#else
    test_ndi_unsupported_without_sdk();
#endif
    test_udp_mjpeg_loopback();
    test_xudp_jpeg_loopback();
    test_xudp_clock_sync_loopback();
    Log::shutdown();

    if (failures != 0) {
        std::cerr << "输入输出测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "输入输出测试全部通过。\n";
    return 0;
}
