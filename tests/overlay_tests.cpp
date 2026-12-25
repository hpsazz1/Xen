#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>
#include <dxgi.h>

#ifdef ERROR
#undef ERROR
#endif

#include "config/hotkey_config_internal.h"
#include "model_workspace/loaded_model_schema.h"
#include "overlay/overlay_internal.h"
#include "recoil/recoil.h"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

bool nearly_equal(float lhs, float rhs) {
    return std::abs(lhs - rhs) < 0.0001f;
}

struct PresentCapture {
    std::array<HRESULT, 4> results{};
    std::array<UINT, 4> sync_intervals{};
    std::array<UINT, 4> flags{};
    std::size_t result_count = 0;
    std::size_t call_count = 0;
};

HRESULT present_from_capture(
        void* context, UINT sync_interval, UINT flags) noexcept {
    auto& capture = *static_cast<PresentCapture*>(context);
    const std::size_t index = capture.call_count++;
    capture.sync_intervals[index] = sync_interval;
    capture.flags[index] = flags;
    return index < capture.result_count ? capture.results[index] : E_FAIL;
}

overlay::detail::PresentAdapter adapter_for(
        PresentCapture& capture) noexcept {
    return {&capture, present_from_capture};
}

struct RenderTargetCapture {
    HRESULT resize_result = S_OK;
    bool create_result = true;
    std::size_t destroy_count = 0;
    std::size_t resize_count = 0;
    std::size_t create_count = 0;
    std::size_t draw_count = 0;
};

overlay::detail::RenderTargetAdapter adapter_for(RenderTargetCapture& capture) {
    return {&capture,
        [](void* value) noexcept { ++static_cast<RenderTargetCapture*>(value)->destroy_count; },
        [](void* value, unsigned int, unsigned int) noexcept {
            auto& state = *static_cast<RenderTargetCapture*>(value);
            ++state.resize_count;
            return state.resize_result;
        },
        [](void* value) noexcept {
            auto& state = *static_cast<RenderTargetCapture*>(value);
            ++state.create_count;
            return state.create_result;
        },
        [](void* value) noexcept { ++static_cast<RenderTargetCapture*>(value)->draw_count; }};
}

