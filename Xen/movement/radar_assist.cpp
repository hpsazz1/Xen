#include "movement/radar_assist_internal.h"
#include "log/log.h"
#include "radar/radar.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace movement::radar_assist {
namespace {
using Clock = detail::Clock;
using Json = nlohmann::json;

using detail::ack;
using detail::any_held;
using detail::live_player;
using detail::sleep_while_active;
using detail::wrap_signed_deg;

struct OutputGuard {
    std::atomic<bool>& active;
    Service::OutputLease lease;
    bool cleanup_known = true;
    ~OutputGuard() {
        try { if (lease.finish) lease.finish(cleanup_known); } catch (...) {}
        active.store(false, std::memory_order_release);
    }
};

} // namespace

struct Service::Impl {
    Sources sources;
    std::filesystem::path plans_root;

    mutable std::mutex ctx_mutex;
    AppConfig config;
    std::shared_ptr<IMouseController> device;
    bool blocked = true;
    OutputLeaseAcquirer output_lease_acquirer;

    mutable std::mutex hud_mutex;
    std::string hud_payload = R"({"matched":false,"state":"idle"})";

    std::atomic<bool> running{false};
    std::atomic<bool> output_active{false};
    std::atomic<std::uint64_t> cycle_generation{0};
    std::atomic<int> candidate_count{0};
    std::thread worker;

    // 方案简单缓存，避免每 10ms 重读磁盘；按 mtime 自动刷新。
    struct CachedPlan {
        std::filesystem::file_time_type mtime{};
        movement::timeline::Plan plan;
        bool valid = false;
    };
    std::map<std::string, CachedPlan> plan_cache;

    bool load_plan(const std::string& plan_file, movement::timeline::Plan& out, std::string& error) {
        const auto full = plans_root / std::filesystem::u8path(plan_file);
        std::error_code ec;
        const auto mtime = std::filesystem::last_write_time(full, ec);
        if (ec) {
            error = "身法方案文件不存在：" + plan_file;
            return false;
        }
        auto it = plan_cache.find(plan_file);
        if (it != plan_cache.end() && it->second.valid && it->second.mtime == mtime) {
            out = it->second.plan;
            return true;
        }
        try {
            std::ifstream input(full, std::ios::binary);
            if (!input) { error = "身法方案不可读"; return false; }
            Json doc;
            input >> doc;
            movement::timeline::Plan parsed;
            if (!movement::timeline::parse_plan(doc, parsed, error)) return false;
            plan_cache[plan_file] = CachedPlan{mtime, parsed, true};
            out = std::move(parsed);
            return true;
        } catch (const std::exception& ex) {
            error = std::string("身法方案解析失败：") + ex.what();
            return false;
        }
    }

    std::uint64_t trigger_sequence = 0;
    Json last_trigger;
    std::weak_ptr<IMouseController> unconfirmed_device;

    void publish_hud(Json doc) {
        if (!last_trigger.is_null()) doc["last_trigger"] = last_trigger;
        std::lock_guard lock(hud_mutex);
        hud_payload = doc.dump();
    }

    void record_trigger(bool accepted, const std::string& anchor, const std::string& reason,
                        const std::string& knife = "not_attempted", bool cleanup_known = true,
                        const std::string& weapon = "", double dist = -1.0, double dyaw = 0.0) {
        last_trigger = {{"sequence", ++trigger_sequence}, {"accepted", accepted},
            {"anchor_id", anchor}, {"reason", reason}, {"knife", knife}, {"cleanup_known", cleanup_known}};
        if (!weapon.empty()) last_trigger["weapon"] = weapon;
        if (dist >= 0.0 && std::isfinite(dist) && std::isfinite(dyaw)) {
            last_trigger["distance"] = dist;
            last_trigger["yaw_delta"] = dyaw;
        }
        LOG_INFO("movement", "身法触发 seq={} accepted={} anchor={} weapon={} dist={:.1f}u dyaw={:.2f}deg reason={} knife={} cleanup={}",
                 trigger_sequence, accepted, anchor.empty() ? "-" : anchor,
                 weapon.empty() ? "-" : weapon, dist, dyaw, reason, knife, cleanup_known);
    }

