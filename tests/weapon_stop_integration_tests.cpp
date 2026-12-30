#include "auto_stop/auto_stop_worker.h"
#include "trigger/trigger_worker.h"
#include "weapon/weapon_timing.h"
#include "weapon/weapon_internal.h"
#include "runtime/weapon_context_internal.h"
#include "runtime/source_focus_internal.h"
#include "runtime/runtime_internal.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <iomanip>
#include <mutex>
#include <stdexcept>
#include <source_location>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
std::int64_t ns(Clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}
template<class Predicate> void until(Predicate predicate, std::chrono::milliseconds budget = 500ms,
        const std::source_location source = std::source_location::current()) {
    const auto deadline = Clock::now() + budget;
    while (!predicate()) {
        if (Clock::now() >= deadline) throw std::runtime_error(std::string("组合测试等待超时：") + source.file_name() + ":" + std::to_string(source.line()));
        std::this_thread::sleep_for(1ms);
    }
}
struct KeyCommand {
    std::uint8_t mask;
    Clock::time_point submitted, acknowledged;
};
class FakeMouse final : public IMouseController {
public:
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(const MouseMoveCommand&) noexcept override { ++moves; return {}; }
    bool output_owner_exclusive() const noexcept override { return true; }
    bool supports_wasd_keyboard() const noexcept override { return true; }
    bool supports_left_button() const noexcept override { return true; }
    bool left_button_faulted() const noexcept override { return button_fault.load(); }
    bool left_button_cleanup_required() const noexcept override { return left_down.load(); }
    bool poll_input(InputSnapshot& input) noexcept override {
        std::lock_guard lock(mutex);
        input = {}; input.state_valid = true; input.status = InputMonitorStatus::READY;
        input.sequence = sequence; input.virtual_keys[5] = activation;
        input.virtual_keys['W'] = (held & 1) != 0; input.virtual_keys['A'] = (held & 2) != 0;
        input.virtual_keys['S'] = (held & 4) != 0; input.virtual_keys['D'] = (held & 8) != 0;
        // 快照已复制后才到达物理按下。只在键盘消费者注入一次，补采始终读到真实新态。
        if (std::this_thread::get_id() == keyboard_reader && pending_edge && !held) {
            held = pending_edge; pending_edge = 0;
            events.push_back({held, true, 1, ++sequence, ns(Clock::now())});
            stale_delivered = true;
        }
        return true;
    }
    bool set_wasd_event_subscription(bool value) noexcept override {
        std::lock_guard lock(mutex); subscribed = value; return true;
    }
    bool read_wasd_events(WasdEventCursor& cursor, WasdEventBatch& batch) noexcept override {
        std::lock_guard lock(mutex);
        if (!cursor.epoch && keyboard_reader == std::thread::id{}) keyboard_reader = std::this_thread::get_id();
        batch = {}; batch.subscribed = subscribed; cursor.epoch = 1;
        for (const auto& event : events) if (event.sequence > cursor.sequence && batch.count < batch.events.size()) {
            batch.events[batch.count++] = event; cursor.sequence = event.sequence;
        }
        delivered = std::max(delivered, cursor.sequence);
        return true;
    }
    static KeyboardReceipt keyboard_ack() noexcept {
        KeyboardReceipt result;
        result.datagram_sent = true; result.disposition = KeyboardDisposition::ACKNOWLEDGED;
        result.protocol_ack_received_at = Clock::now();
        // 故意区分协议ACK与后端返回，禁止用返回时刻冒充ACK。
        std::this_thread::sleep_for(2ms);
        result.backend_completed_at = Clock::now();
        return result;
    }
    KeyboardReceipt set_wasd_keyboard(std::uint8_t mask) noexcept override {
        const auto started = Clock::now();
        const auto receipt = keyboard_ack();
        std::lock_guard lock(mutex);
        software = mask; keys.push_back({mask, started, receipt.protocol_ack_received_at});
        return receipt;
    }
    KeyboardReceipt set_wasd_mask(std::uint8_t key, bool masked) noexcept override {
        const auto receipt = keyboard_ack();
        std::lock_guard lock(mutex);
        if (masked) masks |= key; else masks &= ~key;
        return receipt;
    }
    KeyboardReceipt cleanup_wasd_keyboard() noexcept override {
        const auto receipt = keyboard_ack();
        ++cleanups;
        std::lock_guard lock(mutex);
        if (left_down.load()) cleanup_during_shot = true;
        masks = software = 0;
        if (same_key_cleanup_report)
            events.push_back({held, true, 1, ++sequence, ns(Clock::now())});
        return receipt;
    }
    ButtonReceipt set_left_button(bool down) noexcept override {
        if (!down && hold_up_ack.load()) {
            up_waiting.store(true);
            const auto deadline = Clock::now() + 500ms;
            while (hold_up_ack.load() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
            if (hold_up_ack.load()) up_wait_expired = true;
        }
        ButtonReceipt result;
        result.datagram_sent = true; result.disposition = ButtonDisposition::ACKNOWLEDGED;
        result.protocol_ack_received_at = Clock::now();
        std::this_thread::sleep_for(2ms);
        result.backend_completed_at = Clock::now(); result.cleanup_required = down;
        if (!down && unknown_up.load()) {
            result.disposition = ButtonDisposition::APPLICATION_UNKNOWN;
            result.protocol_ack_received_at = {};
            result.cleanup_required = true;
            button_fault = true;
        } else {
            left_down.store(down);
            if (!down) button_fault = false;
        }
        if (down) ++downs; else ++ups;
        return result;
    }
    void physical(std::uint8_t mask, bool activate) {
        std::lock_guard lock(mutex); held = mask; activation = activate;
        events.push_back({mask, true, 1, ++sequence, ns(Clock::now())});
    }
    void allow(bool activate) { std::lock_guard lock(mutex); activation = activate; }
    bool drained() { std::lock_guard lock(mutex); return delivered == sequence; }
    bool released() { std::lock_guard lock(mutex); return masks == 0 && software == 0 && !left_down; }
    std::vector<KeyCommand> keyboard_commands() { std::lock_guard lock(mutex); return keys; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    std::atomic<unsigned> downs{0}, ups{0}, moves{0}, cleanups{0};
    std::atomic<bool> hold_up_ack{false}, up_waiting{false};
    std::atomic<bool> unknown_up{false}, button_fault{false}, up_wait_expired{false};
    std::atomic<bool> cleanup_during_shot{false};
    bool same_key_cleanup_report = false;
    void press_after_snapshot(std::uint8_t direction) {
        std::lock_guard lock(mutex);
        pending_edge = direction;
    }
    std::uint8_t pending_edge = 0;
    std::atomic<bool> stale_delivered{false};
    std::thread::id keyboard_reader{};
private:
    std::mutex mutex;
    std::vector<WasdEvent> events;
    std::vector<KeyCommand> keys;
    std::uint64_t sequence = 0, delivered = 0;
    std::uint8_t held = 0, masks = 0, software = 0;
    bool activation = false, subscribed = false;
    std::atomic<bool> left_down{false};
};
std::shared_ptr<TriggerObservation> fresh_observation(std::uint64_t sequence) {
    auto result = std::make_shared<TriggerObservation>();
    result->detections.push_back({30, 30, 70, 70, .9f, 0});
    result->center_x = result->center_y = 50;
    result->roi_width = result->roi_height = 100;
    result->epoch = 1; result->sequence = sequence;
    result->observed_at = Clock::now(); result->valid = result->timing_valid = true;
    return result;
}
// 将真实Aim选中生命周期接入生产许可转换，不再由fixture无条件续期目标。
class AimTargetPublisher {
public:
    AimTargetPublisher() : aim(config) {}
    void publish(AutoStopWorker& stop, TriggerWorker& trigger,
                 std::shared_ptr<TriggerObservation> observation) {
        AimFrame frame;
        frame.detections = observation->detections;
        frame.roi_width = frame.roi_height = 100;
        frame.control_center_x = frame.control_center_y = 50;
        frame.sequence = observation->sequence; frame.observation_epoch = 1;
        frame.captured_at = observation->observed_at; frame.control_at = Clock::now();
        // 此专项验证目标生命周期；位移发送与Y并发由专门输出专项覆盖。
        frame.lock_active = false;
        const auto selected = aim.process(frame);
        FrameTiming timing;
        timing.source_time_timing_valid = true;
        timing.source_clock_uncertainty_ms = 1;
        timing.source_time_at = frame.captured_at;
        const auto permits = runtime::detail::auto_stop_target_permits(
            frame, selected, config, timing, Clock::now());
        trigger.publish(observation);
        stop.publish_target(permits.admission_until, permits.reason);
        stop.publish_tracking_target(permits.tracking_until);
    }
private:
    AimConfig config;
    Aim aim;
};
void gsi_trust_breaks_require_release() {
    const auto catalog = weapon::default_timing_catalog();
    for (const std::string_view failure : {"identity", "death", "invalid", "unknown_weapon", "timeout", "focus", "input", "manual", "emergency"}) {
        weapon::GsiConfig gc; gc.enabled = true;
        weapon::detail::GsiState gsi;
        runtime::detail::TriggerWeaponContext adapter;
        TriggerController controller;
        TriggerConfig config; config.enabled = true; config.hold_virtual_key = 5; config.fire_delay_ms = 0;
        require(controller.configure(config), "GSI安全回归配置");
        auto now = Clock::now();
        std::uint64_t ts = 1700000000;
        nlohmann::json data = {{"provider", {{"appid", 730}, {"steamid", "123"}, {"timestamp", ts}}},
            {"player", {{"steamid", "123"}, {"activity", "playing"}, {"state", {{"health", 100}}},
                {"weapons", {{"weapon_0", {{"name", "weapon_ak47"}, {"state", "active"},
                    {"ammo_clip", 30}, {"ammo_clip_max", 30}, {"ammo_reserve", 90}}}}}}}};
        auto ingest = [&] {
            data["provider"]["timestamp"] = ++ts;
            gsi.ingest(data.dump(), gc, now, ts * 1000);
        };
        auto permit = [&](bool held = true) {
            TriggerPermit p; p.enabled = p.healthy = p.focused = p.armed = true; p.held = held;
            p.context = adapter.update(gsi.snapshot(now), catalog, now); return p;
        };
        ingest(); controller.tick(permit(false), now);
        now += 1ms;
        // 未产生旧按钮债务；健康上下文下已建立许可，随后只施加一个安全断点。
        controller.tick(permit(), now);
        if (failure == "identity" || failure == "death" || failure == "invalid" || failure == "unknown_weapon" || failure == "timeout") {
            if (failure == "timeout") now += 3s;
            else {
                if (failure == "identity") data["provider"]["steamid"] = data["player"]["steamid"] = "456";
                if (failure == "death") data["player"]["state"]["health"] = 0;
                if (failure == "invalid") data["player"].erase("weapons");
                if (failure == "unknown_weapon") data["player"]["weapons"]["weapon_0"]["name"] = "weapon_unrecognized_future_item";
                ingest();
                // 故意不让controller读失败快照，信任断点必须由发布端持久保存。
            }
            data["provider"]["steamid"] = data["player"]["steamid"] = "123";
            data["player"]["state"]["health"] = 100;
            data["player"]["weapons"] = {{"weapon_0", {{"name", "weapon_ak47"}, {"state", "active"},
                {"ammo_clip", 30}, {"ammo_clip_max", 30}, {"ammo_reserve", 90}}}};
            now += 1ms; ingest(); controller.tick(permit(), now);
        } else {
            data["player"]["weapons"]["weapon_0"]["state"] = "reloading";
            now += 1ms; ingest(); controller.tick(permit(), now);
            auto broken = permit();
            if (failure == "focus") broken.focused = false;
            if (failure == "input") broken.healthy = false;
            if (failure == "manual") broken.physical_left_down = true;
            if (failure == "emergency") broken.armed = false;
            now += 1ms; controller.tick(broken, now);
            data["player"]["weapons"]["weapon_0"]["state"] = "active";
            now += 1ms; ingest(); controller.tick(permit(), now);
        }
        now += 1ms;
        if (failure == "manual") {
            // 现行 43f47fa 契约：仅人工左键阻断时，松开左键并恢复持枪后自动重武装，不要求额外松开激活键；
            // 全自动步枪 (weapon_ak47) 在人工左键松开后施加 240ms 退避防抢权，满 240ms 后自动恢复开火。
            require(controller.tick(permit(), now).snapshot.reason != TriggerReason::WAIT_RELEASE,
                "仅人工左键中断并在松开左键恢复后应自动重武装，不再卡在WAIT_RELEASE");
            now += 1ms;
            auto observation = fresh_observation(1); observation->observed_at = now;
            require(controller.observe(*observation, permit(), now).snapshot.reason == TriggerReason::COOLDOWN,
                "全自动武器人工左键松开后 240ms 退避期内必须保持 COOLDOWN");
            now += 240ms;
            observation = fresh_observation(2); observation->observed_at = now;
            require(controller.observe(*observation, permit(), now).button_action == TriggerButtonAction::DOWN,
                "人工左键松开满 240ms 后保持激活键即可继续建立开火决策");
        } else {
            require(controller.tick(permit(), now).snapshot.reason == TriggerReason::WAIT_RELEASE,
                "信任/安全中断即使被普通换弹遮盖或消费者跳过，也必须要求松键重新武装");
            controller.tick(permit(false), now);
            now += 1ms;
            auto observation = fresh_observation(1); observation->observed_at = now;
            require(controller.observe(*observation, permit(), now).button_action == TriggerButtonAction::DOWN,
                "健康状态松键后才可建立新的GSI会话");
        }
    }
}

// 走生产解析/连续性/Runtime转换，再驱动两个生产worker；许可始终来自FakeMouse。
void gsi_session_recovery(const char* transition, bool hud_reference = false, bool aim_random = false) {
    const auto catalog = weapon::default_timing_catalog();
    weapon::GsiConfig gsi_config; gsi_config.enabled = true;
    weapon::detail::GsiState gsi;
    std::mutex gsi_mutex;
    runtime::detail::TriggerWeaponContext trigger_context;
    std::uint64_t timestamp = 1700000000;
    auto ingest = [&](const char* name, const char* state, int ammo) {
        nlohmann::json payload = {
            {"provider", {{"appid", 730}, {"steamid", "76561198000000000"}, {"timestamp", ++timestamp}}},
            {"player", {{"steamid", "76561198000000000"}, {"activity", "playing"}, {"state", {{"health", 100}}},
                {"weapons", {{"weapon_0", {{"name", name}, {"state", state}, {"ammo_clip", ammo},
                    {"ammo_clip_max", 30}, {"ammo_reserve", 90}}}}}}}};
        if (std::string_view(name) == "weapon_knife" || std::string_view(name) == "weapon_hegrenade") {
            auto& item = payload["player"]["weapons"]["weapon_0"];
            item["type"] = std::string_view(name) == "weapon_knife" ? "Knife" : "Grenade";
            item.erase("ammo_clip"); item.erase("ammo_clip_max"); item.erase("ammo_reserve");
        }
        std::lock_guard lock(gsi_mutex);
        gsi.ingest(payload.dump(), gsi_config, Clock::now(), timestamp * 1000);
    };
    auto snapshot = [&] { std::lock_guard lock(gsi_mutex); return gsi.snapshot(Clock::now()); };
    ingest("weapon_ak47", "active", 30);
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; },
        [&] { const auto current = snapshot();
            return runtime::detail::auto_stop_weapon_context(current, true, &catalog, Clock::now()); });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); },
        [&] { const auto current = snapshot(); return trigger_context.update(current, catalog, Clock::now()); },
        [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime deadline) {
            if (!stop.resume_movement(id, deadline - (hud_reference ? 90ms : 58ms))) stop.cancel(id);
        });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = true; sc.counter_hold_ms = 40; sc.shot_after_release_ms = 18;
    TriggerConfig tc; tc.enabled = true; tc.hold_virtual_key = 5; tc.fire_delay_ms = 0;
    tc.require_stop = tc.allow_estimated_stop = true; tc.max_observation_age_ms = 300;
    tc.random_timing_enabled = aim_random;
    mouse->physical(0, false);
    sc.experimental_hud_model = hud_reference;
    require(stop.start(sc) && trigger.start(tc), "GSI组合worker启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, true);
    // HUD保留历史积分；给最新A实际加速时间越过kBrakeStopMargin(0.08)，避免<14.5ms抢跑退入mask_only。
    if (hud_reference) std::this_thread::sleep_for(60ms);
    std::uint64_t sequence = 0;
    AimTargetPublisher aim_target;
    auto publish = [&] {
        if (aim_random) aim_target.publish(stop, trigger, fresh_observation(++sequence));
        else { stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms); trigger.publish(fresh_observation(++sequence)); }
    };
    TriggerSnapshot initial_down;
    until([&] {
        publish();
        const auto firing = trigger.firing_signal();
        const auto current = trigger.snapshot();
        // 按钮ACK先于完整快照发布；两个getter必须用命令编号关联。
        if (!firing.confirmed_down || current.command_id != firing.id ||
            !current.button_may_be_down || current.estimated_stop_request_id == 0) return false;
        initial_down = current;
        return true;
    }, 1200ms);
    const auto old_stop = initial_down.estimated_stop_request_id;
    const auto old_keys = mouse->keyboard_commands().size();
    const auto before = mouse->downs.load();
    if (std::string_view(transition).starts_with("weapon_")) ingest(transition, "active", 0);
    else if (std::string_view(transition) == "switch") ingest("weapon_deagle", "active", 7);
    else ingest("weapon_ak47", transition, 0);
    until([&] { return !trigger.snapshot().button_may_be_down && stop.estimated_completion_id() == 0; }, 1200ms);
    if (std::string_view(transition) != "switch") {
        const auto end = Clock::now() + 25ms;
        while (Clock::now() < end) { publish(); std::this_thread::sleep_for(1ms); }
        require(mouse->downs == before, "普通不可用期间不得发送DOWN");
        ingest("weapon_ak47", "active", 30);
    }
    bool recovered = false;
    TriggerSnapshot state;
    const auto end = Clock::now() + 1200ms;
    while (Clock::now() < end) {
        publish();
        const auto firing = trigger.firing_signal();
        const auto current = trigger.snapshot();
        state = current;
        if (firing.confirmed_down && current.command_id == firing.id && current.button_may_be_down &&
            current.command_id != initial_down.command_id && current.estimated_stop_request_id != 0 &&
            current.estimated_stop_request_id != old_stop) { recovered = true; break; }
        std::this_thread::sleep_for(1ms);
    }
    const bool stop_latched = stop.snapshot().recovery_pending;
    if (!recovered) {
        // 失败时先收现场，再停止worker，避免清理覆盖真正阻断；不改变等待或断言。
        const auto stopped = stop.snapshot();
        const auto current_gsi = snapshot();
        const auto observed_at = Clock::now();
        const auto log = trigger.execution_log();
        nlohmann::json diagnostic = {
            {"transition", transition}, {"observed_at_ns", ns(observed_at)},
            {"stop", {{"status", AutoStopStatusName(stopped.status)},
                {"block", AutoStopBlockReasonName(stopped.block_reason)}, {"request_id", stopped.request_id},
                {"requests", stopped.requests}, {"completed", stopped.completed}, {"canceled", stopped.canceled},
                {"recovery_pending", stopped.recovery_pending}, {"cleanup_unknown", stopped.cleanup_unknown},
                {"target_available", stopped.target_available}, {"focused", stopped.source_focused},
                {"counter_release_ack_ns", stopped.counter_release_ack_ns}, {"completion_ready_ns", stopped.completion_ready_ns},
                {"cleanup_attempts", stopped.cleanup_attempts}, {"cleanup_failures", stopped.cleanup_failures},
                {"weapon_valid", stopped.weapon_context.valid}, {"session_trusted", stopped.weapon_context.session_trusted},
                {"weapon_generation", stopped.weapon_context.generation}, {"trust_generation", stopped.weapon_context.trust_generation}}},
            {"gsi", {{"status", weapon::status_name(current_gsi.status)}, {"valid", current_gsi.valid},
                {"source_epoch", current_gsi.source_epoch}, {"control_safety_epoch", current_gsi.control_safety_epoch},
                {"received_at_ns", ns(current_gsi.received_at)}, {"valid_until_ns", ns(current_gsi.valid_until)}}},
            {"trigger_dropped", log.dropped_count}, {"keyboard", nlohmann::json::array()},
            {"trigger_tail", nlohmann::json::array()}};
        for (const auto& key : mouse->keyboard_commands())
            diagnostic["keyboard"].push_back({{"mask", key.mask}, {"submitted_ns", ns(key.submitted)}, {"ack_ns", ns(key.acknowledged)}});
        const auto tail = log.events.size() > 24 ? log.events.size() - 24 : 0;
        for (auto i = tail; i < log.events.size(); ++i) {
            const auto& event = log.events[i];
            diagnostic["trigger_tail"].push_back({{"sequence", event.sequence}, {"observed_at_ns", ns(event.observed_at)},
                {"reason", TriggerReasonName(event.snapshot.reason)}, {"phase", static_cast<int>(event.snapshot.phase)},
                {"command_id", event.snapshot.command_id}, {"estimated_stop_id", event.snapshot.estimated_stop_request_id},
                {"stop_not_needed", event.snapshot.stop_not_needed}, {"backend_called", event.backend_called},
                {"button_action", static_cast<int>(event.button_action)}, {"rejection", event.rejection_reason}});
        }
        std::cerr << "GSI恢复失败现场：" << diagnostic.dump() << '\n';
    }
    trigger.stop(); stop.stop();
    if (!recovered) std::cerr << "transition=" << transition << " trigger=" << static_cast<int>(state.reason)
        << " stop_recovery_pending=" << stop_latched << '\n';
    require(recovered, "持续持键的正常GSI武器过渡必须恢复，不要求松键");
    require(state.estimated_stop_request_id != old_stop && state.estimated_stop_request_id != 0,
        "恢复不得继承旧武器急停编号");
    if (std::string_view(transition).starts_with("weapon_")) {
        const auto keys = mouse->keyboard_commands();
        const auto log = trigger.execution_log();
        const auto down = std::find_if(log.events.begin(), log.events.end(), [&](const auto& event) {
            return event.button_action == TriggerButtonAction::DOWN && event.backend_called &&
                event.snapshot.command_id == state.command_id;
        });
        require(keys.size() >= old_keys + 3 && keys[old_keys].mask == 0 && keys[old_keys + 1].mask == 8 &&
            keys[old_keys + 2].mask == 0, "刀雷切回枪须基于当前持A新发zero到D到zero完整制动");
        require(keys[old_keys + 2].submitted >= keys[old_keys + 1].acknowledged + (hud_reference ? 0ms : 40ms) &&
            down != log.events.end() && down->call_started_at >= keys[old_keys + 2].acknowledged + 18ms &&
            !down->snapshot.stop_not_needed, "刀雷恢复的实际DOWN必须等待新制动ACK，禁止原地绕过");
    }
    require(state.firing_context.timing_weapon_id == (std::string_view(transition) == "switch" ? "deagle" : "ak47"),
        "恢复必须使用当前武器时序");
}
void run_weapon(const char* weapon_id, bool cycle = false, bool lose_candidate = false, bool lose_target = false,
                bool leave_trigger_region = false) {
    const auto catalog = weapon::default_timing_catalog();
    const auto* profile = weapon::find_timing(catalog, weapon_id);
    require(profile && profile->enabled, "组合测试须使用共享表有效武器");
    auto mouse = std::make_shared<FakeMouse>();
    // 清理期间的同键监听报告必须允许下一轮真正制动完成并解除Trigger等待。
    mouse->same_key_cleanup_report = cycle;
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    std::atomic<unsigned> trigger_requests{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    std::function<void(std::uint64_t, TriggerTime)> resume;
    if (cycle) resume = [&](std::uint64_t id, TriggerTime deadline) {
        const bool accepted = stop.resume_movement(id, deadline - 58ms);
        // 与生产回调一致：跟踪已撤销时归还可拒绝，继续取消旧请求以收齐清理责任。
        if (!accepted && lose_target) stop.cancel(id);
        else require(accepted, "有效循环必须接收当前点射对应的急停归还");
    };
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { ++trigger_requests; return stop.request(id); },
        [&](std::uint64_t id) { stop.cancel(id); }, [&] {
            TriggerContext result{1, true, true};
            result.timing_required = result.timing_valid = true;
            result.shot_hold_ms = profile->shot_hold_ms; result.fire_interval_ms = profile->fire_interval_ms;
            result.timing_catalog_revision = catalog.revision; result.timing_weapon_id = profile->canonical_id;
            return result;
        }, [&] { return stop.estimated_completion_id(); }, std::move(resume));
    AutoStopConfig stop_config{true, 5};
    stop_config.cycle_enabled = cycle;
    stop_config.counter_hold_ms = 40; stop_config.shot_after_release_ms = 18;
    TriggerConfig trigger_config;
    trigger_config.enabled = true; trigger_config.hold_virtual_key = 5; trigger_config.fire_delay_ms = 0;
    trigger_config.require_stop = trigger_config.allow_estimated_stop = true;
    trigger_config.max_observation_age_ms = 300;
    if (leave_trigger_region) trigger_config.range_percent = 50;
    mouse->physical(0, false);
    require(stop.start(stop_config), "急停生产worker启动失败");
    require(trigger.start(trigger_config), "扳机生产worker启动失败");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, false);
    until([&] { return mouse->drained(); });
    std::this_thread::sleep_for(100ms);
    require(mouse->downs == 0, "允许键未按下不得开火");
    mouse->allow(true);
    std::uint64_t sequence = 0;
    if (leave_trigger_region) {
        until([&] {
            stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms);
            trigger.publish(fresh_observation(++sequence));
            return mouse->downs == 1 && trigger.firing_signal().confirmed_down;
        }, 1200ms);
        until([&] {
            auto moved = fresh_observation(++sequence);
            // 原身体仍唯一连续匹配，但准星已离开缩小后的触发范围。
            moved->detections[0].x1 += 11;
            moved->detections[0].x2 += 11;
            stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms);
            trigger.publish(moved);
            return mouse->ups == 1 && !trigger.snapshot().button_may_be_down;
        }, 1200ms);
        require(stop.snapshot().cycle_count <= 1, "短点射未结束前不得提前启动下一轮急停");
    }
    const bool separate_stops = std::string_view(weapon_id) == "ak47" || std::string_view(weapon_id) == "m4a1_s";
    const bool burst_retain = cycle && !separate_stops && profile->fire_interval_ms > 0 && profile->fire_interval_ms <= 400;
    const bool per_shot_return = cycle && !burst_retain;
    const bool expect_two_stops = per_shot_return || (burst_retain && lose_target);
    std::uint64_t expected_cycles = per_shot_return ? 2 : 0;
    if (lose_candidate) {
        until([&] {
            stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms);
            trigger.publish(fresh_observation(++sequence));
            return mouse->downs == 1 && trigger.firing_signal().confirmed_down;
        }, 1200ms);
        auto missing = fresh_observation(++sequence);
        missing->detections.clear();
        trigger.publish(missing);
        if (lose_target) stop.publish_tracking_target({});
        until([&] { return mouse->ups == 1 && !trigger.snapshot().button_may_be_down; });
        if (per_shot_return) {
            until([&] { const auto current = stop.snapshot();
                return mouse->released() && (lose_target ? current.canceled + current.cycle_count >= 1 : current.cycle_count == 1); });
            expected_cycles = stop.snapshot().cycle_count + 1;
        } else if (lose_target) {
            until([&] { return mouse->released() && stop.estimated_completion_id() == 0; });
        }
        require(!stop.snapshot().recovery_pending, "候选丢失后的已确认抬键不得要求松键重按");
        const auto waiting_until = Clock::now() + std::chrono::milliseconds(profile->fire_interval_ms) + 80ms;
        while (Clock::now() < waiting_until) {
            stop.publish_tracking_target(lose_target ? Clock::time_point{} : Clock::now() + 300ms);
            stop.publish_target(lose_target ? Clock::now() : Clock::now() + 300ms);
            auto empty = fresh_observation(++sequence);
            empty->detections.clear();
            trigger.publish(empty);
            require(mouse->downs == 1, "候选未恢复期间不得再次开火");
            if (lose_target) require(stop.snapshot().requests == 1, "目标未恢复期间不得重新接管移动");
            std::this_thread::sleep_for(1ms);
        }
    }
    until([&] {
        stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms);
        trigger.publish(fresh_observation(++sequence));
        return mouse->ups >= 2 && !trigger.snapshot().button_may_be_down &&
            (!per_shot_return || (stop.snapshot().cycle_count >= expected_cycles && mouse->released()));
    }, 2500ms);
    const auto keys = mouse->keyboard_commands();
    const auto stopped = stop.snapshot();
    require(keys.size() == (expect_two_stops ? 6 : 3) && keys[0].mask == 0 && keys[1].mask == 8 && keys[2].mask == 0,
        "每次接管均须zero→D→zero，AK、M4A1-S与慢速循环须逐发制动，其他快枪保持既有复用策略");
    if (expect_two_stops) require(keys[3].mask == 0 && keys[4].mask == 8 && keys[5].mask == 0 &&
        !mouse->cleanup_during_shot.load(),
        "两轮制动均须完整发送zero→D→zero，且不得在LEFT DOWN期间提前归还移动");
    if (per_shot_return) require(stopped.cycle_moving && stopped.cycle_count == expected_cycles,
        "逐发循环每发LEFT UP确认后必须归还移动并递增cycle_count");
    require(keys[2].submitted >= keys[1].acknowledged + 40ms, "反向按住不得早于ACK加40ms释放");
    require(stopped.requests == (expect_two_stops ? 2 : 1) && stopped.completed == (expect_two_stops ? 2 : 1) && trigger_requests == 0,
        "制动请求与完成次数必须与武器复用策略一致，不额外创建观察租约或急停请求");
    require(!stopped.fire_permitted, "估计时序不得伪造严格观察资格");
    mouse->allow(false);
    until([&] { return stop.estimated_completion_id() == 0 && mouse->released(); });
    trigger.stop(); stop.stop();
    const auto log = trigger.execution_log();
    std::vector<TriggerExecutionEvent> down_events, up_events;
    for (const auto& event : log.events) if (event.backend_called && event.receipt_status == TriggerReceiptStatus::ACKNOWLEDGED) {
        if (event.button_action == TriggerButtonAction::DOWN) down_events.push_back(event);
        if (event.button_action == TriggerButtonAction::UP) up_events.push_back(event);
    }
    require(down_events.size() == 2 && up_events.size() == 2, "共享worker应完成两对DOWN/UP并无多余点击");
    require(down_events[0].call_started_at >= keys[2].acknowledged + 18ms,
        "最终软件释放ACK后不足18ms不得发出LEFT DOWN");
    require(down_events[1].call_started_at - down_events[0].call_started_at >= std::chrono::milliseconds(profile->fire_interval_ms),
        "武器两次DOWN实际提交间隔不得短于共享参数");
    for (std::size_t index = 0; index < 2; ++index) {
        if (lose_candidate && index == 0)
            require(up_events[index].snapshot.reason == TriggerReason::NO_CANDIDATE ||
                (lose_target && up_events[index].snapshot.reason == TriggerReason::STOP_EXPIRED),
                "首发必须由候选失效提前抬键，不能用正常到期冒充恢复回归");
        else require(up_events[index].call_started_at >= down_events[index].protocol_ack_received_at + std::chrono::milliseconds(profile->shot_hold_ms),
            "正常LEFT UP提交不得早于DOWN协议ACK加武器按住时长");
        require(down_events[index].snapshot.estimated_stop_request_id == (expect_two_stops ? index + 1 : stopped.request_id),
            "每发须绑定对应急停worker的估计完成id");
        if (expect_two_stops) require(down_events[index].call_started_at >= keys[index * 3 + 2].acknowledged + 18ms,
            "每轮LEFT DOWN都需等待本轮反向释放ACK加18ms");
    }
    require(mouse->released() && mouse->moves == 0, "松允许键清理必须归还键鼠且不得产生鼠标位移");
    std::cout << weapon_id << "：共享生产worker组合证据通过，未连接设备\n";
}
// 从未DOWN和已DOWN两个阶段验证真实人物消失；纯触发域丢失仍保留跟踪资格。
void target_loss_lifecycle(bool already_down, bool hud_reference = false) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); }, {},
        [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime deadline) { stop.resume_movement(id, deadline - 58ms); });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = true;
    TriggerConfig tc; tc.enabled = tc.require_stop = tc.allow_estimated_stop = true;
    tc.hold_virtual_key = 5; tc.fire_delay_ms = 0; tc.range_percent = 50;
    tc.press_duration_ms = 200; tc.shot_interval_ms = 500; tc.max_observation_age_ms = 300;
    mouse->physical(0, false);
    sc.experimental_hud_model = hud_reference;
    require(stop.start(sc) && trigger.start(tc), "目标生命周期组合worker启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, true);
    // HUD保留历史积分；给最新A实际加速时间越过kBrakeStopMargin(0.08)，避免<14.5ms抢跑退入mask_only。
    if (hud_reference) std::this_thread::sleep_for(60ms);
    std::uint64_t sequence = 0;
    auto publish_visible = [&](bool inside) {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        auto observation = fresh_observation(++sequence);
        if (!inside) {
            observation->detections[0].x1 += 11;
            observation->detections[0].x2 += 11;
        }
        trigger.publish(observation);
    };
    until([&] {
        publish_visible(already_down);
        return already_down ? trigger.firing_signal().confirmed_down :
            stop.estimated_completion_id() != 0 && trigger.snapshot().reason == TriggerReason::NO_CANDIDATE;
    }, 1200ms);
    const auto previous_stop = stop.estimated_completion_id();
    require(previous_stop != 0, "人物消失前必须已拥有本轮完成资格");
    if (!already_down) {
        // 仅准星离开人物或触发范围，仍有同一跟踪人物，不得归还键盘。
        const auto keep_until = Clock::now() + 80ms;
        while (Clock::now() < keep_until) {
            stop.publish_tracking_target(Clock::now() + 300ms);
            stop.publish_target({}, AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET);
            auto outside = fresh_observation(++sequence);
            outside->detections[0].x1 += 40; outside->detections[0].x2 += 40;
            trigger.publish(outside);
            require(stop.estimated_completion_id() == previous_stop && !mouse->released() && mouse->downs == 0,
                "仍有跟踪人物时离开触发域或准星离人物不得误释放急停");
            std::this_thread::sleep_for(1ms);
        }
    }
    auto missing = fresh_observation(++sequence); missing->detections.clear();
    trigger.publish(missing);
    stop.publish_target({}, AutoStopBlockReason::NO_TARGET);
    stop.publish_tracking_target({});
    until([&] { return mouse->released() && !trigger.snapshot().button_may_be_down &&
        stop.estimated_completion_id() == 0 && !stop.snapshot().recovery_pending; }, 1200ms);
    require(!stop.snapshot().recovery_pending, "真实人物消失只撤销本轮急停，不要求松许可键");
    require(!mouse->cleanup_during_shot.load(), "已DOWN后人物消失必须先LEFT UP ACK再归还键盘");
    const auto requests_after_loss = stop.snapshot().requests;
    const auto missing_until = Clock::now() + 70ms;
    while (Clock::now() < missing_until) {
        auto empty = fresh_observation(++sequence); empty->detections.clear(); trigger.publish(empty);
        require(mouse->released() && stop.snapshot().requests == requests_after_loss,
            "人物未恢复期间不得凭旧目标再次接管");
        std::this_thread::sleep_for(1ms);
    }
    until([&] {
        publish_visible(true);
        const auto firing = trigger.firing_signal();
        const auto state = trigger.snapshot();
        return firing.confirmed_down && state.estimated_stop_request_id != 0 &&
            state.estimated_stop_request_id != previous_stop;
    }, 1500ms);
    require(stop.snapshot().requests > requests_after_loss && !stop.snapshot().recovery_pending,
        "持续许可下新人物必须重新急停并绑定新编号后才触发");
    trigger.stop(); stop.stop();
    require(mouse->released() && !mouse->cleanup_during_shot.load(), "组合关闭仍遵循先UP后键盘归还");
}
void held_direction_after_overlap_requires_completed_brake(bool hud_reference = false) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); }, {},
        [&] { return stop.estimated_completion_id(); }, {}, {},
        [&](const InputSnapshot& input) { return stop.idle_for_trigger(input); });
    AutoStopConfig stop_config{true, 5};
    stop_config.counter_hold_ms = 40; stop_config.shot_after_release_ms = 18;
    TriggerConfig config;
    config.enabled = config.require_stop = config.allow_estimated_stop = true;
    config.hold_virtual_key = 5; config.fire_delay_ms = 0;
    config.press_duration_ms = 150; config.shot_interval_ms = 500; config.max_observation_age_ms = 500;
    mouse->physical(0, false);
    stop_config.experimental_hud_model = hud_reference;
    require(stop.start(stop_config) && trigger.start(config), "方向重叠组合worker启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    // 连续真实事件清空旧运动历史，随后始终保持D和许可；目标在重叠结束后才出现。
    for (const auto mask : {2, 10, 8}) {
        mouse->physical(static_cast<std::uint8_t>(mask), true);
        until([&] { return mouse->drained(); });
    }
    // HUD保留历史积分；给最新D实际输入时间，不能假定换键瞬间速度已变号。
    if (hud_reference) std::this_thread::sleep_for(220ms);
    std::uint64_t sequence = 0;
    until([&] {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        trigger.publish(fresh_observation(++sequence));
        return trigger.firing_signal().confirmed_down;
    }, 1200ms);
    const auto keys = mouse->keyboard_commands();
    const auto log = trigger.execution_log();
    const auto down = std::find_if(log.events.begin(), log.events.end(), [](const auto& event) {
        return event.button_action == TriggerButtonAction::DOWN && event.backend_called;
    });
    if (hud_reference) {
        const auto state = stop.snapshot();
        nlohmann::json diagnostic = {
            {"case", "held_direction_after_overlap"}, {"stop_status", AutoStopStatusName(state.status)},
            {"stop_block", AutoStopBlockReasonName(state.block_reason)}, {"request_id", state.request_id},
            {"requests", state.requests}, {"completed", state.completed}, {"canceled", state.canceled},
            {"hud_velocity", state.hud_velocity}, {"hud_plan_ms", state.hud_plan_ms},
            {"hud_seeded", state.hud_seeded}, {"release_ack_ns", state.counter_release_ack_ns},
            {"completion_ready_ns", state.completion_ready_ns}, {"keys", nlohmann::json::array()},
            {"trigger_down", down == log.events.end() ? nlohmann::json(nullptr) : nlohmann::json{
                {"time_ns", ns(down->call_started_at)}, {"stop_id", down->snapshot.estimated_stop_request_id},
                {"stop_not_needed", down->snapshot.stop_not_needed}}}};
        for (const auto& key : keys) diagnostic["keys"].push_back({{"mask", key.mask},
            {"submitted_ns", ns(key.submitted)}, {"ack_ns", ns(key.acknowledged)}});
        std::cerr << "HUD方向重叠组合现场：" << diagnostic.dump() << '\n';
    }
    // HUD冲突保护先取消mask-only请求，允许此前的全UP清理；不能把其索引冒充新反向。
    const auto start = hud_reference && keys.size() >= 3 ? keys.size() - 3 : 0;
    require(!hud_reference || std::all_of(keys.begin(), keys.begin() + start,
        [](const auto& key) { return key.mask == 0; }), "HUD新制动前不能发送旧方向反向");
    require(keys.size() >= 3 && keys[start].mask == 0 && keys[start + 1].mask == 2 && keys[start + 2].mask == 0,
        "持D必须完成zero到A反向到zero，不能长期MASKED或误判原地");
    if (hud_reference)
        require(keys[start + 2].submitted >= keys[start + 1].acknowledged + 60ms &&
            std::chrono::duration<double, std::milli>(keys[start + 2].submitted - keys[start + 1].acknowledged).count()
                >= stop.snapshot().hud_plan_ms[1],
            "HUD持续D的满幅模型应按14减速，不能退回固定40ms");
    else require(keys[2].submitted >= keys[1].acknowledged + 40ms, "反向必须从协议ACK保持完整40ms");
    require(down != log.events.end() && down->call_started_at >= keys[start + 2].acknowledged + 18ms,
        "真实DOWN提交必须晚于反向释放ACK加18ms");
    require(!down->snapshot.stop_not_needed && down->snapshot.estimated_stop_request_id != 0 &&
        down->snapshot.estimated_stop_request_id == stop.snapshot().request_id,
        "持方向开火必须引用本轮制动资格，不能用原地绕过");
    mouse->allow(false);
    until([&] { return !trigger.firing_signal().confirmed_down; });
    trigger.stop(); stop.stop();
    require(mouse->released(), "方向重叠组合结束必须收齐UP和键盘归还");
}
// 生产双worker跨目标连续点射：旧LEFT清债后归还，再以新编号完整制动。
void target_change_returns_before_next_brake(bool hud_reference = false, bool aim_random = false) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); }, {},
        [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime deadline) {
            if (!stop.resume_movement(id, deadline - (hud_reference ? 90ms : 58ms))) stop.cancel(id);
        });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = true; sc.experimental_hud_model = hud_reference;
    TriggerConfig tc; tc.enabled = tc.require_stop = tc.allow_estimated_stop = true;
    tc.hold_virtual_key = 5; tc.fire_delay_ms = 0;
    tc.press_duration_ms = 200; tc.shot_interval_ms = 500; tc.max_observation_age_ms = 300;
    tc.random_timing_enabled = aim_random;
    mouse->physical(0, false);
    require(stop.start(sc) && trigger.start(tc), "换目标归还组合worker启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, true);
    // HUD保留历史积分；给最新A实际加速时间越过kBrakeStopMargin(0.08)，避免<14.5ms抢跑退入mask_only。
    if (hud_reference) std::this_thread::sleep_for(60ms);
    std::uint64_t sequence = 0;
    AimTargetPublisher aim_target;
    auto publish = [&](bool changed) {
        auto observation = fresh_observation(++sequence);
        // 同一准星内大幅缩小的新框与旧框IoU仅0.25，必须取得新的候选编号。
        if (changed) observation->detections[0] = {40, 40, 60, 60, .9f, 0};
        if (aim_random) aim_target.publish(stop, trigger, observation);
        else {
            stop.publish_tracking_target(Clock::now() + 300ms);
            stop.publish_target(Clock::now() + 300ms);
            trigger.publish(observation);
        }
    };
    TriggerSnapshot first;
    until([&] {
        publish(false);
        const auto firing = trigger.firing_signal();
        const auto current = trigger.snapshot();
        if (!firing.confirmed_down || current.command_id != firing.id || !current.estimated_stop_request_id) return false;
        first = current; return true;
    }, 1200ms);
    const auto cleanups_before = mouse->cleanups.load();
    mouse->hold_up_ack = true;
    until([&] { publish(true); return mouse->up_waiting.load(); });
    std::this_thread::sleep_for(15ms);
    const bool retained_before_ack = mouse->cleanups == cleanups_before && mouse->downs == 1 &&
        !mouse->released() && !mouse->cleanup_during_shot.load();
    mouse->hold_up_ack = false;
    require(retained_before_ack, "换目标的UP ACK未到前禁止归还键盘或发下一次DOWN");
    until([&] {
        publish(true);
        return mouse->cleanups > cleanups_before && mouse->released() && stop.estimated_completion_id() == 0;
    }, 250ms);
    require(!stop.snapshot().recovery_pending, "换目标归还后持续许可不得要求松键重按");
    TriggerSnapshot second;
    until([&] {
        publish(true);
        const auto firing = trigger.firing_signal();
        const auto current = trigger.snapshot();
        if (!firing.confirmed_down || current.command_id != firing.id || current.command_id == first.command_id) return false;
        second = current; return true;
    }, 1200ms);
    const auto keys = mouse->keyboard_commands();
    const auto log = trigger.execution_log();
    // 第二发按原点射时长完成UP后再结束fixture，避免把另一个松许可键清理场景混入本回归。
    until([&] { publish(true); return mouse->ups >= 2 && !trigger.snapshot().button_may_be_down; });
    mouse->allow(false);
    trigger.stop(); stop.stop();
    const auto up = std::find_if(log.events.begin(), log.events.end(), [](const auto& event) {
        return event.backend_called && event.button_action == TriggerButtonAction::UP;
    });
    const auto down = std::find_if(log.events.begin(), log.events.end(), [&](const auto& event) {
        return event.backend_called && event.button_action == TriggerButtonAction::DOWN &&
            event.snapshot.command_id == second.command_id;
    });
    require(up != log.events.end() && up->snapshot.reason == TriggerReason::TARGET_CHANGED &&
        up->receipt_status == TriggerReceiptStatus::ACKNOWLEDGED, "必须由换目标触发首发UP，不能靠正常点射到期通过");
    require(second.candidate_id != first.candidate_id && second.estimated_stop_request_id != 0 &&
        second.estimated_stop_request_id != first.estimated_stop_request_id && !second.stop_not_needed,
        "新目标点射必须使用新急停编号，不复用旧资格或原地绕过");
    require(keys.size() == 6 && keys[3].mask == 0 && keys[4].mask == 8 && keys[5].mask == 0 &&
        keys[3].submitted >= up->protocol_ack_received_at, "UP确认归还后第二发须重新zero到D到zero完整制动");
    require(keys[5].submitted >= keys[4].acknowledged + (hud_reference ? 0ms : 40ms) &&
        down != log.events.end() && down->call_started_at >= keys[5].acknowledged + 18ms,
        "第二发必须等待本轮反向释放ACK及18ms资格等待");
    require(!mouse->cleanup_during_shot && mouse->moves == 0, "归还始终位于LEFT清债之后，且不得发送鼠标位移");
    std::cout << (hud_reference ? "HUD" : "H40") << "：换目标UP确认归还与新制动组合证据通过\n";
}
void weapon_change_during_admission(bool hud_reference) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; }, [&] {
        // 精确置于请求分配后、发送前复核；模拟同一可信GSI会话在准入快照后换武器。
        const bool changed = next_id.load() != 0;
        return AutoStopWeaponContext{true, true, changed ? 2u : 1u,
            changed ? "deagle" : "ak47", 1, true};
    });
    AutoStopConfig config{true, 5};
    config.cycle_enabled = true; config.experimental_hud_model = hud_reference;
    mouse->physical(0, false);
    require(stop.start(config), "准入窗口武器切换启动");
    until([&] { return mouse->drained(); });
    mouse->physical(2, true);
    const auto deadline = Clock::now() + 1200ms;
    while (Clock::now() < deadline && stop.estimated_completion_id() == 0) {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        std::this_thread::sleep_for(1ms);
    }
    const auto completion = stop.estimated_completion_id();
    const auto state = stop.snapshot();
    stop.stop();
    require(completion > 1 && state.requests >= 2 && state.canceled >= 1 && !state.recovery_pending,
        "发送前普通武器变化须撤销旧准入并允许持续持键的新请求");
    require(mouse->released(), "准入窗口测试结束归还键盘");
}
void aim_random_release_lifecycle(bool lose_target, bool emergency) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    std::atomic<bool> armed{true};
    AutoStopWorker stop(mouse, arbiter, [&] { return armed.load(); }, [&] { return ++next_id; }, [] { return true; });
    TriggerWorker trigger(mouse, arbiter, [&] { return armed.load(); }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); }, {},
        [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime deadline) {
            if (!stop.resume_movement(id, deadline - 90ms)) stop.cancel(id);
        });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = sc.experimental_hud_model = true;
    TriggerConfig tc; tc.enabled = tc.require_stop = tc.allow_estimated_stop = true;
    tc.random_timing_enabled = true; tc.hold_virtual_key = 5;
    tc.press_duration_ms = 200; tc.shot_interval_ms = 500; tc.max_observation_age_ms = 300;
    mouse->physical(0, false);
    require(stop.start(sc) && trigger.start(tc), "Aim随机HUD组合启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, true);
    AimTargetPublisher publisher;
    std::uint64_t sequence = 0;
    auto publish = [&](bool visible, bool changed = false) {
        auto observation = fresh_observation(++sequence);
        if (!visible) observation->detections.clear();
        else if (changed) observation->detections[0] = {40, 40, 60, 60, .9f, 0};
        publisher.publish(stop, trigger, observation);
    };
    TriggerSnapshot first;
    until([&] {
        publish(true);
        const auto firing = trigger.firing_signal(); first = trigger.snapshot();
        return firing.confirmed_down && first.command_id == firing.id && first.estimated_stop_request_id != 0;
    }, 1500ms);
    require(first.sampled_release_interval_ms >= 120 && first.sampled_release_interval_ms <= 180,
        "组合必须实际启用随机时序并锁存本发松开间隔");
    const auto previous_stop = first.estimated_stop_request_id;
    const auto cleanups_before = mouse->cleanups.load();
    mouse->hold_up_ack = true;
    if (emergency) armed = false; // 与Runtime End撤销公共许可的worker边界一致，不代按实体键。
    else if (!lose_target) mouse->allow(false);
    until([&] { publish(!lose_target); return mouse->up_waiting.load(); });
    std::this_thread::sleep_for(15ms);
    const bool retained_before_ack = mouse->cleanups == cleanups_before &&
        !mouse->cleanup_during_shot.load();
    mouse->hold_up_ack = false;
    require(retained_before_ack, "丢目标、松键或End的UP ACK未到前禁止归还方向");
    until([&] {
        publish(!lose_target);
        return mouse->released() && !trigger.snapshot().button_may_be_down && stop.estimated_completion_id() == 0;
    });
    require(!mouse->cleanup_during_shot, "丢目标、松键或End撤销必须先确认UP再归还方向");
    const auto downs = mouse->downs.load();
    const auto requests = stop.snapshot().requests;
    // 超过500ms武器间隔、最大随机等待及一次HUD制动预算，避免尚未到下一发时间造成假绿。
    const auto blocked_until = Clock::now() + 800ms;
    while (Clock::now() < blocked_until) {
        publish(!lose_target);
        require(mouse->downs == downs && mouse->released() && stop.snapshot().requests == requests,
            "撤销条件持续存在时不得重用旧资格或再次接管");
        std::this_thread::sleep_for(1ms);
    }
    if (lose_target && !emergency) {
        TriggerSnapshot second;
        until([&] {
            publish(true, true);
            const auto firing = trigger.firing_signal(); second = trigger.snapshot();
            return firing.confirmed_down && second.command_id == firing.id && second.estimated_stop_request_id != 0 &&
                second.estimated_stop_request_id != previous_stop;
        }, 1500ms);
        require(!stop.snapshot().recovery_pending, "丢目标后持键恢复必须绑定新制动且不要求人工重按");
    }
    trigger.stop(); stop.stop();
    require(mouse->released() && !mouse->cleanup_during_shot, "组合结束无按钮或键盘债务");
}
void stationary_owner_does_not_interrupt_shot() {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); }, {},
        [&] { return stop.estimated_completion_id(); }, {}, {},
        [&](const InputSnapshot& input) { return stop.idle_for_trigger(input); });
    TriggerConfig config;
    config.enabled = config.require_stop = config.allow_estimated_stop = true;
    config.hold_virtual_key = 5; config.fire_delay_ms = 0;
    config.press_duration_ms = 150; config.shot_interval_ms = 500; config.max_observation_age_ms = 500;
    mouse->physical(0, false);
    require(stop.start(AutoStopConfig{true, 5}) && trigger.start(config), "原地双worker启动");
    until([&] { return trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(0, true);
    std::uint64_t sequence = 0;
    until([&] { trigger.publish(fresh_observation(++sequence)); return trigger.firing_signal().confirmed_down; });
    const auto until_hold = Clock::now() + 100ms;
    while (Clock::now() < until_hold) {
        mouse->physical(0, true);
        trigger.publish(fresh_observation(++sequence));
        require(mouse->ups == 0, "owner轮询或重复零报告不得撤销健康原地射击");
        std::this_thread::sleep_for(1ms);
    }
    until([&] { return mouse->ups == 1; });
    const auto log = trigger.execution_log();
    const bool unexpected_up = std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
        return event.button_action == TriggerButtonAction::UP && event.backend_called &&
            event.snapshot.reason != TriggerReason::RELEASED;
    });
    if (unexpected_up) {
        std::cerr << "stationary完整事件 dropped=" << log.dropped_count << '\n';
        for (const auto& event : log.events)
            std::cerr << "event=" << event.sequence << " action=" << static_cast<int>(event.button_action)
                << " reason=" << TriggerReasonName(event.snapshot.reason) << " backend=" << event.backend_called
                << " source_ns=" << ns(event.source_observed_at) << " planned_ns=" << ns(event.planned_at)
                << " observed_ns=" << ns(event.observed_at) << '\n';
    }
    for (const auto& event : log.events)
        if (event.button_action == TriggerButtonAction::UP && event.backend_called) {
            if (event.snapshot.reason != TriggerReason::RELEASED)
                std::cerr << "stationary UP reason=" << TriggerReasonName(event.snapshot.reason)
                    << " planned_ns=" << ns(event.planned_at) << " observed_ns=" << ns(event.observed_at)
                    << " stop_not_needed=" << event.snapshot.stop_not_needed << '\n';
            require(event.snapshot.reason == TriggerReason::RELEASED, "原地点射仅正常结束，不因假停稳失效提前抬键");
        }
    require(stop.snapshot().requests == 0, "原地无需制造急停请求");
    trigger.stop(); stop.stop();
}
// 两个生产worker共享Runtime来源适配器；停在适配返回与owner提交之间。
void source_session_interleaving(bool same_session_break = false) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> session{1}, next_id{0};
    std::atomic<std::uint64_t> source_epoch{0};
    thread_local bool sampled_new_source = false;
    auto read = runtime::detail::auto_stop_source_reader([&] {
        source_context::SourceContextSnapshot result{true, true, session.load(), 1, 0};
        result.control_safety_epoch = source_epoch.load();
        sampled_new_source = result.session_id == 2 || result.control_safety_epoch != 0;
        return result;
    });
    std::mutex owner_mutex;
    std::thread::id stop_owner;
    std::atomic<bool> gate_armed{false}, gate_entered{false}, gate_release{false}, gate_timed_out{false};
    auto source = [&] {
        const auto result = read();
        bool owner = false;
        { std::lock_guard lock(owner_mutex);
          if (stop_owner == std::thread::id{}) stop_owner = std::this_thread::get_id();
          owner = stop_owner == std::this_thread::get_id(); }
        if (owner && sampled_new_source && gate_armed.exchange(false)) {
            gate_entered.store(true);
            const auto deadline = Clock::now() + 1500ms;
            while (!gate_release.load() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
            if (!gate_release.load()) gate_timed_out.store(true);
        }
        return result;
    };
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, source,
        [] { return AutoStopWeaponContext{}; });
    std::atomic<std::uint64_t> during_gate{0};
    std::atomic<std::uint64_t> trigger_completion{0};
    std::atomic<unsigned> samples{0};
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); },
        [] { return TriggerContext{}; }, [&] {
            const auto result = stop.estimated_completion_id();
            trigger_completion.store(result);
            if (gate_entered.load() && !gate_release.load()) { during_gate.store(result); ++samples; }
            return result;
        });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = true; sc.counter_hold_ms = 10; sc.shot_after_release_ms = 0;
    TriggerConfig tc; tc.enabled = true; tc.hold_virtual_key = 5;
    tc.require_stop = tc.allow_estimated_stop = true;
    mouse->physical(0, false);
    require(stop.start(sc), "来源交错AutoStop启动");
    until([&] { return mouse->drained() && stop.snapshot().source_focused && !stop.snapshot().recovery_pending; });
    require(trigger.start(tc), "来源交错Trigger启动");
    mouse->physical(2, true);
    std::uint64_t old_id = 0;
    until([&] {
        stop.publish_tracking_target(Clock::now() + 500ms); stop.publish_target(Clock::now() + 500ms);
        old_id = stop.estimated_completion_id(); return old_id != 0;
    });
    until([&] { return trigger_completion.load() == old_id; });
    gate_armed.store(true);
    if (same_session_break) source_epoch.store(1); else session.store(2);
    until([&] { return gate_entered.load(); });
    until([&] { return samples.load() != 0; });
    const auto leaked = during_gate.load();
    gate_release.store(true);
    mouse->physical(0, false);
    until([&] { return !stop.snapshot().recovery_pending && mouse->released(); });
    mouse->physical(2, true);
    std::uint64_t new_id = 0;
    until([&] {
        stop.publish_tracking_target(Clock::now() + 500ms); stop.publish_target(Clock::now() + 500ms);
        new_id = stop.estimated_completion_id(); return new_id != 0 && new_id != old_id;
    });
    trigger.stop(); stop.stop();
    std::cout << "source_session old_id=" << old_id << " concurrent_id=" << leaked
              << " new_id=" << new_id << " same_session_break=" << same_session_break
              << " samples=" << samples.load() << " button_down=" << mouse->downs.load() << '\n';
    require(leaked == 0, "来源换代的并发Trigger读取不得取得旧会话急停完成资格");
    require(!gate_timed_out, "来源交错必须在屏障仍持有时完成验证，超时释放不能作为通过证据");
    require(mouse->downs == 0 && mouse->released(), "纯记录设备最终归还且无按钮输出");
}
// 实际双worker：换目标已决定UP，来源在UP后端返回之前换代。
void source_change_during_up(bool new_session, bool unknown_receipt) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0}, session{1}, source_epoch{0};
    std::atomic<unsigned> resume_calls{0};
    auto source = runtime::detail::auto_stop_source_reader([&] {
        source_context::SourceContextSnapshot value{true, true, session.load(), 1, 0};
        value.control_safety_epoch = source_epoch.load();
        return value;
    });
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, source,
        [] { return AutoStopWeaponContext{}; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); },
        [&] { TriggerContext value; value.source_context_epoch = source_epoch.load(); return value; },
        [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime deadline) {
            ++resume_calls;
            if (!stop.resume_movement(id, deadline - 58ms)) stop.cancel(id);
        });
    AutoStopConfig sc{true, 5}; sc.cycle_enabled = true;
    TriggerConfig tc; tc.enabled = tc.require_stop = tc.allow_estimated_stop = true;
    tc.hold_virtual_key = 5; tc.fire_delay_ms = 0;
    tc.press_duration_ms = 200; tc.shot_interval_ms = 500; tc.max_observation_age_ms = 300;
    mouse->physical(0, false);
    require(stop.start(sc) && trigger.start(tc), "源变化UP组合启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, true);
    std::uint64_t sequence = 0;
    auto publish = [&](bool changed) {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        auto observation = fresh_observation(++sequence);
        if (changed) observation->detections[0] = {40, 40, 60, 60, .9f, 0};
        trigger.publish(std::move(observation));
    };
    until([&] { publish(false); return trigger.firing_signal().confirmed_down; }, 1200ms);
    const auto old_id = stop.estimated_completion_id();
    require(old_id != 0, "首次DOWN须有本轮急停资格");
    const auto cleanups = mouse->cleanups.load();
    mouse->hold_up_ack = true;
    until([&] { publish(true); return mouse->up_waiting.load(); }, 1200ms);
    source_epoch = 1;
    if (new_session) session = 2;
    require(stop.estimated_completion_id() == 0, "UP在途来源换代须立即撤销旧资格");
    require(mouse->cleanups == cleanups && resume_calls == 0 && !mouse->released(),
        "UP尚未返回不得提前归还方向");
    mouse->unknown_up = unknown_receipt;
    mouse->hold_up_ack = false;
    until([&] {
        return unknown_receipt ? trigger.snapshot().faulted && mouse->ups >= 3
            : mouse->released() && !trigger.snapshot().button_may_be_down;
    }, 1200ms);
    require(!mouse->up_wait_expired, "屏障超时释放不能作为组合通过证据");
    const auto events = trigger.execution_log();
    const auto up = std::find_if(events.events.begin(), events.events.end(), [](const auto& e) {
        return e.backend_called && e.button_action == TriggerButtonAction::UP;
    });
    require(up != events.events.end() && up->snapshot.reason == TriggerReason::TARGET_CHANGED,
        "必须由换目标触发UP，不能靠点射自然到期通过");
    require(up->receipt_status == (unknown_receipt ? TriggerReceiptStatus::UNKNOWN : TriggerReceiptStatus::ACKNOWLEDGED),
        "UP实际回执分类丢失");
    require(resume_calls == 0 && mouse->downs == 1 && stop.estimated_completion_id() == 0,
        "旧源UP结果不得恢复方向或产生第二发");
    if (unknown_receipt) {
        require(trigger.snapshot().button_may_be_down && mouse->button_fault &&
            !arbiter->try_enter_aim().owns_lock(), "未知UP必须保留按钮债务并阻断共享输出");
        trigger.stop(); stop.stop();
        require(trigger.snapshot().button_may_be_down && mouse->button_fault &&
            !trigger.start(tc) && !stop.start(sc), "未知债务不能被停止重启洗掉");
        // 仅释放内存替身；不把测试收尾写成worker已经清债。
        mouse->unknown_up = false; mouse->set_left_button(false);
    } else {
        const auto stopped_state = stop.snapshot();
        std::cout << "源UP后状态=" << static_cast<int>(stopped_state.status)
            << " recovery=" << stopped_state.recovery_pending << " canceled=" << stopped_state.canceled
            << " focus=" << stopped_state.source_focused << " target=" << stopped_state.target_available << '\n';
        // AutoStop清债后允许自动重核新请求；Trigger的开火保持许可仍须重新松按。
        until([&] { return trigger.snapshot().reason == TriggerReason::WAIT_RELEASE; });
        require(mouse->downs == 1 && resume_calls == 0, "旧开火保持许可不得自动恢复");
        mouse->physical(0, false);
        until([&] { return !stop.snapshot().recovery_pending && trigger.snapshot().reason == TriggerReason::RELEASED; });
        mouse->physical(2, true);
        until([&] { publish(false); return mouse->downs == 2 && trigger.firing_signal().confirmed_down; }, 1200ms);
        const auto new_id = stop.estimated_completion_id();
        require(new_id != 0 && new_id != old_id, "新松按须使用新的非零急停编号");
        mouse->allow(false); trigger.stop(); stop.stop();
        require(mouse->released() && !mouse->cleanup_during_shot, "已知UP恢复结束须有序归还");
    }
    require(mouse->moves == 0, "组合测试不得发鼠标位移");
    std::cout << "源变化UP new_session=" << new_session << " unknown=" << unknown_receipt
        << " old_id=" << old_id << " resume_calls=" << resume_calls.load() << '\n';
}
// 同一来源在第二发持键时失焦。停止发布，确保释放不依赖下一帧。
void corrected_cycle_focus_release() {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> id{0};
    std::atomic<unsigned> resumes{0};
    std::atomic<bool> focused{true};
    auto source = runtime::detail::auto_stop_source_reader([&] {
        return source_context::SourceContextSnapshot{true, focused.load(), 1, 1, 0};
    });
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++id; }, source,
        [] { return AutoStopWeaponContext{}; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [&] { return focused.load(); }, [&] { return ++id; },
        [&](auto n) { return stop.request(n); }, [&](auto n) { stop.cancel(n); },
        [] {
            TriggerContext result{1, true, true};
            result.timing_required = result.timing_valid = result.session_trusted = true;
            result.shot_hold_ms = 180; // 留出触发失焦的窗口，独立于三枪间隔测量。
            result.fire_interval_ms = 550;
            result.timing_catalog_revision = 1;
            result.timing_weapon_id = "ak47";
            result.trust_generation = 7;
            result.weapon_class = weapon::WeaponClass::RIFLE;
            return result;
        }, [&] { return stop.estimated_completion_id(); },
        [&](auto n, TriggerTime next) {
            ++resumes;
            if (!stop.resume_cycle_movement(n, next)) stop.cancel(n);
        });
    AutoStopConfig sc{true, 5};
    sc.cycle_enabled = sc.corrected_cycle_timing = sc.use_counterpulse_timing = true;
    sc.cycle_timing = {150, 52, 22, 180, 52, 22, 50};
    sc.counter_hold_ms = 12;
    sc.shot_after_release_ms = 4;
    TriggerConfig tc;
    tc.enabled = tc.require_stop = tc.allow_estimated_stop = tc.cycle_resume_each_shot = true;
    tc.hold_virtual_key = 5;
    tc.fire_delay_ms = 0;
    tc.max_observation_age_ms = 300;
    stop.set_diagnostics_enabled(true);
    mouse->physical(0, false);
    require(stop.start(sc) && trigger.start(tc), "纠正循环失焦组合启动失败");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, false);
    until([&] { return mouse->drained(); });
    std::this_thread::sleep_for(100ms);
    mouse->allow(true);
    std::uint64_t seq = 0;
    until([&] {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        trigger.publish(fresh_observation(++seq));
        return mouse->downs == 2 && trigger.firing_signal().confirmed_down;
    }, 2s);
    const auto request = stop.estimated_completion_id();
    require(request && resumes == 1 && stop.snapshot().cycle_count == 1, "失焦前须已归还并重新制动");
    const auto cleaned = mouse->cleanups.load();
    mouse->hold_up_ack = true;
    focused = false;
    until([&] { return mouse->up_waiting.load() && !stop.snapshot().source_focused; });
    const bool retained = !stop.estimated_completion_id() && mouse->cleanups == cleaned && !mouse->released();
    mouse->hold_up_ack = false;
    until([&] { return mouse->released() && !trigger.snapshot().button_may_be_down; });
    trigger.stop();
    stop.stop();
    require(retained && !mouse->up_wait_expired && !mouse->cleanup_during_shot,
        "失焦须撤销资格且先确认左键抬起再归还方向");
    const auto buttons = trigger.execution_log();
    const auto keys = stop.execution_log();
    const auto up = std::find_if(buttons.events.begin(), buttons.events.end(), [](const auto& event) {
        return event.backend_called && event.button_action == TriggerButtonAction::UP &&
            !event.permit_focused && event.receipt_status == TriggerReceiptStatus::ACKNOWLEDGED;
    });
    require(up != buttons.events.end() && up->protocol_ack_received_at >= up->call_started_at &&
        !buttons.dropped_count && !keys.dropped_count, "必须捕获失焦期间的真实工作线程抬键回执");
    // 执行前采到的失焦也可能晚于自然到期决策。只接受控制器明确因焦点撤销的抬键。
    require(up->snapshot.reason == TriggerReason::PERMISSION &&
        up->snapshot.permission_block == TriggerPermissionBlock::NOT_FOCUSED,
        "抬键必须由失焦触发，不能用保持到期、目标过期或其他许可撤销替代");
    const auto cleanup = std::find_if(keys.events.begin(), keys.events.end(), [&](const auto& event) {
        return event.request_id == request && event.kind == AutoStopExecutionKind::BACKEND_RESULT &&
            event.backend_action == AutoStopBackendAction::CLEANUP;
    });
    require(cleanup != keys.events.end() && cleanup->receipt == KeyboardDisposition::ACKNOWLEDGED &&
        cleanup->call_started_ns >= ns(up->backend_completed_at) &&
        cleanup->protocol_ack_received_ns >= cleanup->call_started_ns && !stop.snapshot().cleanup_unknown &&
        mouse->downs == 2 && mouse->ups == 2 && resumes == 1 && !arbiter->output_faulted(),
        "失焦后的键盘清理须晚于抬键确认，不得再次归还或开火");
    std::cout << "纠正循环模拟失焦，抬键ACK到键盘清理调用ns="
              << cleanup->call_started_ns - ns(up->protocol_ack_received_at) << '\n';
}
void corrected_cycle_timing_integration(bool deagle, bool field_timing = false) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    std::atomic<unsigned> resume_calls{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; }, [] { return true; });
    std::function<void(std::uint64_t, TriggerTime)> resume = [&](std::uint64_t id, TriggerTime next_down) {
        if (!stop.resume_cycle_movement(id, next_down)) stop.cancel(id);
        else ++resume_calls;
    };
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); },
        [deagle, field_timing] {
            TriggerContext result{1, true, true};
            result.timing_required = result.timing_valid = true;
            result.shot_hold_ms = deagle ? 35 : 20;
            result.fire_interval_ms = field_timing ? 1060 : (deagle ? 800 : 140);
            result.timing_catalog_revision = 1;
            result.timing_weapon_id = deagle ? "deagle" : "ak47";
            result.trust_generation = 7;
            result.session_trusted = true;
            result.weapon_class = deagle ? weapon::WeaponClass::PISTOL : weapon::WeaponClass::RIFLE;
            return result;
        }, [&] { return stop.estimated_completion_id(); }, std::move(resume));
    AutoStopConfig stop_config{true, 5};
    stop_config.cycle_enabled = true;
    stop_config.experimental_hud_model = false;
    stop_config.use_counterpulse_timing = true;
    stop_config.counter_hold_ms = 12;
    stop_config.shot_after_release_ms = 4;
    stop_config.corrected_cycle_timing = true;
    stop_config.cycle_timing = {40, 20, 10, 25, 15, 8};
    if (deagle) stop_config.cycle_timing = {150, 45, 20, 150, 45, 20, 500};
    if (field_timing) stop_config.cycle_timing = {180, 55, 20, 192, 55, 20, 700};
    TriggerConfig trigger_config;
    trigger_config.enabled = true;
    trigger_config.hold_virtual_key = 5;
    trigger_config.fire_delay_ms = 0;
    trigger_config.require_stop = trigger_config.allow_estimated_stop = true;
    trigger_config.max_observation_age_ms = 300;
    trigger_config.cycle_resume_each_shot = true;
    mouse->physical(0, false);
    require(stop.start(stop_config) && trigger.start(trigger_config), "纠正时序循环组合启动失败");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    mouse->physical(2, false);
    until([&] { return mouse->drained(); });
    std::this_thread::sleep_for(100ms);
    mouse->allow(true);
    std::uint64_t sequence = 0;
    until([&] {
        stop.publish_tracking_target(Clock::now() + 300ms);
        stop.publish_target(Clock::now() + 300ms);
        trigger.publish(fresh_observation(++sequence));
        return mouse->downs >= 3;
    }, 3000ms);
    require(resume_calls.load() >= 2 && stop.snapshot().cycle_count >= 2,
        "纠正时序循环必须在每发UP后归还横移，不能复用同一站定保持");
    const auto keys = mouse->keyboard_commands();
    require(keys.size() >= 7 && keys[0].mask == 0 && keys[1].mask == 8 && keys[2].mask == 0 &&
        keys[3].mask == 8 && keys[4].mask == 0 && keys[5].mask == 8 && keys[6].mask == 0,
        "初始制动后每轮须再次输出反向→归零，方向由物理A映射为D反向");
    mouse->allow(false);
    until([&] { return mouse->released() && !trigger.snapshot().button_may_be_down; });
    trigger.stop(); stop.stop();
    const auto log = trigger.execution_log();
    std::vector<TriggerExecutionEvent> down_events;
    for (const auto& event : log.events)
        if (event.backend_called && event.receipt_status == TriggerReceiptStatus::ACKNOWLEDGED &&
            event.button_action == TriggerButtonAction::DOWN) down_events.push_back(event);
    require(down_events.size() >= 3, "组合测试应完成至少三次模拟点射");
    for (std::size_t i = 1; i < std::min<std::size_t>(down_events.size(), 3); ++i)
        require(down_events[i].call_started_at - down_events[i - 1].call_started_at >= (field_timing ? 1060ms : (deagle ? 800ms : 140ms)),
            "纠正循环仍须由点射资料间隔限制相邻DOWN，不能提前连发");
    require(mouse->released() && stop.estimated_completion_id() == 0, "停止须归还全部键盘与估计资格");
    std::cout << "纠正时序循环组合通过（未连接设备）\n";
}