void test_render_target_resize_failure_blocks_draw_and_present() {
    for (const bool resize_fails : {true, false}) {
        PresentCapture present;
        present.results[0] = S_OK;
        present.result_count = 1;
        RenderTargetCapture target;
        target.resize_result = resize_fails ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
        target.create_result = resize_fails;
        overlay::detail::PresentBoundary boundary(adapter_for(present));
        expect(!boundary.resize_render_target(adapter_for(target), 640, 480) &&
                   boundary.failed() && !boundary.last_error().empty(),
               "Resize or RTV creation failure is owned by render boundary");
        expect(!boundary.render(adapter_for(target), false, 1, 0) &&
                   target.draw_count == 0 && present.call_count == 0 &&
                   target.destroy_count == 1 && target.resize_count == 1 &&
                   target.create_count == (resize_fails ? 0U : 1U),
               "Failed resize never calls null RTV draw or Present");
        expect(!boundary.resize_render_target(adapter_for(target), 640, 480) &&
                   target.resize_count == 1,
               "Resize failure remains latched until Overlay recreation");
    }
    PresentCapture present;
    present.results[0] = S_OK;
    present.result_count = 1;
    RenderTargetCapture target;
    overlay::detail::PresentBoundary boundary(adapter_for(present));
    expect(boundary.resize_render_target(adapter_for(target), 640, 480) &&
               boundary.render(adapter_for(target), true, 1, 0) &&
               target.draw_count == 1 && present.call_count == 1,
           "Successful target recreation preserves draw and Present");
}
void test_trigger_session_status_is_stable_without_masking_safety() {
    TriggerController controller;
    TriggerConfig config;
    config.enabled = true;
    config.hold_virtual_key = 5;
    expect(controller.configure(config), "扳机显示回归配置应有效");
    TriggerPermit permit;
    permit.enabled = permit.healthy = permit.focused = permit.armed = true;
    const auto at = [](int milliseconds) {
        return TriggerTime(std::chrono::milliseconds(1000 + milliseconds));
    };
    controller.tick(permit, at(0));
    TriggerObservation observation;
    observation.valid = observation.timing_valid = true;
    observation.epoch = 1;
    observation.roi_width = observation.roi_height = 300;
    observation.center_x = observation.center_y = 150;
    for (int i = 1; i <= 10; ++i) {
        observation.sequence = i;
        observation.observed_at = at(i * 2);
        const auto observed = controller.observe(observation, permit, at(i * 2));
        const auto ticked = controller.tick(permit, at(i * 2 + 1));
        expect(observed.snapshot.reason == TriggerReason::NO_CANDIDATE &&
            ticked.snapshot.reason == TriggerReason::RELEASED &&
            observed.button_action == TriggerButtonAction::NONE &&
            ticked.button_action == TriggerButtonAction::NONE,
            "真实新帧和轮询保持原有无候选/释放状态且不产生输出");
        expect(std::string_view(overlay::detail::trigger_session_status(
            observed.snapshot, "准星未进入有效内域")) ==
            overlay::detail::trigger_session_status(ticked.snapshot, "已发起释放或等待按下"),
            "未按许可键时新帧与轮询不得令扳机会话文字跳变");
    }
    TriggerSnapshot snapshot;
    snapshot.reason = TriggerReason::NO_CANDIDATE;
    const char* normal = overlay::detail::trigger_session_status(snapshot, "无候选");
    for (const auto reason : {TriggerReason::NONE, TriggerReason::TARGET_CHANGED,
            TriggerReason::DELAY, TriggerReason::COOLDOWN, TriggerReason::WAIT_NEW_FRAME,
            TriggerReason::COMMAND_PENDING, TriggerReason::DISABLED, TriggerReason::INVALID_CONFIG,
            TriggerReason::WAIT_RELEASE, TriggerReason::PERMISSION,
            TriggerReason::INVALID_OBSERVATION, TriggerReason::TIMING_UNAVAILABLE,
            TriggerReason::STALE, TriggerReason::STOP_UNVERIFIED, TriggerReason::STOP_EXPIRED,
            TriggerReason::UNKNOWN_RECEIPT, TriggerReason::CANCELED,
            TriggerReason::COUNTER_EXHAUSTED, TriggerReason::CONTEXT_CHANGED,
            TriggerReason::CONTEXT_UNAVAILABLE, TriggerReason::FIRE_DISABLED}) {
        snapshot.reason = reason;
        expect(std::string_view(overlay::detail::trigger_session_status(snapshot, "即时详细原因")) == "即时详细原因",
            "其他执行、安全、配置、上下文和图像状态必须即时保留详细原因");
    }
    snapshot.reason = TriggerReason::RELEASED;
    snapshot.button_may_be_down = true;
    expect(std::string_view(overlay::detail::trigger_session_status(snapshot, "等待释放回执")) == "等待释放回执",
        "按钮仍可能按下时保留即时清理状态，不能显示普通待命");
    snapshot.button_may_be_down = false;
    snapshot.reason = TriggerReason::NO_CANDIDATE;
    snapshot.faulted = true;
    expect(std::string_view(overlay::detail::trigger_session_status(snapshot, "故障详情")) != normal,
        "故障快照不得被正常状态摘要覆盖");
}

void test_present_success_statuses_preserve_submission() {
    PresentCapture capture;
    capture.results[0] = S_OK;
    capture.results[1] = DXGI_STATUS_OCCLUDED;
    capture.result_count = 2;
    overlay::detail::PresentBoundary boundary(adapter_for(capture));

    expect(boundary.present(1, 0) && boundary.present(0, 0) &&
               !boundary.failed() && boundary.last_error().empty() &&
               capture.call_count == 2 &&
               capture.sync_intervals[0] == 1 &&
               capture.sync_intervals[1] == 0 &&
               capture.flags[0] == 0 && capture.flags[1] == 0,
           "Present 必须用 FAILED 语义接受 S_OK/DXGI_STATUS_OCCLUDED，"
           "并原样传递 vsync 与 flags");
}

void test_present_device_removed_failure_is_owned_and_latched() {
    PresentCapture capture;
    capture.results[0] = DXGI_ERROR_DEVICE_REMOVED;
    capture.results[1] = S_OK;
    capture.result_count = 2;
    overlay::detail::PresentBoundary boundary(adapter_for(capture));

    const bool first = boundary.present(1, 0);
    const std::string owned_error = boundary.last_error();
    const bool repeated = boundary.present(1, 0);
    expect(!first && !repeated && boundary.failed() &&
               capture.call_count == 1 &&
               owned_error ==
                   "IDXGISwapChain::Present 失败，HRESULT=0x887A0005 "
                   "(DXGI_ERROR_DEVICE_REMOVED)。" &&
               boundary.last_error() == owned_error,
           "DEVICE_REMOVED 必须形成含原始 HRESULT 的 owned error，"
           "并锁存失败以禁止下一轮 Present");
}