    CycleResult execute(const AppConfig& cfg, const std::shared_ptr<IMouseController>& dev,
                        const radar::MovementAnchor& anchor, const weapon::WeaponSnapshot& initial,
                        const movement::timeline::Plan& plan, const auto& make_hud,
                        bool& trigger_held, double dist, double dyaw) {
        State last_stage = State::IDLE;
        std::optional<Clock::time_point> running_since;
        CycleCallbacks cb;
        cb.on_state = [&](State st, const std::string& msg, double d, double dy) {
            // 只记录本次执行阶段，退出结果另存。进入时间线不代表已成功起跳。
            if (st == State::SWITCHING_KNIFE || st == State::WALKING ||
                st == State::ALIGNING_YAW || st == State::RUNNING) last_stage = st;
            if (st == State::RUNNING && !running_since) running_since = Clock::now();
            publish_hud(make_hud(st, msg, d, dy));
        };
        CycleResult result;
        result.final_distance_u = dist;
        result.final_yaw_delta_deg = dyaw;
        OutputLeaseAcquirer acquirer;
        {
            std::lock_guard lock(ctx_mutex);
            acquirer = output_lease_acquirer;
        }
        std::atomic_bool canceled{false};
        OutputGuard guard{output_active, {}};
        try {
            if (acquirer) guard.lease = acquirer(canceled, result.message);
        } catch (...) {
            result.message = "设备输出通道申请异常";
        }
        if (!guard.lease.finish || !guard.lease.valid) {
            if (result.message.empty()) result.message = "设备输出通道不可用";
            record_trigger(false, anchor.id, result.message, "not_attempted", true, initial.raw_name, dist, dyaw);
            return result;
        }
        output_active.store(true, std::memory_order_release);
        std::string abort_reason;
        bool switching = true, knife_ready = false, second_press = false;
        const auto abort = [&](const char* reason) {
            if (abort_reason.empty()) abort_reason = reason;
            return false;
        };
        cb.active = [&] {
            if (!abort_reason.empty()) return false;
            if (!running.load(std::memory_order_relaxed) || !guard.lease.valid())
                return abort("服务停止或设备租约已撤销");
            {
                std::lock_guard lock(ctx_mutex);
                if (blocked || !config.keyboard.movement_assist_enabled ||
                    config.keyboard.movement_assist_virtual_keys != cfg.keyboard.movement_assist_virtual_keys ||
                    config.keyboard.emergency_virtual_keys != cfg.keyboard.emergency_virtual_keys ||
                    !config.mouse.allow_send_input || device != dev)
                    return abort("输入许可已撤销");
            }
            InputSnapshot snap;
            if (dev->status() != MouseStatus::READY || !dev->output_owner_exclusive() ||
                !dev->poll_input(snap) || !snap.state_valid || snap.status != InputMonitorStatus::READY)
                return abort("设备或监听不可用");
            const bool held = any_held(snap, cfg.keyboard.movement_assist_virtual_keys);
            second_press = held && !trigger_held;
            trigger_held = held;
            if (any_held(snap, cfg.keyboard.emergency_virtual_keys)) return abort("触发安全急停");
            if (has_manual_override_input(snap)) return abort("检测到手动操作，已停止");
            if (second_press) return abort("再次按键取消身法");
            const auto current = sources.weapon();
            if (is_health_dropped(initial.player_health, current.player_health)) return abort("受击掉血或死亡");
            const auto now = Clock::now();
            if (!live_player(current, now) || current.player_id != initial.player_id)
                return abort("玩家身份或状态已失效");
            knife_ready = is_holding_knife_snapshot(current, now);
            if (!switching && !knife_ready) return abort("执行期间已切换武器");
            return true;
        };
        cb.cancel_reason = [&] { return abort_reason; };
        cb.latest_position = sources.position;
        cb.request_yaw = sources.yaw;
        CycleConfig ccfg;
        ccfg.yaw_wait_after_move_ms = std::clamp(
            static_cast<int>(std::lround(cfg.aim.control_delay_ms)) + 85, 70, 200);
        ccfg.yaw_frame_timeout_ms = std::clamp(cfg.radar.coarse_frame_timeout_ms, 250, 650);
        const auto in_range = [&] {
            const auto current = sources.position();
            return current && current->valid && current->refined && current->age_ms >= 0 &&
                current->age_ms <= ccfg.position_max_age_ms && std::isfinite(current->yaw_game_deg) &&
                radar::normalize_map_name(current->map) == anchor.map &&
                std::hypot(anchor.x - current->world_x, anchor.y - current->world_y) <= anchor.walk_radius_u;
        };
        // 获取独占通道可能等待，不能用等待前的快照越过许可和位置检查。
        if (!in_range() || !cb.active()) {
            result.message = abort_reason.empty() ? "启动前位置失效或超出范围" : abort_reason;
            record_trigger(false, anchor.id, result.message, "not_attempted", true, initial.raw_name, dist, dyaw);
            return result;
        }

        record_trigger(true, anchor.id, "启动检查通过", "switching", false, initial.raw_name, dist, dyaw);
        const auto attempt = trigger_sequence;
        const char* knife = "failed";
        bool down_ack = false, up_ack = false, release_pending = false;
        try {
            cb.on_state(State::SWITCHING_KNIFE, "正在按 3 切刀", dist, dyaw);
            // 在尝试按下前承担释放责任。即使 ACK 丢失或中途急停，也必须发送抬起。
            release_pending = true;
            guard.cleanup_known = false;
            down_ack = ack(dev->set_digit3_key(true));
            const bool uninterrupted = down_ack && sleep_while_active(30, cb.active);
            up_ack = ack(dev->set_digit3_key(false));
            release_pending = false;
            guard.cleanup_known = up_ack;
            if (!down_ack || !up_ack) {
                knife = !down_ack ? "down_unconfirmed" : "up_unconfirmed";
                result.message = !down_ack ? "主键盘 3 按下未确认" : "主键盘 3 抬起未确认";
            } else {
                // GSI 可能仍停留在上一件武器。原身法以刀速标定，因此仅在看到持刀后接续。
                const auto deadline = Clock::now() + std::chrono::milliseconds(1500);
                while (uninterrupted && cb.active() && !knife_ready && Clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                if (!abort_reason.empty()) {
                    knife = "canceled";
                    result.canceled = true;
                    result.final_state = State::IDLE;
                    result.message = abort_reason;
                } else if (!knife_ready) {
                    knife = "timeout";
                    result.message = "未确认切刀，已停止身法";
                } else if (!in_range()) {
                    knife = "confirmed";
                    result.message = "切刀后位置失效或超出范围";
                } else {
                    knife = "confirmed";
                    switching = false;
                    guard.cleanup_known = false;
                    result = run_assist_cycle(*dev, anchor, plan, cfg.movement, ccfg, cb);
                    guard.cleanup_known = result.cleanup_known;
                }
            }
        } catch (...) {
            if (release_pending) {
                up_ack = ack(dev->set_digit3_key(false));
                guard.cleanup_known = up_ack;
            }
            knife = "exception";
            result.message = "切刀或身法执行异常";
        }
        // 原身法可能同时承担鼠标按钮责任，不能用键盘清理 ACK 覆盖它的未知状态。
        if (!guard.cleanup_known && switching) guard.cleanup_known = ack(dev->cleanup_wasd_keyboard());
        result.cleanup_known = guard.cleanup_known;
        if (!result.cleanup_known) {
            unconfirmed_device = dev;
            result.message += "，输入释放未确认";
        }
        const auto running_ms = running_since
            ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *running_since).count()
            : -1;
        if (running_since) last_trigger["running_ms"] = running_ms;
        last_trigger["knife"] = knife;
        last_trigger["digit3_down_ack"] = down_ack;
        last_trigger["digit3_up_ack"] = up_ack;
        last_trigger["cleanup_known"] = result.cleanup_known;
        last_trigger["result"] = result.message;
        last_trigger["last_stage"] = state_name(last_stage);
        last_trigger["final_state"] = state_name(result.final_state);
        LOG_INFO("movement", "身法结束 seq={} anchor={} knife={} digit3_down_ack={} digit3_up_ack={} state={} last_stage={} running_ms={} walk={} yaw={} dist={:.1f}u dyaw={:.2f}deg cleanup={} msg={}",
                 attempt, anchor.id, knife, down_ack, up_ack, state_name(result.final_state),
                 state_name(last_stage), running_ms, result.walk_steps, result.yaw_steps, result.final_distance_u,
                 result.final_yaw_delta_deg, result.cleanup_known, result.message);
        if (second_press) record_trigger(false, anchor.id, "再次按键取消身法", "not_attempted", result.cleanup_known);
        return result;
    }