void stationary_to_first_move(std::uint8_t direction) {
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> next_id{0};
    std::atomic<unsigned> resumes{0}, stationary{0};
    AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++next_id; },
        [] { return true; }, [] { return AutoStopWeaponContext{true, true, 1, "ak47", 7, true, true}; });
    TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++next_id; },
        [&](std::uint64_t id) { return stop.request(id); }, [&](std::uint64_t id) { stop.cancel(id); },
        [] {
            TriggerContext context{1, true, true, true, true, 25, 550, 1, "ak47", 7, true};
            context.weapon_class = weapon::WeaponClass::RIFLE;
            return context;
        }, [&] { return stop.estimated_completion_id(); },
        [&](std::uint64_t id, TriggerTime next) {
            ++resumes;
            if (!stop.resume_cycle_movement(id, next)) stop.cancel(id);
        }, {}, [&](const InputSnapshot& input) { return stop.idle_for_trigger(input); }, {},
        [&](TriggerTime up, TriggerTime next, const TriggerContext& shot) {
            stop.note_stationary_up(up, next, shot.timing_weapon_id, shot.trust_generation);
            ++stationary;
        });
    AutoStopConfig sc{true, 5};
    sc.cycle_enabled = sc.corrected_cycle_timing = true;
    sc.cycle_timing = {150, 52, 22, 180, 52, 22, 210};
    TriggerConfig tc;
    tc.enabled = tc.require_stop = tc.allow_estimated_stop = tc.cycle_resume_each_shot = true;
    tc.hold_virtual_key = 5; tc.fire_delay_ms = 0; tc.max_observation_age_ms = 300;
    mouse->physical(0, false);
    require(stop.start(sc) && trigger.start(tc), "站定首发组合启动");
    until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
    std::uint64_t seq = 0;
    auto publish = [&] {
        stop.publish_tracking_target(Clock::now() + 300ms); stop.publish_target(Clock::now() + 300ms);
        trigger.publish(fresh_observation(++seq));
    };
    mouse->physical(0, true);
    until([&] { publish(); return mouse->ups == 1 && !trigger.snapshot().button_may_be_down; });
    const auto end = Clock::now() + 215ms;
    while (Clock::now() < end) { publish(); std::this_thread::sleep_for(1ms); }
    require(stationary == 1 && !next_id && !resumes && !stop.estimated_completion_id() && mouse->keyboard_commands().empty(),
        "无方向首发不能伪造制动、方向或归还");
    if (!direction) {
        mouse->allow(false);
        until([&] { return trigger.snapshot().reason == TriggerReason::RELEASED; });
        mouse->physical(2, false);
        until([&] { publish(); return mouse->drained(); });
        require(!next_id && mouse->keyboard_commands().empty(), "松开后不能沿用原地首发");
    } else {
        const auto began = Clock::now();
        if (direction == 8) mouse->press_after_snapshot(direction);
        else mouse->physical(direction, true);
        until([&] { publish(); return mouse->downs >= 2 && trigger.firing_signal().confirmed_down; }, 1100ms);
        const auto keys = mouse->keyboard_commands();
        const auto sample = stop.snapshot();
        std::cout << "站定转向=" << unsigned(direction) << " 首段=" << sample.cycle_move_ms
            << " 键盘序列(相对按下ns)";
        for (const auto& k : keys) std::cout << " " << unsigned(k.mask) << "@" << ns(k.submitted) - ns(began);
        std::cout << '\n';
        require(direction != 8 || mouse->stale_delivered, "D向必须命中快照和事件错位窗口");
        require(keys.size() == 2 && keys[0].mask == (direction == 2 ? 8 : 2) &&
            keys[0].submitted >= began + 150ms && keys[1].mask == 0 &&
            keys[1].submitted >= keys[0].acknowledged + 52ms && sample.cycle_move_ms == 150,
            "真实方向到达后须按首段横移再反向归零");
        std::vector<TriggerExecutionEvent> shots;
        for (const auto& e : trigger.execution_log().events)
            if (e.backend_called && e.button_action == TriggerButtonAction::DOWN &&
                e.receipt_status == TriggerReceiptStatus::ACKNOWLEDGED) shots.push_back(e);
        require(shots.size() == 2 && shots[0].snapshot.stop_not_needed &&
            shots[0].snapshot.estimated_stop_request_id == 0 && !shots[1].snapshot.stop_not_needed &&
            shots[1].snapshot.estimated_stop_request_id != 0 &&
            shots[1].call_started_at >= shots[0].call_started_at + 550ms &&
            shots[1].call_started_at >= keys[1].acknowledged + 22ms,
            "站定后第二发必须绑定新资格且满足间隔及归零等待");
        mouse->allow(false);
    }
    trigger.stop(); stop.stop();
    require(mouse->released() && !mouse->cleanup_during_shot && mouse->downs == mouse->ups,
        "站定转横移须按顺序释放键鼠");
}