void test_present_device_reset_and_generic_failures_are_rejected() {
    PresentCapture reset_capture;
    reset_capture.results[0] = DXGI_ERROR_DEVICE_RESET;
    reset_capture.result_count = 1;
    overlay::detail::PresentBoundary reset_boundary(
        adapter_for(reset_capture));
    expect(!reset_boundary.present(0, 0) &&
               reset_boundary.last_error() ==
                   "IDXGISwapChain::Present 失败，HRESULT=0x887A0007 "
                   "(DXGI_ERROR_DEVICE_RESET)。",
           "DEVICE_RESET 必须保留具体 HRESULT 与符号名");

    PresentCapture generic_capture;
    generic_capture.results[0] = E_FAIL;
    generic_capture.result_count = 1;
    overlay::detail::PresentBoundary generic_boundary(
        adapter_for(generic_capture));
    expect(!generic_boundary.present(0, 0) &&
               generic_boundary.last_error() ==
                   "IDXGISwapChain::Present 失败，HRESULT=0x80004005。",
           "Present seam 必须拒绝所有 FAILED HRESULT，而非只枚举设备错误");
}

void test_programmatic_shutdown_preserves_terminal_error_visibility() {
    expect(
        !overlay::detail::should_post_quit_on_main_window_destroy(true) &&
            overlay::detail::should_post_quit_on_main_window_destroy(false),
        "程序化 shutdown 销毁主窗口时不得投递 WM_QUIT 终止后续错误框，"
        "非程序化销毁仍必须通知 App 退出");
}

void test_extended_key_name_lparam() {
    constexpr std::uint32_t kEndAndNum1ScanCode = 0x4fU;
    const auto end_data = overlay::detail::make_key_name_lparam(
        kEndAndNum1ScanCode, true);
    const auto num1_data = overlay::detail::make_key_name_lparam(
        kEndAndNum1ScanCode, false);
    expect(end_data == 0x014f0000U && num1_data == 0x004f0000U,
           "End 必须通过 bit 24 与相同扫描码的小键盘 Num 1 区分");
}

void test_metric_history_order_and_overwrite() {
    overlay::detail::MetricHistory<3> history;
    expect(history.empty() && history.size() == 0,
           "新历史环必须为空");

    history.push(1.0f);
    history.push(2.0f);
    history.push(3.0f);
    expect(history.size() == 3 &&
               nearly_equal(history.at(0), 1.0f) &&
               nearly_equal(history.at(2), 3.0f),
           "未满容量时必须按时间顺序读取样本");

    history.push(4.0f);
    expect(history.size() == 3 &&
               nearly_equal(history.at(0), 2.0f) &&
               nearly_equal(history.at(1), 3.0f) &&
               nearly_equal(history.at(2), 4.0f),
           "满载后必须覆盖最旧样本并保持时间顺序");
    expect(nearly_equal(history.latest(), 4.0f) &&
               nearly_equal(history.maximum(0.5f), 4.0f),
           "最新值和动态上界必须反映保留样本");
}

void test_metric_history_clear_and_floor() {
    overlay::detail::MetricHistory<2> history;
    history.push(0.25f);
    expect(nearly_equal(history.maximum(1.0f), 1.0f),
           "动态上界不得低于调用方提供的显示下限");
    history.clear();
    expect(history.empty() && history.size() == 0 &&
               nearly_equal(history.latest(), 0.0f) &&
               nearly_equal(history.at(0), 0.0f),
           "清空后不得暴露上一轮运行的历史值");
}

void test_preview_geometry_mapping() {
    const auto fitted = overlay::detail::fit_preview_size(
        512, 256, 400.0f, 300.0f);
    expect(nearly_equal(fitted.width, 400.0f) &&
               nearly_equal(fitted.height, 200.0f),
           "预览显示区域必须等比缩小且不得超过可用空间");
    const auto original = overlay::detail::fit_preview_size(
        320, 320, 500.0f, 500.0f);
    expect(nearly_equal(original.width, 320.0f) &&
               nearly_equal(original.height, 320.0f),
           "预览纹理不得为填满面板而放大低分辨率图像");

    const auto point = overlay::detail::map_preview_point(
        100.0f, 50.0f, 0.5f, 0.25f);
    expect(nearly_equal(point.x, 50.0f) &&
               nearly_equal(point.y, 12.5f),
           "ROI 点必须按横纵独立比例映射到显示区域");
    const auto rectangle = overlay::detail::map_preview_rect(
        120.0f, -20.0f, -10.0f, 200.0f,
        0.5f, 0.5f, 50.0f, 60.0f);
    expect(nearly_equal(rectangle.x1, 0.0f) &&
               nearly_equal(rectangle.y1, 0.0f) &&
               nearly_equal(rectangle.x2, 50.0f) &&
               nearly_equal(rectangle.y2, 60.0f),
           "预览框必须规范化反向坐标并裁剪到图像边界");
}

