#include "debug_session/debug_session_internal.h"

#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

namespace debug_session {
namespace {
using namespace auto_stop_probe_detail;
using namespace debug_session::detail;
using namespace std::chrono_literals;
} // namespace

void Session::Impl::record_movement(const Request& request, const Context& context) {
    using Clock = std::chrono::steady_clock;
    const auto now_ns = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); };
    auto& device = *context.device;
    const auto directory = new_directory(request.output_root);
    const auto begin = now_ns();
    if (!device.begin_movement_trace()) throw std::runtime_error("录制未启动：设备不支持录制、已有录制或身法动作尚未释放，请在动作前开始");
    struct EndTrace { IMouseController& device; bool active=true; ~EndTrace(){if(active)device.end_movement_trace();} } guard{device};
    update([&](Snapshot& s) { s.movement_recording=true; s.movement_record_events=0;
        s.movement_recording_path.clear(); s.report_directory=directory.string();
        s.message="正在录制身法：执行人工操作或原Long Jump，动作结束后停止录制"; });
    std::vector<MovementTraceEvent> events;
    events.reserve(8192);
    bool gap=false;
    const auto consume = [&] {
        MovementTraceBatch batch;
        if (!device.read_movement_trace(batch)) { gap=true; return std::size_t{0}; }
        gap = gap || batch.gap;
        if (events.size()+batch.events.size()>131072) { gap=true; return std::size_t{0}; }
        events.insert(events.end(),batch.events.begin(),batch.events.end());
        return batch.events.size();
    };
    auto next_update=Clock::now();
    while(!movement_record_stop && !canceled && now_ns()-begin<60000000000LL) {
        consume();
        if(gap)break;
        if(device.status()!=MouseStatus::READY && device.status()!=MouseStatus::DISABLED){gap=true;break;}
        if(Clock::now()>=next_update) {
            update([&](Snapshot& s){s.movement_record_events=events.size();});
            next_update=Clock::now()+100ms;
        }
        std::this_thread::sleep_for(2ms);
    }
    device.end_movement_trace(); guard.active=false;
    const auto end=now_ns();
    // end等待在途命令退出后固定尾部，再排空已观察事实。
    while(consume()!=0) {}
    gap=gap || canceled || end-begin>60000000000LL;
    auto trace=movement::recording::trace_json(events,begin,end,gap,request.movement_record_motion_mode);
    trace["code_identity"]=code_identity();
    trace["sensitivity"]=context.config.movement.sensitivity;
    trace["yaw_degrees_per_count"]=context.config.movement.yaw_degrees_per_count;
    const auto path=directory/"movement-recording.json";
    write_document(path,trace);
    auto derived=movement::recording::derive(events,begin,end,gap,request.movement_record_motion_mode);
    Json plan;
    if(derived.complete) {
        Json previous = view.load()->movement_current;
        try { if (!request.plan_text.empty()) previous = request_plan(request); } catch (...) {}
        if (previous.is_object()) {
            derived.plan.map = previous.value("map",std::string{});
            derived.plan.voice_command = previous.value("voice_command",std::string{});
            derived.plan.name = previous.value("name",derived.plan.name);
            derived.plan.notes = previous.value("notes",derived.plan.notes);
            derived.plan.location = previous.value("location",derived.plan.location);
        }
        plan=movement::timeline::plan_json(derived.plan);
    }
    // 原始记录保留为证据；派生方案只替换当前草稿，显式保存才写入方案库。
    update([&](Snapshot& s) {
        const auto utf8=path.u8string();
        s.movement_recording_path.assign(reinterpret_cast<const char*>(utf8.data()),utf8.size());
        s.movement_record_events=events.size();
        s.state=canceled?State::CANCELED:State::COMPLETED;
        s.message=derived.complete?"录制已生成当前草稿，尚未保存方案；鼠标按所选解释派生，请核对后测试":derived.error;
        if(derived.complete) {
            s.draft_plan=plan;
            s.movement_current=plan; s.movement_voice_selected=false;
            s.draft_plan_mode=Mode::MOVEMENT_TEST; ++s.draft_plan_revision;
            publish_loaded_plan(s,Mode::MOVEMENT_TEST,plan);
        }
    });
}
void Session::Impl::run_movement(const Prepared& work, const std::function<void()>& before_execute,
                  const std::function<bool()>& start_permitted,
                  bool hold_to_pin, bool* early_pin_release_out,
                  const std::function<bool()>& in_freezetime) {
    using namespace movement::timeline;
    Plan plan; std::string error;
    if (!parse_plan(work.plan,plan,error)) throw DebugRunFailure(error,true);
    auto& device = *work.context.device;
    const auto& config = work.context.config;
    const auto label = std::string(timeline_name(work.request.mode));
    if (!device.supports_wasd_keyboard() || config.keyboard.emergency_virtual_keys.empty() ||
        !valid_keyboard_config(config.keyboard))
        throw DebugRunFailure(label + "测试需要方向键能力和有效急停键，未开始输出",true);
    const auto emergency = [&] {
        if (canceled.load()) return true;
        InputSnapshot input;
        if (!device.poll_input(input) || !input.state_valid) return false;
        for (int key : config.keyboard.emergency_virtual_keys)
            if (key > 0 && key < 256 && input.virtual_keys[static_cast<std::size_t>(key)]) {
                // worker可能独自捕获很短的急停；不能依赖下一次UI轮询再次看到按住。
                invalidate_repeat("急停键已撤销测试许可，请重新启用");
                canceled = true; return true;
            }
        if (work.request.mode == Mode::GRENADE_TEST && config.keyboard.grenade_assist_enabled)
            for (int key : config.keyboard.grenade_cancel_virtual_keys)
                if (key > 0 && key < 256 && input.virtual_keys[static_cast<std::size_t>(key)]) {
                    canceled = true; return true;
                }
        return false;
    };
    update([&](Snapshot& s) { s.state = State::RUNNING;
        s.message = "等待设备输入就绪；" + label + "按当前方案执行，急停键可取消"; });
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    bool ready = false;
    while (!emergency() && std::chrono::steady_clock::now() < deadline) {
        InputSnapshot input;
        if (device.poll_input(input) && input.state_valid) {
            ready = true; break;
        }
        std::this_thread::sleep_for(2ms);
    }
    if (!ready) throw DebugRunFailure(canceled.load() ? label + "测试已取消，未开始输出" :
        "等待设备输入就绪超时，未开始输出",true);
    // 在设备就绪后紧邻投掷复核新画面，不能在等待就绪前消费旧已对齐结果。
    if (before_execute) before_execute();
    Callbacks callbacks;
    callbacks.canceled = emergency;
    callbacks.first_output_permitted = start_permitted;
    callbacks.in_freezetime = in_freezetime;
    callbacks.permitted = [&] {
        InputSnapshot input;
        return !canceled.load() && (!work.context.output_permitted || work.context.output_permitted()) &&
            device.poll_input(input) && input.state_valid && config.mouse.allow_send_input;
    };
    int published_ms = -50;
    callbacks.progress = [&](const Progress& p) {
        if (p.elapsed_ms < published_ms + 25 && p.elapsed_ms < p.total_ms) return;
        published_ms = p.elapsed_ms;
        const auto value = std::make_shared<const Json>(Json{{"elapsed_ms",p.elapsed_ms},
            {"total_ms",p.total_ms},{"sent_dx",p.sent_dx}});
        update([&](Snapshot& s) { s.live = value; s.message = std::string(timeline_name(work.request.mode)) + "执行中：" +
            std::to_string(p.elapsed_ms) + "/" + std::to_string(p.total_ms) + " ms"; });
    };
    if (hold_to_pin && work.request.mode == Mode::GRENADE_TEST &&
        config.keyboard.grenade_assist_enabled && !config.keyboard.grenade_throw_virtual_keys.empty()) {
        callbacks.pin_hold_active = [&] {
            InputSnapshot input;
            if (!device.poll_input(input) || !input.state_valid) return false;
            for (int key : config.keyboard.grenade_throw_virtual_keys)
                if (key > 0 && key < 256 && input.virtual_keys[static_cast<std::size_t>(key)]) return true;
            return false;
        };
        callbacks.pin_hold_progress = [&](int held_ms) {
            update([&](Snapshot& s) {
                s.message = "拉环中（" + std::to_string(held_ms) + " ms），松开下键立即投掷；左键/急停键取消";
            });
        };
    }
    const auto result = run_plan(device,plan,config.movement,callbacks);
    if (early_pin_release_out) *early_pin_release_out = result.early_pin_release;
    Json index{{"schema_version",1},{"mode",work.request.mode == Mode::GRENADE_TEST ? "grenade" : "movement"},{"prepared_id",work.id},
        {"code_identity",code_identity()},{"plan",work.plan},
        {"sensitivity",config.movement.sensitivity},{"yaw_degrees_per_count",config.movement.yaw_degrees_per_count},
        {"success",result.outcome == Outcome::COMPLETED},{"cleanup_known",result.cleanup_known},
        {"canceled",result.outcome == Outcome::CANCELED},{"sent_dx",result.sent_dx},
        {"planned_duration_ms",duration_ms(plan)},{"actual_duration_with_cleanup_ms",result.elapsed_ms},
        {"error",result.error},{"physical_output",true},{"physical_validation_passed",false}};
    try { write_document(work.directory/"result-index.json",index); }
    catch (...) { throw DebugRunFailure(std::string(timeline_name(work.request.mode)) + "结果保存失败",false,result.cleanup_known); }
    auto completed = std::make_shared<const Json>(std::move(index));
    update([&](Snapshot& s) {
        s.result = completed; s.cleanup_unknown = !result.cleanup_known;
        s.state = s.cleanup_unknown ? State::CLEANUP_UNKNOWN : result.outcome == Outcome::COMPLETED ?
            State::COMPLETED : result.outcome == Outcome::CANCELED ? State::CANCELED : State::FAILED;
        const auto prefix = std::string(timeline_name(work.request.mode));
        s.message = s.cleanup_unknown ? prefix + "输入释放未确认，禁止新物理任务" :
            result.outcome == Outcome::COMPLETED ? prefix + "执行完成并已解除屏蔽；游戏效果需人工核对" :
            result.error.empty() ? prefix + "已取消并清理" : result.error;
    });
}
void Session::Impl::run(Prepared work, bool allow, const std::string& confirmation) {
    if (timeline_mode(work.request.mode)) { run_movement(work); return; }
    if (recoil_mode(work.request.mode)) {
        update([](Snapshot& s) {
            s.state = State::FAILED;
            s.cleanup_unknown = false;
            s.message = "旧墙面标定与调试流程已退役，请使用 recoil_schema3_harness.py";
        });
        return;
    }
    DebugRunRequest task;
    task.mode = run_mode(work.request.mode);
    task.plan = work.plan; task.sampling_settings = work.sampling;
    task.config = work.context.config; task.device = uses_device(work.request.mode) ? work.context.device : nullptr;
    task.input = std::filesystem::u8path(work.request.input_path);
    task.output = work.directory / "run";
    task.recording_duration_ms = work.request.recording_duration_ms;
    task.candidate_index = static_cast<std::size_t>(work.request.candidate_index);
    task.allow_physical_output = allow; task.confirmation = confirmation;
    // GUI窗口独立于每组任务存活；新组只重置模型，绝不借换组销毁常驻窗口。
    if (uses_device(work.request.mode)) {
        std::uint64_t reset_close_sequence = 0;
        try {
            task.hud = ensure_hud();
            reset_close_sequence = task.hud->close_sequence();
            const bool model_enabled = work.request.mode != Mode::FIRE_TEST;
            if (!task.hud->begin_session(parse_sampling_settings(work.sampling),
                    work.request.mode == Mode::MANUAL_RECORDING,model_enabled))
                throw std::runtime_error("HUD状态重置失败");
            task.hud->set_visible(hud_requested.load());
        } catch (...) {
            if (task.hud && task.hud->close_sequence() != reset_close_sequence) canceled = true;
            task.hud.reset();
            update([](Snapshot& s) { s.hud_message = "HUD不可用；物理测试仍按原有输入与时序检查执行"; });
            if (work.request.mode == Mode::MANUAL_RECORDING)
                throw DebugRunFailure("人工模型录制需要可用的原生HUD反馈通道；未开始录制",true);
        }
    }
    struct EndHudSession {
        std::shared_ptr<CounterpulseHud> hud;
        ~EndHudSession() { if (hud) hud->end_session(); }
    } end_hud{task.hud};
    update([&](Snapshot& s) { s.state = State::RUNNING; s.report_directory = task.output.string();
        s.message = "任务执行中；可随时停止"; });
    Json result;
    try { result = run_debug(task, {[this] { return canceled.load(); }, [this](const Json& value) {
        // 原生端只发布阶段或有界事件；最终完整对象仅一次进入结果快照。
        auto published = std::make_shared<const Json>(value);
        update([&](Snapshot& s) {
            s.live = published;
            const auto stage = value.value("stage",std::string{});
            if (stage == "READINESS") {
                const auto readiness = value.value("readiness",Json::object());
                const auto reason = readiness.value("reason",std::string{});
                const auto seconds = readiness.value("elapsed_ns",std::int64_t{0}) / 1000000000;
                s.message = "等待就绪（" + std::to_string(seconds) + "/15秒）：";
                if (reason == "SOURCE_UNAVAILABLE") s.message += "源焦点服务不可用，请检查源端入口与连接";
                else if (reason == "SOURCE_NOT_FOCUSED") s.message += "请将源端游戏切到前台";
                else if (reason == "PHYSICAL_KEYS_HELD") s.message += "请松开WASD和鼠标按键（含测试快捷键）";
                else if (reason == "READY") s.message += "已就绪，即将执行本组";
                else if (reason == "STABILIZING") s.message += "保持键鼠松开，正在确认连续就绪";
                else s.message += "检查源端与设备输入状态：" + reason;
            } else if (!stage.empty()) s.message = "任务阶段：" + stage + "；可点击停止当前调试任务";
        });
    }}); } catch (const DebugRunFailure& error) {
        if (uses_device(work.request.mode) && !error.output_not_started)
            update([](Snapshot& s) { s.cleanup_unknown = true; });
        throw;
    } catch (...) {
        if (uses_device(work.request.mode)) update([](Snapshot& s) { s.cleanup_unknown = true; });
        throw;
    }
    const bool physical = physical_mode(work.request.mode);
    bool cleanup_ok = !physical;
    if (physical && result.contains("cleanup")) {
        const auto& cleanup = result.at("cleanup");
        cleanup_ok = cleanup.value("button_disposition",-1) == static_cast<int>(ButtonDisposition::ACKNOWLEDGED) &&
            cleanup.contains("keyboard") && cleanup.at("keyboard").value("disposition","") == "ACKNOWLEDGED" &&
            !task.device->left_button_cleanup_required();
    }
    const bool archive_ok = !result.contains("archive") || result.at("archive").value("success",false);
    const bool success = result.value("task_success", result.value("success",true)) && archive_ok;
    if (result.contains("archive") && result.at("archive").value("status","") == "STOP_TIMEOUT") cleanup_ok = false;
    // 唯一采集owner已经排空并返回后才结束订阅；未知归档不重置其冻结水位。
    if (uses_device(work.request.mode) && cleanup_ok && archive_ok)
        task.device->set_input_report_subscription(false);
    Json index{{"schema_version",1},{"prepared_id",work.id},{"generation",view.load()->generation},
        {"code_identity",code_identity()},
        {"parent_run",work.request.input_path},{"plan",work.plan},{"sampling",result.value("settings",work.sampling)},
        {"physical_output",physical},{"physical_validation_passed",false},{"cleanup_known",cleanup_ok},
        {"success",success},{"cancel_requested",canceled.load()},{"report_directory",task.output.string()}};
    try {
        write_document(work.directory / "result-index.json",index);
    } catch (...) {
        // 保存失败不改变先前校验的设备清理事实；任务仍失败并撤销重复执行许可。
        throw DebugRunFailure("结果索引保存失败；本组未完成，请检查原生报告", false, cleanup_ok);
    }
    auto completed = std::make_shared<const Json>(std::move(result));
    update([&](Snapshot& s) {
        s.result = completed;
        if (!cleanup_ok) { s.state = State::CLEANUP_UNKNOWN; s.cleanup_unknown = true; s.message = "释放未确认，禁止新物理任务"; }
        else if (canceled || !success) {
            s.state = canceled || completed->value("failure","") == "USER_STOP" ? State::CANCELED : State::FAILED;
            s.message = completed->value("failure","") == "MOVEMENT_WINDOW_UNAVAILABLE" ?
                "武器间隔内已无移动余量；本组停止，请增大提交间隔或缩短按住时间后重新准备" : "任务已结束；请查看取消或失败记录";
        }
        else { s.state = State::COMPLETED; s.message = "任务完成；自动结果不代表真实停稳或子弹数"; }
        if (completed->contains("candidate_plan")) s.plan = completed->at("candidate_plan");
        if (completed->contains("plan")) s.plan = completed->at("plan");
        if (success && work.request.mode == Mode::DERIVE_PLAN && completed->contains("candidate_plan")) {
            s.draft_plan = completed->at("candidate_plan"); s.draft_plan_mode = Mode::COUNTERPULSE;
            ++s.draft_plan_revision;
        }
        if (completed->contains("sampling_settings")) s.sampling = completed->at("sampling_settings");
        if (completed->contains("settings")) s.sampling = completed->at("settings");
        if (completed->contains("sampling_analysis")) s.live = std::make_shared<const Json>(completed->at("sampling_analysis"));
    });
}

} // namespace debug_session