    void loop() {
        bool prev_trigger_held = false;
        State sticky_state = State::IDLE;
        std::string sticky_msg;
        Clock::time_point sticky_until{};
        std::string pinned_anchor_id;
        std::uint64_t seen_cycle_gen = 0;

        while (running.load(std::memory_order_relaxed)) {
            AppConfig cfg;
            std::shared_ptr<IMouseController> dev;
            bool blocked_now = true;
            {
                std::lock_guard lock(ctx_mutex);
                cfg = config;
                dev = device;
                blocked_now = blocked;
            }

            const bool enabled = cfg.keyboard.movement_assist_enabled &&
                !cfg.keyboard.movement_assist_virtual_keys.empty();

            // 只有真实抬起才能重新武装。监听闪断或取消后按住不松都不能制造第二个按下沿。
            InputSnapshot input;
            const bool observed = dev && dev->poll_input(input) && input.state_valid;
            const bool trigger_held = observed && any_held(input, cfg.keyboard.movement_assist_virtual_keys);
            const bool trigger_pressed_edge = trigger_held && !prev_trigger_held;
            if (observed) prev_trigger_held = trigger_held;

            const auto pos = sources.position();
            const auto anchors = sources.anchors();
            const auto weapon_snap = sources.weapon();
            const bool holding_knife = is_holding_knife_snapshot(weapon_snap, Clock::now());
            const bool spectator_or_dead = weapon_snap.identity_match &&
                (!weapon_snap.player_playing || (weapon_snap.player_health && *weapon_snap.player_health <= 0));

            if (!enabled || spectator_or_dead || !pos || !pos->valid || !pos->refined || pos->age_ms < 0 || pos->age_ms > 1500 ||
                !std::isfinite(pos->yaw_game_deg) || anchors.empty()) {
                if (trigger_pressed_edge)
                    record_trigger(false, {}, !enabled ? "雷达身法已关闭" : spectator_or_dead ? "玩家死亡、观战中或状态无效" : anchors.empty() ? "无可用锚点" : "雷达位置无效",
                                   "not_attempted", true, weapon_snap.raw_name);
                candidate_count.store(0, std::memory_order_relaxed);
                pinned_anchor_id.clear();
                publish_hud({{"matched", false}, {"state", "idle"}, {"enabled", enabled}});
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }

            const auto candidates = radar::select_movement_anchors(anchors, pos->map, pos->world_x, pos->world_y);
            candidate_count.store(static_cast<int>(candidates.size()), std::memory_order_relaxed);
            if (candidates.empty()) {
                if (trigger_pressed_edge)
                    record_trigger(false, {}, "不在锚点范围内", "not_attempted", true, weapon_snap.raw_name);
                pinned_anchor_id.clear();
                publish_hud({{"matched", false}, {"state", "idle"}, {"enabled", enabled}});
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }

            std::size_t selected_idx = 0;
            bool found_pinned = false;
            if (!pinned_anchor_id.empty()) {
                for (std::size_t i = 0; i < candidates.size(); ++i) {
                    if (candidates[i].anchor.id == pinned_anchor_id) {
                        selected_idx = i;
                        found_pinned = true;
                        break;
                    }
                }
                if (!found_pinned) pinned_anchor_id.clear();
            }
            if (!found_pinned) {
                for (std::size_t i = 1; i < candidates.size(); ++i) {
                    if (candidates[i].distance_units < candidates[selected_idx].distance_units) {
                        selected_idx = i;
                    }
                }
            }
            const auto cur_cycle = cycle_generation.load(std::memory_order_acquire);
            if (cur_cycle != seen_cycle_gen) {
                seen_cycle_gen = cur_cycle;
                if (candidates.size() >= 2) {
                    selected_idx = (selected_idx + 1) % candidates.size();
                    pinned_anchor_id = candidates[selected_idx].anchor.id;
                    sticky_until = Clock::time_point{};
                }
            }

            const auto& match = candidates[selected_idx];
            const auto& anchor = match.anchor;
            const double dist = match.distance_units;
            const int cand_idx_1based = static_cast<int>(selected_idx) + 1;
            const int cand_cnt = static_cast<int>(candidates.size());
            const double dyaw = wrap_signed_deg(anchor.yaw - pos->yaw_game_deg);
            const bool in_walk_range = anchor.allow_auto_walk && dist <= anchor.walk_radius_u;
            const auto now = Clock::now();
            State view_state = State::NEARBY;
            std::string view_msg = in_walk_range ? "按 E 自动切刀并起跳，再按取消" : "靠近点位后按 E 自动切刀";
            if (now < sticky_until) {
                view_state = sticky_state;
                view_msg = sticky_msg;
            }

            const auto make_hud = [&](State st, const std::string& msg, double d, double dy) {
                return Json{
                    {"matched", true},
                    {"enabled", true},
                    {"anchor_id", anchor.id},
                    {"group", anchor.group},
                    {"name", anchor.name},
                    {"plan_file", anchor.plan_file},
                    {"candidate_index", cand_idx_1based},
                    {"candidate_count", cand_cnt},
                    {"distance", std::round(d * 10.0) / 10.0},
                    {"yaw_delta", std::round(dy * 10.0) / 10.0},
                    {"target_yaw", anchor.yaw},
                    {"pos_tolerance", anchor.pos_tolerance_u},
                    {"yaw_tolerance", anchor.yaw_tolerance_deg},
                    {"holding_knife", holding_knife},
                    {"in_walk_range", in_walk_range},
                    {"state", state_name(st)},
                    {"message", msg},
                };
            };

            publish_hud(make_hud(view_state, view_msg, dist, dyaw));

            if (trigger_pressed_edge) {
                movement::timeline::Plan plan;
                std::string reason;
                if (any_held(input, cfg.keyboard.emergency_virtual_keys)) reason = "已急停";
                else if (blocked_now) reason = "输入被其他操作阻塞";
                else if (!cfg.mouse.allow_send_input) reason = "未允许设备输出";
                else if (dev == unconfirmed_device.lock()) reason = "上次输入释放未确认，请重连设备";
                else if (dev->status() != MouseStatus::READY || !dev->output_owner_exclusive() ||
                         input.status != InputMonitorStatus::READY) reason = "设备或监听不可用";
                else if (!in_walk_range) reason = "不在可启动范围";
                else if (has_manual_override_input(input)) reason = "请先松开方向键或鼠标键";
                else if (!live_player(weapon_snap, now)) reason = "玩家状态无效或已过期";
                else if (!dev->supports_digit3_key() || !dev->supports_left_shift_key())
                    reason = "设备不支持切刀或身法按键";
                else if (!load_plan(anchor.plan_file, plan, reason) ||
                         !movement::timeline::validate_output(*dev, plan, cfg.movement, reason)) {
                    if (reason.empty()) reason = "身法方案或输出配置无效";
                }

                if (!reason.empty()) {
                    record_trigger(false, anchor.id, reason, "not_attempted", true, weapon_snap.raw_name, dist, dyaw);
                    sticky_state = State::NEARBY;
                    sticky_msg = reason;
                    sticky_until = Clock::now() + std::chrono::milliseconds(1200);
                    publish_hud(make_hud(sticky_state, sticky_msg, dist, dyaw));
                } else {
                    const auto res = execute(cfg, dev, anchor, weapon_snap, plan, make_hud,
                                             prev_trigger_held, dist, dyaw);
                    sticky_state = res.final_state;
                    sticky_msg = res.message;
                    sticky_until = Clock::now() + std::chrono::seconds(2);
                    publish_hud(make_hud(res.final_state, res.message, res.final_distance_u, res.final_yaw_delta_deg));
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};

Service::Service() : impl_(std::make_unique<Impl>()) {
    Log::register_module("movement", LogLevel::INFO);
}
Service::~Service() { stop(); }

bool Service::start(std::shared_ptr<radar::Service> radar,
                    std::shared_ptr<weapon::GsiReceiver> gsi,
                    std::filesystem::path plans_root) noexcept {
    if (!impl_ || !radar || !gsi) return false;
    try {
        return start({
            [radar] { return radar->latest(Clock::now()); },
            [radar] { return radar->movement_anchors(); },
            [radar](std::chrono::milliseconds timeout) { return radar->request_yaw(timeout); },
            [gsi] { return gsi->snapshot(); }
        }, std::move(plans_root));
    } catch (...) { return false; }
}

bool Service::start(Sources sources, std::filesystem::path plans_root) noexcept {
    if (!impl_ || !sources.position || !sources.anchors || !sources.yaw || !sources.weapon)
        return false;
    stop();
    try {
        impl_->sources = std::move(sources);
        impl_->plans_root = std::move(plans_root);
        impl_->plan_cache.clear();
        impl_->last_trigger = nullptr;
        impl_->publish_hud({{"matched", false}, {"state", "idle"}});
        impl_->running.store(true, std::memory_order_release);
        LOG_INFO("movement", "独立雷达身法服务已启动 plans_root={}", impl_->plans_root.string());
        impl_->worker = std::thread([this]() {
            try {
                impl_->loop();
            } catch (...) {
                impl_->running.store(false, std::memory_order_release);
                LOG_ERROR("movement", "雷达身法服务异常退出");
            }
        });
        return true;
    } catch (...) {
        impl_->running.store(false, std::memory_order_release);
        return false;
    }
}

void Service::stop() noexcept {
    if (!impl_) return;
    impl_->running.store(false, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->output_active.store(false, std::memory_order_release);
}

void Service::update_context(const AppConfig& config,
                             std::shared_ptr<IMouseController> device,
                             bool blocked) noexcept {
    if (!impl_) return;
    std::lock_guard lock(impl_->ctx_mutex);
    impl_->config = config;
    impl_->device = std::move(device);
    impl_->blocked = blocked;
}

void Service::set_output_lease_acquirer(OutputLeaseAcquirer acquirer) noexcept {
    if (!impl_) return;
    std::lock_guard lock(impl_->ctx_mutex);
    impl_->output_lease_acquirer = std::move(acquirer);
}

bool Service::active() const noexcept {
    return impl_ && impl_->output_active.load(std::memory_order_acquire);
}

void Service::request_cycle_anchor() noexcept {
    if (!impl_) return;
    impl_->cycle_generation.fetch_add(1, std::memory_order_release);
}

bool Service::has_multiple_candidates() const noexcept {
    return impl_ && impl_->candidate_count.load(std::memory_order_relaxed) >= 2;
}

std::string Service::hud_json() const {
    if (!impl_) return R"({"matched":false,"state":"idle"})";
    std::lock_guard lock(impl_->hud_mutex);
    return impl_->hud_payload;
}

} // namespace movement::radar_assist