void test_detached_preview_geometry() {
    const auto enlarged = overlay::detail::fit_detached_preview_size(
        320, 320, 640.0f, 480.0f);
    expect(nearly_equal(enlarged.width, 480.0f) &&
               nearly_equal(enlarged.height, 480.0f),
           "独立预览应保持宽高比并允许放大到客户区");

    const auto fitted = overlay::detail::fit_detached_preview_size(
        1280, 720, 640.0f, 480.0f);
    expect(nearly_equal(fitted.width, 640.0f) &&
               nearly_equal(fitted.height, 360.0f),
           "独立预览缩小时必须保持宽高比");

    const auto invalid = overlay::detail::fit_detached_preview_size(
        0, 320, 640.0f, 480.0f);
    expect(nearly_equal(invalid.width, 0.0f) &&
               nearly_equal(invalid.height, 0.0f),
           "独立预览必须拒绝非法图像尺寸");
}

void test_preview_subscription_state() {
    using overlay::detail::preview_subscription_required;
    expect(!preview_subscription_required(false, false, false),
           "没有可见预览面时不得订阅 Runtime 画面");
    expect(!preview_subscription_required(false, true, false),
           "仅请求内嵌预览时，离开检测页必须取消订阅");
    expect(preview_subscription_required(true, true, false),
           "检测页内嵌预览开启时必须订阅 Runtime 画面");
    expect(preview_subscription_required(false, false, true) &&
               preview_subscription_required(false, true, true),
           "独立窗口开启后切换标签页必须保持 Runtime 预览订阅");
}

void test_detached_preview_refresh_state() {
    using overlay::detail::detached_preview_content_changed;
    expect(!detached_preview_content_changed(false, 0, false, 0),
           "持续等待画面时不得按主 UI 帧率重复重绘");
    expect(detached_preview_content_changed(false, 0, true, 1),
           "首个预览帧到达时必须刷新独立窗口");
    expect(!detached_preview_content_changed(true, 7, true, 7),
           "同一预览序号不得重复重绘");
    expect(detached_preview_content_changed(true, 7, true, 8),
           "新预览序号到达时必须刷新独立窗口");
    expect(detached_preview_content_changed(true, 8, false, 0),
           "Runtime 停止后必须清除独立窗口中的旧画面");
}

void test_detection_role_mapping() {
    using overlay::detail::DetectionRole;
    const std::array<int, 2> persons{0, 2};
    const std::array<int, 2> heads{1, 2};
    expect(overlay::detail::classify_detection_role(0, persons, heads) ==
               DetectionRole::PERSON,
           "配置中的身体类别必须映射为 PERSON");
    expect(overlay::detail::classify_detection_role(1, persons, heads) ==
               DetectionRole::HEAD &&
               overlay::detail::classify_detection_role(2, persons, heads) ==
                   DetectionRole::HEAD,
           "头部类别必须映射为 HEAD，且与身体列表重叠时头部优先");
    expect(overlay::detail::classify_detection_role(3, persons, heads) ==
               DetectionRole::OTHER,
           "未配置类别必须映射为 OTHER");
    const std::span<const int> empty_persons;
    expect(overlay::detail::classify_detection_role(
               3, empty_persons, heads) == DetectionRole::PERSON,
           "身体类别列表为空时，非头部类别必须按身体处理");
}

void test_hotkey_capture_state_machine() {
    using overlay::detail::HotkeyCaptureResultType;
    overlay::detail::HotkeyCaptureState state;
    std::array<bool, 256> keys{};
    keys[0x01] = true;
    overlay::detail::begin_hotkey_capture(state, keys);
    auto result = overlay::detail::update_hotkey_capture(state, keys);
    expect(result.type == HotkeyCaptureResultType::NONE && state.active,
           "进入捕获时不得把点击按钮的鼠标左键误记为绑定");

    keys[0x01] = false;
    overlay::detail::update_hotkey_capture(state, keys);
    keys[0x05] = true;
    result = overlay::detail::update_hotkey_capture(state, keys);
    expect(result.type == HotkeyCaptureResultType::ASSIGNED &&
               result.virtual_key == 0x05 && !state.active,
           "鼠标侧键上升沿必须可作为快捷键绑定");

    keys = {};
    overlay::detail::begin_hotkey_capture(state, keys);
    keys[0x1B] = true;
    result = overlay::detail::update_hotkey_capture(state, keys);
    expect(result.type == HotkeyCaptureResultType::CLEARED && !state.active,
           "捕获期间按 Esc 必须清空绑定并退出捕获");
}