// 从候选文件走生产资料解析与上下文适配，仅使用测试后端，时差只作本机调度诊断。
void check_cycle_catalog(const char* path, bool sparse) {
    auto_stop_cycle::Catalog catalog;
    std::string error;
    if (!auto_stop_cycle::load(path, catalog, error)) throw std::runtime_error(error);
    const auto timing = weapon::default_timing_catalog();
    const auto intervals = weapon::default_fire_interval_catalog();
    require(!catalog.profiles.empty(), "循环资料不能为空");
    std::size_t first_passed = 0, later_passed = 0;
    for (const auto& entry : catalog.profiles) for (const int direction : {2, 8}) {
        auto mouse = std::make_shared<FakeMouse>();
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<std::uint64_t> id{0};
        weapon::WeaponSnapshot weapon;
        weapon.valid = weapon.identity_match = weapon.player_playing = true;
        weapon.player_health = 100;
        weapon.status = weapon::Status::READY;
        weapon.canonical_id = entry.canonical_id;
        weapon.weapon_class = weapon::weapon_class_of(entry.canonical_id);
        weapon.state = weapon::WeaponState::ACTIVE;
        weapon.ammo_clip = 7;
        weapon.source_epoch = 11;
        weapon.control_safety_epoch = 7;
        weapon.received_at = Clock::now();
        weapon.valid_until = weapon.received_at + 12s;
        const auto stop_context = runtime::detail::auto_stop_weapon_context(
            weapon, true, &timing, Clock::now(), &catalog);
        runtime::detail::TriggerWeaponContext adapter;
        const auto shot = adapter.update(weapon, timing, Clock::now(), &intervals, &catalog);
        require(stop_context.valid && stop_context.stop_required && stop_context.cycle_timing_a_valid &&
            stop_context.cycle_timing_d_valid && shot.timing_valid && shot.session_trusted &&
            shot.shot_hold_ms == entry.shot_hold_ms && shot.fire_interval_ms == entry.fire_interval_ms,
            "候选必须包含可用武器、双向时序、点射保持及间隔");
        const auto profile = direction == 2 ? stop_context.cycle_timing_a : stop_context.cycle_timing_d;
        AutoStopWorker stop(mouse, arbiter, [] { return true; }, [&] { return ++id; },
            [] { return true; }, [&] { return stop_context; });
        std::atomic<std::int64_t> first_up{0};
        std::atomic<unsigned> resumes{0};
        TriggerWorker trigger(mouse, arbiter, [] { return true; }, [] { return true; }, [&] { return ++id; },
            [&](auto n) { return stop.request(n); }, [&](auto n) { stop.cancel(n); }, [&] { return shot; },
            [&] { return stop.estimated_completion_id(); }, [&](auto n, TriggerTime next) {
                if (stop.resume_cycle_movement(n, next)) ++resumes;
                else stop.cancel(n);
            }, {}, [&](const InputSnapshot& input) { return stop.idle_for_trigger(input); }, {},
            [&](TriggerTime up, TriggerTime next, const TriggerContext& context) {
                stop.note_stationary_up(up, next, context.timing_weapon_id, context.trust_generation);
                first_up = ns(up);
            });
        AutoStopConfig sc{true, 5};
        sc.cycle_enabled = sc.corrected_cycle_timing = sc.use_counterpulse_timing = true;
        sc.experimental_hud_model = true;
        sc.cycle_timing = profile;
        TriggerConfig tc;
        tc.enabled = tc.require_stop = tc.allow_estimated_stop = tc.cycle_resume_each_shot = true;
        tc.hold_virtual_key = 5; tc.max_observation_age_ms = 300; tc.fire_delay_ms = 0;
        mouse->physical(0, false);
        require(stop.start(sc) && trigger.start(tc), "候选模拟启动失败");
        until([&] { return mouse->drained() && trigger.snapshot().reason == TriggerReason::RELEASED; });
        std::uint64_t seq = 0;
        Clock::time_point next_publish{};
        const auto publish = [&] {
            // 低频对照只限制观测发布，输入、停止与超时检查仍按原循环执行。
            if (sparse) {
                const auto now = Clock::now();
                if (now < next_publish) return;
                next_publish = now + 16667us;
            }
            stop.publish_tracking_target(Clock::now() + 300ms);
            stop.publish_target(Clock::now() + 300ms);
            trigger.publish(fresh_observation(++seq));
        };
        mouse->physical(0, true);
        until([&] { publish(); return first_up.load() > 0; });
        const auto edge = first_up.load() + (profile.recovery_wait_ms + 5LL) * 1000000;
        until([&] { publish(); return ns(Clock::now()) >= edge; }, 1500ms);
        require(!id && mouse->keyboard_commands().empty() && mouse->downs == 1, "站定首发不得产生方向");
        const auto start = Clock::now();
        mouse->physical(static_cast<std::uint8_t>(direction), true);
        until([&] { publish(); return mouse->downs >= 4 && trigger.firing_signal().confirmed_down; }, 8s);
        mouse->allow(false);
        until([&] { return mouse->released() && !trigger.snapshot().button_may_be_down; });
        trigger.stop(); stop.stop();
        const auto keys = mouse->keyboard_commands();
        std::vector<TriggerExecutionEvent> shots;
        for (const auto& event : trigger.execution_log().events)
            if (event.backend_called && event.button_action == TriggerButtonAction::DOWN &&
                event.receipt_status == TriggerReceiptStatus::ACKNOWLEDGED) shots.push_back(event);
        std::cout << std::setprecision(10) << entry.canonical_id << (direction == 2 ? " A" : " D") << " T=" << shot.fire_interval_ms
            << " 键盘报告=" << keys.size() << " 归还=" << resumes << " 模拟提交间隔ms";
        const auto interval = std::chrono::milliseconds(shot.fire_interval_ms);
        for (std::size_t j = 1; j < shots.size(); ++j) {
            const auto elapsed = shots[j].call_started_at - shots[j-1].call_started_at;
            std::cout << " " << std::chrono::duration<double, std::milli>(elapsed).count();
            // 仍执行下面更严格的生产间隔下界。上限在六组均输出后统一断言。
            if (j == 1) first_passed += (elapsed >= interval && elapsed <= interval + 35ms);
            else later_passed += (elapsed >= interval && elapsed <= interval + 10ms);
        }
        std::cout << '\n';
        require(keys.size() == 6 && shots.size() == 4 && resumes == 2 && mouse->downs == mouse->ups &&
            mouse->released() && !mouse->cleanup_during_shot && !stop.snapshot().cleanup_unknown &&
            shots[0].snapshot.stop_not_needed && !shots[0].snapshot.estimated_stop_request_id &&
            keys[0].submitted >= start + std::chrono::milliseconds(profile.first_move_ms),
            "候选须从站定完成四发、两次归还、三次制动和最后清理");
        for (std::size_t j = 1; j < shots.size(); ++j) {
            const auto& reverse = keys[2*j-2];
            const auto& zero = keys[2*j-1];
            require(reverse.mask == (direction == 2 ? 8 : 2) && zero.mask == 0 &&
                zero.submitted >= reverse.acknowledged + std::chrono::milliseconds(
                    j == 1 ? profile.first_counter_ms : profile.cycle_counter_ms) &&
                shots[j].call_started_at >= zero.acknowledged + std::chrono::milliseconds(
                    j == 1 ? profile.first_delay_ms : profile.cycle_delay_ms) &&
                shots[j].snapshot.estimated_stop_request_id > shots[j-1].snapshot.estimated_stop_request_id &&
                !shots[j].snapshot.stop_not_needed &&
                shots[j].call_started_at >= shots[j-1].call_started_at + std::chrono::milliseconds(shot.fire_interval_ms),
                "每发须重新制动，完成方向归零、等待和最小间隔");
        }
    }
    const auto groups = catalog.profiles.size() * 2;
    std::cout << "模拟时间窗 首间隔=" << first_passed << "/" << groups
              << " 后续=" << later_passed << "/" << groups * 2 << '\n';
    require(first_passed == groups && later_passed == groups * 2, "模拟提交间隔超出候选时间窗");
}
void accurate_fire_interval_context() {
    const auto timing = weapon::default_timing_catalog();
    const auto intervals = weapon::default_fire_interval_catalog();
    auto make_weapon = [](const char* id) {
        const auto now = weapon::Clock::now();
        weapon::WeaponSnapshot snapshot;
        snapshot.valid = snapshot.identity_match = snapshot.player_playing = true;
        snapshot.player_health = 100;
        snapshot.status = weapon::Status::READY;
        snapshot.canonical_id = id;
        snapshot.raw_name = std::string("weapon_") + id;
        snapshot.weapon_class = weapon::weapon_class_of(id);
        snapshot.state = weapon::WeaponState::ACTIVE;
        snapshot.ammo_clip = 30;
        snapshot.source_epoch = 11;
        snapshot.control_safety_epoch = 7;
        snapshot.received_at = now;
        snapshot.valid_until = now + std::chrono::seconds(1);
        return snapshot;
    };
    runtime::detail::TriggerWeaponContext adapter;
    auto ak = make_weapon("ak47");
    auto context = adapter.update(ak, timing, TriggerClock::now(), &intervals);
    require(context.timing_valid && context.shot_hold_ms == 60 && context.fire_interval_ms == 300,
        "AK-47点射上下文须采用实测300ms准确单点间隔");
    ak.canonical_id = "m4a4"; ++ak.source_epoch;
    context = adapter.update(ak, timing, TriggerClock::now(), &intervals);
    require(context.timing_valid && context.fire_interval_ms == 260,
        "M4A4点射上下文须采用实测260ms准确单点间隔而非旧300ms");
    ak.canonical_id = "galil"; ++ak.source_epoch;
    context = adapter.update(ak, timing, TriggerClock::now(), &intervals);
    require(context.timing_valid && context.fire_interval_ms == 280,
        "Galil点射上下文须采用实测280ms准确单点间隔");
    ak.canonical_id = "awp"; ++ak.source_epoch;
    context = adapter.update(ak, timing, TriggerClock::now(), &intervals);
    require(context.timing_valid && context.fire_interval_ms == 1500,
        "未实测发弹周期武器须回退共享点射资料(1500ms)而不臆造间隔");

    auto_stop_cycle::Catalog catalog;
    auto_stop_cycle::WeaponEntry entry;
    entry.canonical_id = "ak47";
    entry.a = {150, 46, 18, 170, 45, 18};
    entry.d = {150, 46, 18, 170, 45, 18};
    entry.has_a = entry.has_d = true;
    catalog.profiles.push_back(entry);
    auto ak2 = make_weapon("ak47");
    catalog.profiles.front().shot_hold_ms = 25;
    catalog.profiles.front().fire_interval_ms = 320;
    context = adapter.update(ak2, timing, TriggerClock::now(), &intervals, &catalog);
    require(context.timing_valid && context.shot_hold_ms == 25 && context.fire_interval_ms == 320,
        "武器循环资料应优先于共享保持及实测间隔");
    const auto stop_context = runtime::detail::auto_stop_weapon_context(
        ak2, true, &timing, weapon::Clock::now(), &catalog);
    require(stop_context.valid && stop_context.cycle_timing_a_valid && stop_context.cycle_timing_d_valid &&
        stop_context.cycle_timing_a.cycle_move_ms == 170 && stop_context.cycle_timing_d.first_counter_ms == 46,
        "提醒：急停武器上下文须带入可选每武器A/D循环时序");
    std::cout << "实测发弹间隔与每武器急停时序上下文通过\n";
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--source-up-receipt") {
            source_change_during_up(false, false);
            source_change_during_up(true, false);
            source_change_during_up(false, true);
            return 0;
        }
        if (argc == 3 && (std::string_view(argv[1]) == "--cycle-catalog" ||
                          std::string_view(argv[1]) == "--cycle-catalog-sparse")) {
            check_cycle_catalog(argv[2], std::string_view(argv[1]) == "--cycle-catalog-sparse");
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--stationary-cycle") {
            for (auto direction : {0, 2, 8}) stationary_to_first_move(static_cast<std::uint8_t>(direction));
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--cycle-focus-release") {
            corrected_cycle_focus_release();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--corrected-cycle") {
            corrected_cycle_timing_integration(false);
            corrected_cycle_timing_integration(true);
            corrected_cycle_timing_integration(true, true);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--accurate-interval") {
            accurate_fire_interval_context();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--stationary-owner") {
            stationary_owner_does_not_interrupt_shot();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--source-session") {
            source_session_interleaving();
            source_session_interleaving(true);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--aim-random") {
            target_change_returns_before_next_brake(true, true);
            aim_random_release_lifecycle(true, false);
            aim_random_release_lifecycle(false, false);
            aim_random_release_lifecycle(false, true);
            for (const char* transition : {"weapon_knife", "weapon_hegrenade", "reloading", "active", "switch"})
                gsi_session_recovery(transition, true, true);
            std::cout << "真实Aim目标、随机Trigger与HUD恢复释放组合通过\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--target-change-return") {
            target_change_returns_before_next_brake();
            target_change_returns_before_next_brake(true);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--hud-reference") {
            weapon_change_during_admission(true);
            target_change_returns_before_next_brake(true);
            held_direction_after_overlap_requires_completed_brake(true);
            target_loss_lifecycle(false, true);
            target_loss_lifecycle(true, true);
            for (const char* transition : {"weapon_knife", "weapon_hegrenade", "reloading", "active", "switch"})
                gsi_session_recovery(transition, true);
            std::cout << "HUD实验组合专项通过：AD、目标消失、持续键武器恢复及UP ACK后等待\n";
            return 0;
        }
        weapon_change_during_admission(false);
        source_change_during_up(false, false);
        source_change_during_up(true, false);
        source_change_during_up(false, true);
        source_session_interleaving();
        source_session_interleaving(true);
        target_change_returns_before_next_brake();
        for (const char* item : {"weapon_knife", "weapon_hegrenade"}) gsi_session_recovery(item);
        held_direction_after_overlap_requires_completed_brake();
        target_loss_lifecycle(false);
        target_loss_lifecycle(true);
        gsi_trust_breaks_require_release();
        for (const char* transition : {"reloading", "active", "switch"}) gsi_session_recovery(transition);
        stationary_owner_does_not_interrupt_shot();
        for (auto direction : {0, 2, 8}) stationary_to_first_move(static_cast<std::uint8_t>(direction));
        corrected_cycle_focus_release();
        corrected_cycle_timing_integration(false);
        corrected_cycle_timing_integration(true);
        corrected_cycle_timing_integration(true, true);
        accurate_fire_interval_context();
        for (const char* id : {"deagle", "ak47", "awp"}) { run_weapon(id); run_weapon(id, true); }
        run_weapon("m4a1_s", true);
        run_weapon("famas", true);
        run_weapon("ak47", true, true);
        run_weapon("ak47", true, true, true);
        run_weapon("ak47", true, false, false, true);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "武器急停组合回归失败：" << error.what() << '\n';
        return 1;
    }
}