void test_auxiliary_capture_requires_fresh_edge_and_cancel_wins() {
    using namespace overlay::detail;
    HotkeyCaptureState state;
    std::array<bool, 256> keys{};
    // 用户按住共享Aim/Trigger键进入绑定页，不能把现有按住状态再次选为新绑定。
    keys[0x05] = true;
    begin_hotkey_capture(state, keys);
    expect(update_hotkey_capture(state, keys).type == HotkeyCaptureResultType::NONE,
        "辅助绑定捕获不得把进入时已按住的许可键当新边沿");
    keys[0x05] = false;
    update_hotkey_capture(state, keys);
    keys[0x05] = true;
    const auto fresh = update_hotkey_capture(state, keys);
    expect(fresh.type == HotkeyCaptureResultType::ASSIGNED && fresh.virtual_key == 0x05,
        "完整释放后的新共享键边沿可绑定");
    expect(update_hotkey_capture(state, keys).type == HotkeyCaptureResultType::NONE,
        "一次绑定只能消费一次，不得持续重放");
    keys.fill(false);
    begin_hotkey_capture(state, keys);
    keys[0x1B] = keys[0x01] = true;
    expect(update_hotkey_capture(state, keys).type == HotkeyCaptureResultType::CLEARED && !state.active,
        "Esc与鼠标点击同时到达时取消优先，不能误绑定开火键");
    begin_hotkey_capture(state, keys);
    state = {}; // 页面切换或运行状态变化使用的同一取消操作。
    keys[0x06] = true;
    expect(update_hotkey_capture(state, keys).type == HotkeyCaptureResultType::NONE,
        "离开可编辑页面后不得消费延迟到达的按键");
}

void test_aim_and_auto_stop_hotkeys_share_without_bypassing_safety() {
    using Target = config::detail::HotkeyTarget;
    AppConfig config;
    config.keyboard.aim_hold_virtual_keys = {VK_XBUTTON1, VK_XBUTTON2, 'K'};
    config.auto_stop.enabled = true;
    config.auto_stop.activation_virtual_key = VK_XBUTTON1;
    config.auto_stop.release_virtual_keys = {'R'};
    config.trigger.enabled = true;
    config.trigger.hold_virtual_key = VK_XBUTTON2;
    config.keyboard.debug_test_enabled = true;
    const auto conflicts = [&](Target target, int key) {
        return config::detail::hotkey_binding_conflicts(config, target, key);
    };
    expect(!conflicts(Target::AIM_HOLD, VK_XBUTTON1) &&
        !conflicts(Target::AUTO_STOP, VK_XBUTTON1) && !conflicts(Target::AUTO_STOP, 'K'),
        "瞄准追加已有急停键、急停选择已有瞄准键必须双向允许，包含鼠标侧键与键盘键");
    expect(!conflicts(Target::AIM_HOLD, VK_XBUTTON2) && !conflicts(Target::AIM_HOLD, 'R') &&
        !conflicts(Target::AUTO_STOP, VK_XBUTTON2), "瞄准和急停与扳机共键的原有许可必须保留");
    for (const auto target : {Target::AIM_HOLD, Target::AUTO_STOP}) {
        expect(conflicts(target, VK_F8) && conflicts(target, VK_END),
            "功能许可键不能占用管线启停或安全急停键");
    }
    for (const auto target : {Target::RUNTIME_TOGGLE, Target::EMERGENCY}) {
        expect(conflicts(target, VK_XBUTTON1) && conflicts(target, VK_XBUTTON2) && conflicts(target, 'K'),
            "安全急停与管线启停反向采集也不能占用瞄准、急停或扳机共键");
    }
    for (const auto target : {Target::RUNTIME_TOGGLE,Target::EMERGENCY,Target::AIM_HOLD,Target::AUTO_STOP,Target::DEBUG_TEST})
        expect(conflicts(target, VK_F9),
            "控制和测试绑定不能占用异常标记键");
    for (const int key : std::array<int,7>{VK_LBUTTON,'W','A','S','D',VK_F8,VK_END})
        expect(conflicts(Target::ANOMALY_MARK, key),
            "异常标记绑定不得与控制动作冲突");
    config.keyboard.debug_test_virtual_keys = {VK_F10};
    for (const auto target : {Target::RUNTIME_TOGGLE,Target::EMERGENCY,Target::AIM_HOLD,Target::AUTO_STOP})
        expect(conflicts(target, VK_F10),
            "反向采集其他功能不得占用已有调试测试键");
    for (const int key : std::array<int,9>{VK_LBUTTON,'W','A','S','D',VK_F8,VK_END,VK_XBUTTON1,'R'})
        expect(conflicts(Target::DEBUG_TEST, key),
            "调试测试键拒绝左键、WASD及全局、生产许可和急停释放冲突");
    expect(!conflicts(Target::DEBUG_TEST, 'J'),
        "未冲突的调试键可以绑定");
    expect(conflicts(Target::RUNTIME_TOGGLE, VK_END) && conflicts(Target::EMERGENCY, VK_F8),
        "管线启停与安全急停之间继续互斥");
}

void test_disabled_hotkey_drafts_and_reverse_capture_share_one_policy() {
    using Target = config::detail::HotkeyTarget;
    for (const auto target : {Target::AUTO_STOP, Target::AUTO_STOP_RELEASE,
             Target::TRIGGER, Target::DEBUG_TEST, Target::MOVEMENT_SPIN, Target::MOVEMENT_LARGE}) {
        AppConfig config;
        config.keyboard.anomaly_mark_virtual_keys = {'J'};
        config.auto_stop.activation_virtual_key = target == Target::AUTO_STOP ? 'J' : 0;
        config.auto_stop.release_virtual_keys = target == Target::AUTO_STOP_RELEASE
            ? std::vector<int>{'J'} : std::vector<int>{};
        config.trigger.hold_virtual_key = 'J';
        config.keyboard.debug_test_virtual_keys = {'J'};
        config.movement.spin_trigger = movement::Trigger::KEY;
        config.movement.spin_virtual_key = 'J';
        config.movement.large_trigger = movement::Trigger::KEY;
        config.movement.large_virtual_key = 'J';
        config.movement.spin_enabled = config.movement.large_enabled = false;
        const auto set_enabled = [&](bool enabled) {
            switch (target) {
                case Target::AUTO_STOP: case Target::AUTO_STOP_RELEASE:
                    config.auto_stop.enabled = enabled; break;
                case Target::TRIGGER: config.trigger.enabled = enabled; break;
                case Target::DEBUG_TEST: config.keyboard.debug_test_enabled = enabled; break;
                case Target::MOVEMENT_SPIN:
                    config.movement.enabled = true;
                    config.movement.spin_enabled = enabled; break;
                case Target::MOVEMENT_LARGE:
                    config.movement.enabled = true;
                    config.movement.large_enabled = enabled; break;
                default: break;
            }
        };
        expect(!config::detail::hotkey_binding_conflicts(config, target, 'J'),
            "禁用功能可以保留已被启用功能占用的J草稿");
        set_enabled(true);
        expect(config::detail::hotkey_binding_conflicts(config, target, 'J'),
            "启用功能捕获不得使用现有异常标记J");
        config.keyboard.anomaly_mark_virtual_keys = {VK_F9};
        expect(config::detail::hotkey_binding_conflicts(config, Target::ANOMALY_MARK, 'J'),
            "异常标记反向捕获不得使用已启用辅助功能J");
        set_enabled(false);
        expect(!config::detail::hotkey_binding_conflicts(config, Target::ANOMALY_MARK, 'J'),
            "辅助功能禁用后异常标记反向捕获可以复用J");
    }
}

void test_repeated_aim_capture_accepts_independent_keys() {
    using namespace overlay::detail;
    HotkeyCaptureState state;
    std::array<bool, 256> keys{};
    const std::array<int, 3> requested{VK_XBUTTON1, VK_XBUTTON2, 'K'};
    std::array<int, 3> captured{};
    for (std::size_t index = 0; index < requested.size(); ++index) {
        keys.fill(false);
        begin_hotkey_capture(state, keys);
        keys[requested[index]] = true;
        const auto result = update_hotkey_capture(state, keys);
        expect(result.type == HotkeyCaptureResultType::ASSIGNED && !state.active,
            "重复点击采集可分别获取任意单键，不要求组合键同时按下");
        captured[index] = result.virtual_key;
    }
    expect(captured == requested, "多次采集必须保留各次鼠标侧键和键盘键，供现有列表追加");
}

void test_recoil_editor_preview_uses_production_curve_without_mutating_base() {
    RecoilProfile base;
    base.id = "editor-fixture"; base.weapon_id = "synthetic"; base.revision = 7;
    base.points = {{0, 0, 0}, {20, 2, 4}, {60, -2, 8}, {100, 0, 12}};
    RecoilTuning edit;
    edit.x_strength = 0.5; edit.y_strength = 1.5; edit.start_offset_ms = 5; edit.time_scale = 2;
    RecoilProfile preview;
    std::string error;
    expect(compile_recoil_profile(base, edit, preview, error), "编辑草稿应通过生产曲线编译入口");
    expect(base.revision == 7 && base.points.back().time_ms == 100 && base.points.back().y_counts == 12,
        "编辑器预览不能改变已加载执行基线");
    expect(preview.revision == 8 && preview.state == RecoilProfileState::SCHEMA_VALID &&
        preview.points.back().time_ms == 185 && preview.points.back().y_counts == 18,
        "时序和强度编译成独立候选，不能继承人工接受状态");
    const auto middle = sample_recoil_profile(preview, 65);
    expect(std::abs(middle.x_counts) < 1e-9 && std::abs(middle.y_counts - 9) < 1e-9,
        "预览在同一生产插值器中保持原有X换向和Y累计意义");
    edit.start_offset_ms = -100;
    expect(!compile_recoil_profile(base, edit, preview, error), "草稿把节点移到射击事件前必须拒绝，而非仅在图上隐藏");
}

void test_output_arm_requires_input_health() {
    using overlay::detail::output_arm_available;
    expect(output_arm_available(true, false, true, true, false),
           "所有安全门满足时必须允许请求武装");
    expect(!output_arm_available(true, false, true, false, false),
           "输入健康未验证时必须禁用武装");
    expect(!output_arm_available(false, false, true, true, false) &&
               !output_arm_available(true, true, true, true, false) &&
               !output_arm_available(true, false, false, true, false) &&
               !output_arm_available(true, false, true, true, true),
           "运行、急停、配置和重载任一门关闭时都不得武装");
}

bool delay_compensation_tooltip_contract(std::string_view source) {
    constexpr std::string_view kLabel = "\"启用延迟补偿\"";
    constexpr std::string_view kToggle =
        "\"##enable_delay_compensation\"";
    constexpr std::string_view kToggleCall = "toggle_switch(";
    constexpr std::array<std::string_view, 4> kControlBoundaries{
        "form_row(",
        kToggleCall,
        "slider_float_control(",
        "slider_int_control(",
    };
    constexpr std::string_view kExpectedDefault =
        "新生成的 App 配置默认开启。";

    const std::size_t label = source.find(kLabel);
    const std::size_t toggle = source.find(kToggle);
    if (label == std::string::npos || toggle == std::string::npos ||
        source.find(kLabel, label + kLabel.size()) != std::string::npos ||
        source.find(kToggle, toggle + kToggle.size()) != std::string::npos) {
        return false;
    }

    const std::size_t label_end = label + kLabel.size();
    if (toggle <= label_end) return false;
    const std::size_t toggle_call = source.find(kToggleCall, label_end);
    std::size_t first_control_boundary = std::string_view::npos;
    for (const std::string_view boundary : kControlBoundaries) {
        const std::size_t position = source.find(boundary, label_end);
        if (position != std::string_view::npos &&
            (first_control_boundary == std::string_view::npos ||
             position < first_control_boundary)) {
            first_control_boundary = position;
        }
    }
    const std::size_t toggle_call_end = toggle_call == std::string_view::npos
        ? std::string_view::npos
        : source.find(");", toggle_call);
    if (first_control_boundary != toggle_call || toggle <= toggle_call ||
        toggle_call_end == std::string_view::npos ||
        toggle >= toggle_call_end) {
        return false;
    }

    const std::string_view tooltip =
        source.substr(label_end, toggle - label_end);
    return tooltip.find(kExpectedDefault) != std::string_view::npos &&
        tooltip.find("默认关闭") == std::string_view::npos;
}

void test_delay_compensation_tooltip_contract_rejects_ambiguous_pairing() {
    constexpr std::string_view kDuplicateToggle = R"cpp(
form_row(
    "启用延迟补偿",
    "新生成的 App 配置默认开启。");
toggle_switch(
    "##enable_delay_compensation", &first);
toggle_switch(
    "##enable_delay_compensation", &duplicate);
)cpp";
    constexpr std::string_view kDisplacedToggle = R"cpp(
form_row(
    "启用延迟补偿",
    "新生成的 App 配置默认开启。");
toggle_switch("##another_toggle", &other);
form_row("另一项", "另一项说明");
toggle_switch(
    "##enable_delay_compensation", &later);
)cpp";

    expect(!delay_compensation_tooltip_contract(kDuplicateToggle),
           "tooltip source seam 必须拒绝全局重复的目标 toggle token");
    expect(!delay_compensation_tooltip_contract(kDisplacedToggle),
           "tooltip source seam 必须拒绝跨越下一 form/control 的错误配对");
}

void test_delay_compensation_tooltip_states_new_app_default() {
    const auto overlay_dir = std::filesystem::path(__FILE__)
                                 .parent_path()
                                 .parent_path() /
                             "Xen/overlay";
    std::string source;
    bool source_opened = true;
    for (const char* filename : {
             "overlay.cpp",
             "overlay_overview.cpp",
             "overlay_aim_input_page.cpp"}) {
        std::ifstream input(overlay_dir / filename, std::ios::binary);
        if (!input.is_open()) {
            source_opened = false;
            break;
        }
        source.append(std::istreambuf_iterator<char>(input),
                      std::istreambuf_iterator<char>());
        source.push_back('\n');
    }
    expect(source_opened && delay_compensation_tooltip_contract(source),
           "延迟补偿 tooltip 必须说明新生成的 App 配置默认开启，"
           "且不得继续声称默认关闭");
    expect(source_opened &&
               source.find("不会自动武装物理输出") == std::string::npos &&
               source.find("将在输入健康就绪后自动武装") != std::string::npos &&
               source.find("保持解除状态，直到再次手动武装或重启 Runtime") != std::string::npos,
           "Overlay 武装与启动提示文案必须反映自动武装及手动解除保持语义");
}

void test_loaded_model_schema_state_for_collection_page() {
    using model_workspace::LoadedSchemaState;
    const std::string names = "{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}";
    const std::string joined = "CT-boby,CT-head,T-boby,T-head";
    const std::string v14 = "C:/XenLab/releases/Xen-current/models/14wv14.onnx";
    const std::string v13 = "C:/XenLab/releases/Xen-current/models/14wv13.onnx";
    const std::string sha = std::string(64, 'a');
    expect(model_workspace::loaded_schema_state(v14, sha, joined, true, v14, "", names) ==
               LoadedSchemaState::UNAVAILABLE, "未加载模型不得显示为匹配");
    expect(model_workspace::loaded_schema_state(v14, sha, joined, true, v14, sha, "") ==
               LoadedSchemaState::NAMES_INVALID, "names 缺失必须提示人工核对");
    expect(model_workspace::loaded_schema_state(v13, sha, joined, true, v14, sha, names) ==
               LoadedSchemaState::PATH_MISMATCH, "部署 v14 漏改路径必须单独报告路径不同");
    expect(model_workspace::loaded_schema_state(v14, std::string(64, 'b'), joined, true, v14, sha, names) ==
               LoadedSchemaState::HASH_MISMATCH, "路径一致但哈希不同必须单独报告");
    expect(model_workspace::loaded_schema_state(v14, std::string(64, 'A'), joined, true,
               "c:\\XenLab\\releases\\Xen-current\\models\\14WV14.onnx", sha, names) ==
               LoadedSchemaState::MATCHED, "路径大小写/分隔符与哈希大小写不影响匹配");
    expect(model_workspace::loaded_schema_state(v14, sha, "person,head", true, v14, sha, names) ==
               LoadedSchemaState::NAMES_MISMATCH, "类别顺序不同必须提示");
    expect(model_workspace::loaded_schema_state(v14, sha, joined, false, v14, sha, names) ==
               LoadedSchemaState::NOT_CONFIRMED, "一致但未确认仍需确认");
    expect(model_workspace::loaded_schema_state(v14, sha, " CT-boby, CT-head,T-boby, T-head ", true,
               v14, sha, names) == LoadedSchemaState::MATCHED, "逗号两侧空白与采集提交一致");
    for (const auto* invalid : {"CT-head,CT-boby,T-boby,T-head", "CT-boby,CT-head,T-boby,T-head,",
                               "CT-boby,,T-boby,T-head", "CT-boby,CT-head,T-boby,T-Head"})
        expect(model_workspace::loaded_schema_state(v14, sha, invalid, true, v14, sha, names) ==
                   LoadedSchemaState::NAMES_MISMATCH, "确认不能覆盖错序、空项或名称差异");
}

} // namespace

int main() {
    test_loaded_model_schema_state_for_collection_page();
    test_trigger_session_status_is_stable_without_masking_safety();
    test_render_target_resize_failure_blocks_draw_and_present();
    test_present_success_statuses_preserve_submission();
    test_present_device_removed_failure_is_owned_and_latched();
    test_present_device_reset_and_generic_failures_are_rejected();
    test_programmatic_shutdown_preserves_terminal_error_visibility();
    test_extended_key_name_lparam();
    test_metric_history_order_and_overwrite();
    test_metric_history_clear_and_floor();
    test_preview_geometry_mapping();
    test_detached_preview_geometry();
    test_preview_subscription_state();
    test_detached_preview_refresh_state();
    test_detection_role_mapping();
    test_hotkey_capture_state_machine();
    test_auxiliary_capture_requires_fresh_edge_and_cancel_wins();
    test_aim_and_auto_stop_hotkeys_share_without_bypassing_safety();
    test_disabled_hotkey_drafts_and_reverse_capture_share_one_policy();
    test_repeated_aim_capture_accepts_independent_keys();
    test_recoil_editor_preview_uses_production_curve_without_mutating_base();
    test_output_arm_requires_input_health();
    test_delay_compensation_tooltip_contract_rejects_ambiguous_pairing();
    test_delay_compensation_tooltip_states_new_app_default();
    if (failures != 0) {
        std::cerr << "Overlay 测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "Overlay 测试全部通过。\n";
    return 0;
}
