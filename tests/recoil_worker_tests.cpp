#include "recoil/recoil_worker.h"
#include "recoil/recoil_execution_events.h"
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <future>
#include <vector>
using namespace std::chrono_literals;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class F> bool until(F condition, std::chrono::milliseconds timeout = 500ms) {
    const auto end = RecoilClock::now() + timeout;
    while (RecoilClock::now() < end) { if (condition()) return true; std::this_thread::sleep_for(1ms); }
    return condition();
}
class Mouse final : public IMouseController {
public:
    std::atomic<bool> held{false}, unknown{false}, healthy{true}, block{false}, proceed{false}, entered{false},dirty{false},missing_time{false};
    std::atomic<bool> cancel_key{false};
    std::atomic<bool> calibration_key{true};
    std::atomic<bool> crouch_key{false};
    std::atomic<bool> trigger_key{false}, block_up{false}, up_entered{false}, release_up{false};
    std::atomic<bool> block_down{false}, release_down{false}, unknown_down{false};
    mutable std::atomic<std::uint64_t> pending_down_debt_reads{0};
    std::atomic<bool> block_poll{false}, poll_entered{false}, release_poll{false};
    std::atomic<int> downs{0}, ups{0};
    std::atomic<bool> pre_call_receipt{false};
    std::atomic<RecoilTime> last_poll_at{RecoilTime{}};
    std::function<void()> on_poll;
    std::atomic<int> moves{0};
    std::atomic<int> block_on_move{0};
    std::atomic<bool> reject_zero_move{false};
    struct Call { MouseMoveCommand command; RecoilTime called_at; };
    std::mutex calls_mutex;
    std::vector<Call> calls;
    std::atomic<std::uint64_t> polls{0};
    std::vector<Call> recorded_calls() { std::lock_guard lock(calls_mutex); return calls; }
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(const MouseMoveCommand& command) noexcept override {
        { std::lock_guard lock(calls_mutex); calls.push_back({command,RecoilClock::now()}); }
        const auto count=++moves;entered=true;while((block||count==block_on_move)&&!proceed)std::this_thread::sleep_for(1ms);
        if (reject_zero_move && command.dx_counts == 0 && command.dy_counts == 0) return {};
        MouseMoveReceipt result; result.succeeded = !unknown; result.backend_completed_at = missing_time?RecoilTime{}:
            pre_call_receipt?last_poll_at.load():RecoilClock::now(); return result;
    }
    bool poll_input(InputSnapshot& out) noexcept override {
        if (block_poll) {
            poll_entered = true;
            release_poll.wait(false);
        }
        if(on_poll)on_poll();
        last_poll_at=RecoilClock::now();++polls;
        out={};out.state_valid = healthy; out.status = healthy?InputMonitorStatus::READY:InputMonitorStatus::STALE;
        out.virtual_keys[1] = held;out.virtual_keys[5]=trigger_key;out.virtual_keys[18]=calibration_key;out.virtual_keys[27]=cancel_key; out.virtual_keys[0xA2]=crouch_key; out.sequence = ++sequence; return true;
    }
    void close() noexcept override {}
    bool left_button_cleanup_required() const noexcept override {
        const bool debt=dirty;
        if(debt&&block_down&&!release_down)++pending_down_debt_reads;
        return debt;
    }
    bool supports_left_button() const noexcept override {return true;}
    ButtonReceipt set_left_button(bool down) noexcept override {
        if(down){++downs;dirty=true;while(block_down&&!release_down)std::this_thread::sleep_for(1ms);}
        else {++ups;up_entered=true;while(block_up&&!release_up)std::this_thread::sleep_for(1ms);dirty=false;}
        ButtonReceipt receipt;receipt.disposition=down&&unknown_down?ButtonDisposition::APPLICATION_UNKNOWN:ButtonDisposition::ACKNOWLEDGED;
        receipt.backend_completed_at=receipt.protocol_ack_received_at=RecoilClock::now();
        receipt.cleanup_required=dirty;receipt.datagram_sent=true;return receipt;
    }
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
private:
    std::atomic<std::uint64_t> sequence{0};
};
struct Fixture {
    std::shared_ptr<Mouse> mouse = std::make_shared<Mouse>();
    std::shared_ptr<AutoStopOutputArbiter> arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::shared_ptr<MotionLedger> ledger = std::make_shared<MotionLedger>();
    std::shared_ptr<RecoilProfile> profile = std::make_shared<RecoilProfile>();
    std::atomic<bool> focused{true};
    std::atomic<std::uint64_t> generation{1};
    std::atomic<bool> synthetic_down{false};
    std::atomic<std::uint64_t> synthetic_id{1};
    std::atomic<RecoilTime> synthetic_start{RecoilTime{}};
    std::atomic<bool> throw_context{false};
    std::atomic<std::int64_t> synthetic_uncertainty_ns{-1};
    std::atomic<bool> replace_signal_after_read{false};
    std::atomic<std::shared_ptr<TriggerWorker>> live_trigger;
    std::unique_ptr<RecoilWorker> worker;
    Fixture(bool rapid=false, bool change_generation=true, bool zero_curve=false, bool calibration=false,
            int legacy_permission_key=0, double recovery_ms=20, bool automated_debug_firing=false, bool user_confirmed=false, double calibration_window_counts=14, int calibration_window_ms=16, bool discrete_calibration=false) {
        profile->id = "synthetic"; profile->weapon_id = "synthetic_weapon";
        profile->state = RecoilProfileState::CALIBRATED; profile->phase_tolerance_ms = 100; profile->recovery_ms = recovery_ms;
        profile->source.sha256 = std::string(64, 'a'); profile->source.source_unit = "synthetic";
        profile->calibration = {"synthetic", "fake", "synthetic", "synthetic:test_only", 1.0};
        profile->points = rapid?std::vector<RecoilPoint>{{0,0,0},{1,0,10}}:std::vector<RecoilPoint>{{0,0,0},{400,0,80}};
        if(zero_curve)profile->points={{0,0,0},{10,0,0}};
        if(discrete_calibration) {
            std::string error;
            check(load_recoil_profile(R"({"schema_version":3,"id":"window_synthetic","revision":1,
                "weapon_id":"synthetic_weapon","sensitivity":1,"verified":false,
                "sample_semantics":"discrete_delta","events":[[40,0,1],[80,0,1]]})",*profile,error),
                "discrete rolling-budget fixture must load through real parser");
        }
        if(calibration) {
            profile->state=RecoilProfileState::SCHEMA_VALID;profile->calibration={};
            profile->phase_tolerance_ms.reset();profile->recovery_ms.reset();
        }
        if(user_confirmed) {
            std::string error;check(confirm_recoil_profile(*profile,error),"人工确认测试曲线有效");
        }
        ledger->reset(14, 16, RecoilClock::now());
        worker = std::make_unique<RecoilWorker>(mouse, arbiter, ledger, [this] {
            if(throw_context)throw std::runtime_error("synthetic context failure");
            RecoilInput input; input.enabled = input.permission = input.profile_conditions_match = true;
            input.focused = focused; input.profile = profile; input.device_epoch = 1; input.weapon_generation = generation;
            return input;
        }, [this] {
            if(auto trigger=live_trigger.load())return trigger->firing_signal();
            TriggerFiringSignal signal{synthetic_down.load(),synthetic_id.load(),synthetic_start.load()};
            const auto uncertainty=synthetic_uncertainty_ns.load();
            if(uncertainty>=0) {
                signal.backend_completed_at=signal.started_at;
                signal.call_started_at=signal.started_at-std::chrono::nanoseconds(uncertainty);
                signal.uncertainty=std::chrono::nanoseconds(uncertainty);
            }
            if(signal.confirmed_down&&replace_signal_after_read.exchange(false)) {
                ++synthetic_id;synthetic_uncertainty_ns=4000;
            }
            return signal;
        });
        if(rapid&&change_generation)mouse->on_poll=[this]{if(worker->snapshot().phase==RecoilPhase::FIRING&&generation==1)++generation;};
        RecoilConfig config; config.enabled = true; config.hold_virtual_key = legacy_permission_key;
        if(calibration) {
            RecoilCalibrationManifest manifest;manifest.session_id="synthetic-calibration";
            manifest.profile_semantic_sha256=recoil_calibration_sha256(serialize_recoil_profile(*profile));
            manifest.profile_file_sha256=manifest.profile_semantic_sha256;manifest.config_binding_sha256=std::string(64,'a');
            manifest.environment={profile->weapon_id,"synthetic","kmbox_net","synthetic",1.0};
            manifest.environment_fingerprint=recoil_calibration_environment_fingerprint(manifest.environment);
            manifest.hold_virtual_key=18;manifest.cancel_virtual_key=27;
            manifest.limits={1,1000,500,100,14,calibration_window_ms,calibration_window_counts,100};
            std::string error;auto permit=authorize_recoil_calibration(manifest,profile,RecoilClock::now(),error);
            check(permit!=nullptr,"fake校准permit有效");
            config.hold_virtual_key=18;config.game_build="synthetic";config.input_path="kmbox_net";
            config.conditions="synthetic";config.sensitivity=1.0;
            check(worker->start_calibration(config,permit,automated_debug_firing),"独立校准worker启动");
        } else check(worker->start(config), "worker启动");
    }
    ~Fixture() {
        // 断言抛异常时也先解开fake屏障，再在回调依赖的成员销毁前回收线程。
        mouse->proceed=true;mouse->release_up=true;mouse->release_down=true;
        mouse->release_poll=true;mouse->release_poll.notify_all();
        worker->stop();
    }
    void ready() {
        if(!until([&]{return worker->snapshot().phase == RecoilPhase::READY;})) {
            const auto state=worker->snapshot();
            std::cerr << "ready phase=" << static_cast<int>(state.phase) << " reason=" << static_cast<int>(state.reason)
                << " context=" << static_cast<int>(state.context_block) << " session=" << state.session_id << '\n';
            check(false,"等待新按下资格");
        }
    }
};
// 仅自制schema3数据，经生产Loader进入真实Worker；没有原始第三方弹道。
struct DiscreteFixture {
    std::shared_ptr<Mouse> mouse = std::make_shared<Mouse>();
    std::shared_ptr<AutoStopOutputArbiter> arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::shared_ptr<MotionLedger> ledger = std::make_shared<MotionLedger>();
    std::shared_ptr<RecoilProfile> profile = std::make_shared<RecoilProfile>();
    std::atomic<bool> permission{true};
    std::atomic<RecoilWeaponBlock> weapon_block{RecoilWeaponBlock::NONE};
    std::atomic<std::uint64_t> generation{1}, trust{1};
    std::unique_ptr<RecoilWorker> worker;
    explicit DiscreteFixture(bool long_sequence = false) {
        const auto events = long_sequence ? "[[5,0,0],[10,0,7.5],[11,0,7.5],[12,0,7.5],[1100,-2.75,2]]" :
            "[[5,0,0],[40,0,7.5],[80,0,7.5],[120,0,7.5],[160,-2.75,2]]";
        const std::string json = std::string(R"({"schema_version":3,"id":"worker_synthetic","revision":1,
            "weapon_id":"ak47","sensitivity":2.45,"verified":false,"sample_semantics":"discrete_delta","events":)") + events + "}";
        std::string error;
        check(load_recoil_profile(json,*profile,error), "自制离散曲线必须通过生产Loader");
        check(confirm_recoil_profile(*profile,error),"离散Worker夹具显式人工确认");
        ledger->reset(14,16,RecoilClock::now());
        worker = std::make_unique<RecoilWorker>(mouse,arbiter,ledger,[this] {
            RecoilInput input;
            input.permission=permission;input.focused=true;input.profile=profile;
            input.weapon_block=weapon_block;input.profile_conditions_match=input.weapon_block==RecoilWeaponBlock::NONE;
            input.device_epoch=1;input.weapon_generation=generation;input.weapon_trust_generation=trust;
            return input;
        }, [] { return TriggerFiringSignal{}; });
        RecoilConfig config;config.enabled=true;config.mixed_aim=true;
        check(worker->start(config), "离散假设备Worker启动");
        ready();
    }
    ~DiscreteFixture() { mouse->proceed=true;worker->stop(); }
    void ready() {
        if(!until([&]{return worker->snapshot().phase==RecoilPhase::READY;})) {
            const auto state=worker->snapshot();
            std::cerr << "discrete ready phase=" << static_cast<int>(state.phase) << " reason=" << static_cast<int>(state.reason)
                << " context=" << static_cast<int>(state.context_block) << " session=" << state.session_id << '\n';
            check(false,"离散Worker观察健康释放");
        }
    }
    void poll_more() {
        const auto target=mouse->polls.load()+20;
        check(until([&]{return mouse->polls>=target;}), "等待Worker实际完成后续输入复核");
    }
};
void discrete_worker_full_sequence() {
    DiscreteFixture f(true);
    std::unique_lock<std::timed_mutex> owner;
    check(until([&]{owner=f.arbiter->try_enter_aim();return owner.owns_lock();}), "测试取得共享Aim输出锁");
    f.mouse->block=true;f.mouse->held=true;
    check(until([&]{return f.arbiter->snapshot().sources[2].lock_busy>0;}), "Worker实际遇到输出锁争用");
    const auto busy_until=RecoilClock::now()+35ms;
    check(until([&]{return RecoilClock::now()>=busy_until;}), "构造超过旧20ms预算的锁忙");
    check(f.mouse->moves==0&&f.worker->execution_log().records.empty(), "锁忙不产生后端调用或丢弃事件");
    owner.unlock();
    const bool entered=until([&]{return f.mouse->entered.load();});
    const auto ack_after=RecoilClock::now()+35ms;
    const bool delayed=until([&]{return RecoilClock::now()>=ack_after;});
    const bool owned=f.arbiter->recoil_y_owned();
    f.mouse->proceed=true;
    check(entered&&delayed&&owned, "首命令迟ACK期间普通Recoil独占Y");
    check(until([&]{return f.worker->snapshot().phase==RecoilPhase::EXHAUSTED;},3000ms),
          "完整1.1秒弹序不因0.85秒、20ms或14/16额度中断");
    check(!f.arbiter->recoil_y_owned(), "耗尽在同一提交边界归还Aim Y");
    const auto calls=f.mouse->recorded_calls();
    const auto log=f.worker->execution_log();
    check(calls.size()==4&&log.records.size()==4, "零事件不发包且每个非零子步恰好一次");
    const int ys[]{7,8,7,2};const int xs[]{0,0,0,-2};const double times[]{10,11,12,1100};
    for(std::size_t i=0;i<calls.size();++i) {
        check(calls[i].command.dx_counts==xs[i]&&calls[i].command.dy_counts==ys[i], "离散整数余量保留7/8/7及负数向零取整");
        const auto& record=log.records[i];
        const auto expected=record.firing_started_at+std::chrono::duration_cast<RecoilClock::duration>(std::chrono::duration<double,std::milli>(times[i]));
        check(record.intent.planned_at==expected&&calls[i].called_at>=expected&&record.receipt.status==RecoilReceiptStatus::ACKNOWLEDGED,
              "计划时间保持原绝对偏移，ACK迟到不平移剩余弹序");
        if(i)check(record.intent.command_id>log.records[i-1].intent.command_id&&calls[i].called_at>calls[i-1].called_at,
                   "顺序不合并、不重复且每轮最多一子步");
    }
    check(calls.back().called_at-log.records.front().firing_started_at>=1100ms,
          "实际假后端完成超过0.85秒的完整尾部");
    check(log.records.front().receipt.completed_at-log.records.front().backend_called_at>=35ms,
          "验证实际ACK区间而不把sleep请求当延迟证据");
    f.poll_more();check(f.mouse->moves==4&&f.worker->snapshot().session_id==1, "耗尽持续按住不循环");
}
void discrete_worker_recovery_and_safety() {
    {
        DiscreteFixture f;f.mouse->held=true;
        check(until([&]{return f.mouse->moves>=1;}), "ordinary恢复前先发送首步");
        auto owner=f.arbiter->enter_aim_until(RecoilClock::now()+500ms);
        check(owner.owns_lock(), "普通状态变化时暂占输出锁");
        f.weapon_block=RecoilWeaponBlock::ORDINARY_UNAVAILABLE;
        check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}), "锁忙期间记住明确普通武器阻断");
        f.weapon_block=RecoilWeaponBlock::NONE;
        f.poll_more();owner.unlock();
        check(until([&]{return f.worker->snapshot().session_id==2;}), "同代际ordinary恢复仍按住时从首步重开");
        const auto log_before=f.worker->execution_log().records.size();
        check(until([&]{return f.worker->execution_log().records.size()>log_before;}), "恢复会话继续输出");
        auto logs=f.worker->execution_log();
        bool found=false;for(const auto& r:logs.records)if(r.intent.session_id==2){check(r.intent.dy_counts==7,"恢复首非零必须为Y7");found=true;break;}
        check(found,"新会话保留独立首步证据");
        ++f.generation;
        check(until([&]{return f.worker->snapshot().session_id==3;}), "明确换枪且可信代际不变允许首步重开");
        ++f.trust;
        check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}), "未知或TTL间断代际立即撤销");
        const auto moves=f.mouse->moves.load();f.poll_more();
        check(f.mouse->moves==moves&&f.worker->snapshot().session_id==3, "可信代际变化持续按住不自动恢复");
        f.mouse->held=false;f.ready();f.mouse->held=true;
        check(until([&]{return f.worker->snapshot().session_id==4;}), "健康释放后才建立新射击会话");
    }
    for(const bool total_permission:{false,true}) {
        DiscreteFixture f;f.mouse->held=true;
        check(until([&]{return f.mouse->moves>=1;}), "停止条件前先启动离散弹序");
        auto owner=f.arbiter->enter_aim_until(RecoilClock::now()+500ms);
        check(owner.owns_lock(), "待发停止测试取得共享输出锁");
        if(total_permission)f.permission=false;else f.mouse->held=false;
        check(until([&]{return f.worker->snapshot().phase==RecoilPhase::WAIT_RELEASE||f.worker->snapshot().phase==RecoilPhase::READY;}),
              "锁忙也及时消费松键或总许可撤销");
        const auto moves=f.mouse->moves.load();owner.unlock();f.poll_more();
        check(f.mouse->moves==moves&&!f.arbiter->recoil_y_owned(), "松键或总停清除待发步骤并归还Y");
        if(total_permission) {
            f.permission=true;f.poll_more();check(f.mouse->moves==moves,"总许可恢复仍按住不能重开");
        }
    }
    {
        DiscreteFixture f;f.mouse->unknown=true;f.mouse->held=true;
        check(until([&]{return f.worker->snapshot().faulted;}), "schema3真实后端UNKNOWN进入故障");
        f.poll_more();check(f.mouse->moves==1&&!f.ledger->healthy(), "未知后端调用恰好一次且共享账本失效");
        f.mouse->held=false;f.poll_more();f.mouse->held=true;f.poll_more();
        check(f.mouse->moves==1, "UNKNOWN不因健康释放重发");
    }
}

void trigger_worker_replay(bool revoke_in_flight=false,bool unknown_down=false) {
    Fixture f(true,false,false,false,0,20,false,true);f.ready();
    auto trigger=std::make_shared<TriggerWorker>(f.mouse,f.arbiter,[]{return true;},[]{return true;},
        []{return std::uint64_t{1};},[](std::uint64_t){return true;},[](std::uint64_t){});
    TriggerConfig cfg;cfg.enabled=true;cfg.require_stop=false;cfg.hold_virtual_key=5;
    cfg.fire_delay_ms=0;cfg.press_duration_ms=40;cfg.shot_interval_ms=80;cfg.max_observation_age_ms=1000;
    check(trigger->start(cfg),"人工确认双worker重放启动扳机");f.live_trigger.store(trigger);
    check(until([&]{return trigger->snapshot().reason==TriggerReason::RELEASED;}),"扳机先观察释放");
    f.mouse->block_down=true;f.mouse->unknown_down=unknown_down;
    for(int run=1;run<=2;++run) {
        auto observation=std::make_shared<TriggerObservation>();
        observation->detections.push_back({30,30,70,70,0.9f,0});observation->center_x=observation->center_y=50;
        observation->roi_width=observation->roi_height=100;observation->epoch=1;observation->sequence=run;
        observation->valid=observation->timing_valid=true;observation->observed_at=TriggerClock::now();
        f.mouse->release_down=false;
        const auto debt_reads=f.mouse->pending_down_debt_reads.load();
        f.mouse->trigger_key=true;trigger->publish(observation);
        check(until([&]{return f.mouse->pending_down_debt_reads>debt_reads;}),"真实DOWN事务内确实采到未发布的按钮责任");
        if(revoke_in_flight&&run==1) {
            f.focused=false;
            check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}),"DOWN在途仍观察真实焦点撤销");
            f.focused=true;
            const auto restored_reads=f.mouse->pending_down_debt_reads.load();
            check(until([&]{return f.mouse->pending_down_debt_reads>=restored_reads+2;}),"恢复焦点后继续消费未定采样");
        }
        f.mouse->release_down=true;
        if(unknown_down) {
            check(until([&]{return trigger->snapshot().faulted&&f.worker->snapshot().reason==RecoilReason::CONTEXT;}),
                "未定DOWN返回UNKNOWN仍锁存输出故障");
            check(f.mouse->moves==0&&f.worker->snapshot().session_id==0,"UNKNOWN不得借同步复核取得执行资格");
            trigger->stop();f.worker->stop();
            check(f.mouse->ups==1&&!f.mouse->dirty,"UNKNOWN仍由原owner确认UP消债");
            return;
        }
        if(revoke_in_flight&&run==1) {
            check(until([&]{return f.mouse->ups==1&&!trigger->firing_signal().confirmed_down;}),"撤销的旧DOWN仍按合同完成UP");
            check(f.mouse->moves==0&&f.worker->snapshot().session_id==0,"未定快照不能伪造释放清除焦点撤销");
        } else {
            const auto session=run-(revoke_in_flight?1:0);
            check(until([&]{const auto state=f.worker->snapshot();return state.session_id==session&&state.phase==RecoilPhase::EXHAUSTED;}),
                "两次独立真实TriggerWorker命令均重放人工确认曲线");
        }
        f.mouse->trigger_key=false;
        check(until([&]{return !trigger->firing_signal().confirmed_down&&trigger->snapshot().reason==TriggerReason::RELEASED;}),
            "每次命令确认UP并释放扳机保持键");
        f.ready();
    }
    check(f.mouse->downs==2&&f.mouse->ups==2&&f.worker->snapshot().session_id==(revoke_in_flight?1:2),
        "两个独立扳机弹序仅在真实释放后恢复，不伪造恢复毫秒");
    trigger->stop();f.worker->stop();
}
void provisional_source_edges() {
    {
        Fixture f(true,false,false,false,0,20,false,true);f.ready();f.mouse->held=true;
        check(until([&]{return f.worker->snapshot().phase==RecoilPhase::EXHAUSTED;}),"未定松键前先完成真实人工弹序");
        const auto old_start=f.worker->snapshot().firing_started_at;
        auto owner=f.arbiter->enter_aim_until(RecoilClock::now()+500ms);
        check(owner.owns_lock(),"人工来源边沿测试取得输出门");
        f.mouse->block_down=true;f.mouse->dirty=true;f.mouse->held=false;
        check(until([&]{return f.worker->snapshot().phase==RecoilPhase::READY;}),"未定按钮事务仍观察既有人工来源松键");
        f.mouse->held=true;
        const auto debt_reads=f.mouse->pending_down_debt_reads.load();
        check(until([&]{return f.mouse->pending_down_debt_reads>=debt_reads+2&&RecoilClock::now()-old_start>=40ms;}),
            "新人工按下确实发生在未定窗口且旧起点已超相位预算");
        f.mouse->dirty=false;owner.unlock();
        check(until([&]{const auto state=f.worker->snapshot();return state.session_id==2&&state.phase==RecoilPhase::EXHAUSTED;}),
            "未定窗口的真实松键保留边沿，重新按下以新起点重放");
        check(f.worker->snapshot().firing_started_at>old_start,"重新按下不沿用未定之前的人工起点");
    }
    {
        Fixture f(false,false);f.ready();f.synthetic_start=RecoilClock::now();f.synthetic_down=true;
        check(until([&]{return f.mouse->moves>0;}),"未定撤销前建立已确认软件来源");
        auto owner=f.arbiter->enter_aim_until(RecoilClock::now()+500ms);
        check(owner.owns_lock(),"软件来源撤销测试取得输出门");
        const auto moves=f.mouse->moves.load();
        f.mouse->block_down=true;f.mouse->dirty=true;f.synthetic_down=false;
        check(until([&]{return f.worker->snapshot().phase==RecoilPhase::READY;}),"同命令明确撤销在输出门忙时仍结束软件弹序");
        const auto events=f.worker->read_execution_events(0);
        check(!events.events.empty()&&events.events.back().kind==RecoilExecutionEventKind::END&&
            events.events.back().end_reason==RecoilBatchEndReason::RELEASED&&f.mouse->moves==moves,
            "同命令撤销只减权，不补发或等待未定事务完成");
        owner.unlock();
        check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}),"明确撤销不豁免稳定门内的孤立按钮责任");
        check(f.mouse->moves==moves,"未确认按钮责任不借既有软件来源获得输出");
        f.mouse->dirty=false;
    }
}
}
int main() {
    try {
        {
            bool original_error_retained=false;
            try {
                Fixture f;f.ready();f.mouse->block_on_move=2;f.mouse->held=true;
                check(until([&]{return f.mouse->moves==2;}),"异常清理测试必须到达第2次move屏障");
                throw std::runtime_error("夹具屏障中的原始异常");
            } catch(const std::runtime_error& error) {
                original_error_retained=std::string(error.what())=="夹具屏障中的原始异常";
            }
            check(original_error_retained,"假后端在途异常可退出且保留原错误");
        }
        discrete_worker_full_sequence();
        discrete_worker_recovery_and_safety();
        {
            Fixture f(true,false,false,false,0,20,false,true);f.ready();
            for(int run=1;run<=2;++run) {
                f.mouse->held=true;
                check(until([&]{return f.worker->snapshot().session_id==run&&f.worker->snapshot().phase==RecoilPhase::EXHAUSTED;}),
                    "人工确认曲线普通手动两次独立按下均完成首发重放");
                const auto moves=f.mouse->moves.load();std::this_thread::sleep_for(10ms);
                check(f.mouse->moves==moves&&f.worker->snapshot().session_id==run,"持续手动按下不循环尾部");
                f.mouse->held=false;f.ready();
            }
        }
        trigger_worker_replay();
        trigger_worker_replay(true);
        trigger_worker_replay(false,true);
        provisional_source_edges();
        {
            Fixture f(false,false,false,true,0,20,true);f.mouse->calibration_key=false;f.ready();
            f.synthetic_uncertainty_ns=1000;f.synthetic_start=RecoilClock::now();f.synthetic_down=true;
            check(until([&]{return f.mouse->moves>0;}),"显式自动调试permit允许已确认命令源且不伪造保持键");
            ++f.synthetic_id;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"同permit命令id变化必须终止");
            f.worker->stop();check(f.mouse->downs==0&&f.mouse->ups==0,"压枪Worker不占有左键");
        }
        {
            Fixture f(false,false,false,true,0,20,true);f.ready();
            f.synthetic_start=RecoilClock::now();f.synthetic_down=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"缺少ACK完成区间拒绝自动调试");
            check(f.mouse->moves==0,"无有效回执区间不得移动");
        }
        {
            Fixture f(false,false,false,true,0,20,true);f.ready();f.mouse->held=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"自动调试拒绝混入人工左键");
            check(f.mouse->moves==0,"人工左键不能启动自动调试permit");
        }
        {
            Fixture f(false,true,false,false,0,1000);f.ready();
            f.synthetic_start=RecoilClock::now();f.synthetic_down=true;
            check(until([&]{return f.mouse->moves>0;}),"冷却接管前先完成软件点射");
            const auto session=f.worker->snapshot().session_id;f.synthetic_down=false;f.ready();
            f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().session_id==session+1;}),
                "点射UP后的冷却空档人工按下也从第一发开始，不等待旧弹道恢复");
        }
        {
            // 两个真实worker共享owner：UP在途时不把known-down误当失联，人工重新起压只执行一次。
            Fixture f;f.ready();
            auto trigger=std::make_shared<TriggerWorker>(f.mouse,f.arbiter,[]{return true;},[]{return true;},
                []{return std::uint64_t{1};},[](std::uint64_t){return true;},[](std::uint64_t){});
            TriggerConfig cfg;cfg.enabled=true;cfg.require_stop=false;cfg.hold_virtual_key=5;
            cfg.fire_delay_ms=0;cfg.press_duration_ms=500;cfg.shot_interval_ms=600;cfg.max_observation_age_ms=1000;
            check(trigger->start(cfg),"双worker测试启动扳机");f.live_trigger.store(trigger);
            check(until([&]{return trigger->snapshot().reason==TriggerReason::RELEASED;}),"双worker取得释放边沿");
            auto observation=std::make_shared<TriggerObservation>();
            observation->detections.push_back({30,30,70,70,0.9f,0});observation->center_x=observation->center_y=50;
            observation->roi_width=observation->roi_height=100;observation->epoch=observation->sequence=1;
            observation->valid=observation->timing_valid=true;observation->observed_at=TriggerClock::now();
            f.mouse->trigger_key=true;trigger->publish(observation);
            check(until([&]{return f.mouse->moves>1;}),"自动点射先启动压枪");
            const auto session=f.worker->snapshot().session_id;
            f.mouse->block_up=true;f.mouse->held=true;
            const bool entered=until([&]{return f.mouse->up_entered.load();});
            std::this_thread::sleep_for(10ms);
            const bool retained_signal=trigger->firing_signal().confirmed_down;
            f.mouse->release_up=true;
            check(entered&&retained_signal,"UP在途保留已确认DOWN，不提前伪造释放");
            check(until([&]{return f.worker->snapshot().session_id==session+1&&f.worker->snapshot().phase==RecoilPhase::FIRING;}),
                "人工接管从第一发重新压，UP短事务不永久取消新弹序");
            const auto count=f.mouse->moves.load();
            check(until([&]{return f.mouse->moves>count;}),"UP确认后人工持续补偿");
            check(f.mouse->downs==1&&f.mouse->ups==1&&!trigger->firing_signal().confirmed_down,
                "人工优先期间只清理自有软件按下，没有第二次自动DOWN");
            trigger->stop();f.worker->stop();
        }
        {
            // 普通压枪仅跟随实际射击来源，旧额外许可不能留下隐藏阻断。
            Fixture f(false, true, false, false, 999); f.ready(); f.mouse->held = true;
            check(until([&]{return f.mouse->moves.load() > 0;}), "普通压枪不等待已移除的额外许可键");
        }
        {
            Fixture f(false, true, false, true); f.ready();
            f.mouse->calibration_key = false; f.mouse->held = true;
            std::this_thread::sleep_for(25ms);
            check(f.mouse->moves == 0, "独立校准仍需人工保持键，不受普通压枪许可移除影响");
        }
        {
            Fixture f(false,false,false,true,0,20,false,false,1,1000,true);f.ready();f.mouse->held=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"rolling overflow terminates fake worker");
            f.worker->stop();
            check(f.worker->calibration_snapshot().end==RecoilCalibrationEnd::COUNT_LIMIT&&f.mouse->moves==1,
                "rolling overflow rejected before fake backend call");
            const auto records=f.worker->execution_log().records;
            check(records.size()==2&&!records.back().backend_called&&
                records.back().dispatch_rejection==RecoilDispatchRejection::CALIBRATION_BUDGET,
                "overflow records explicit calibration rejection");
        }
        {
            Fixture f(true,false,false,true);f.ready();f.mouse->held=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"一次校准结束");
            check(f.worker->calibration_snapshot().end==RecoilCalibrationEnd::COMPLETED&&f.mouse->moves>0&&
                f.profile->state==RecoilProfileState::SCHEMA_VALID&&!f.profile->phase_tolerance_ms,
                "permit执行候选不伪造校准状态或相位证据");
            const auto count=f.mouse->moves.load();f.mouse->held=false;std::this_thread::sleep_for(10ms);f.mouse->held=true;
            std::this_thread::sleep_for(10ms);check(f.mouse->moves==count,"一次校准permit不能靠释放重复执行");
        }
        {
            Fixture f(false,true,false,true);f.ready();f.mouse->cancel_key=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"校准取消键立即关闭资格");
            f.mouse->cancel_key=false;f.mouse->held=true;std::this_thread::sleep_for(10ms);
            check(f.mouse->moves==0&&f.worker->calibration_snapshot().end==RecoilCalibrationEnd::CANCELED,
                "取消后按住不恢复校准资格");
        }
        {
            Fixture f(false,true,false,true);f.ready();f.mouse->unknown=true;f.mouse->held=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"校准UNKNOWN结束");
            check(f.mouse->moves==1&&f.worker->calibration_snapshot().sent_l1_counts>0&&
                f.worker->calibration_snapshot().end==RecoilCalibrationEnd::UNKNOWN_RECEIPT,
                "校准UNKNOWN保留消耗且不重试");
        }
        for(const bool cancel_before_dispatch : {false,true}) {
            Fixture f; f.ready(); f.mouse->block_on_move=2; f.mouse->held = true;
            check(until([&]{return f.mouse->moves.load() > 1;}), "无检测帧也可按独立轨迹推进");
            if(cancel_before_dispatch) {
                // 第二次ACK之后的首采样已复制旧上下文，暂停到下一份意图到期再令复核失焦。
                f.mouse->block_poll=true;f.mouse->proceed=true;
                const bool sampled=until([&]{return f.mouse->poll_entered.load();});
                std::this_thread::sleep_for(20ms);
                f.focused=false;f.mouse->release_poll=true;f.mouse->release_poll.notify_all();
                check(sampled,"首采样屏障实际到达后才模拟提交前失焦");
            } else {
                // 失焦先于下一轮首采样，第二次ACK仍须结算完成。
                f.focused=false;f.mouse->proceed=true;
            }
            check(until([&]{return f.worker->snapshot().reason == RecoilReason::CONTEXT;}), "失焦取消");
            const auto count = f.mouse->moves.load(); f.focused = true; std::this_thread::sleep_for(30ms);
            check(f.mouse->moves == count, "按住失焦恢复不能重放");
            f.worker->stop(); check(f.ledger->snapshot(RecoilClock::now()).events.size() == count, "每个确认恰好一次入账");
            const auto log=f.worker->execution_log();
            std::size_t acknowledged=0,rejected=0;
            for(const auto& record:log.records) {
                check(record.profile==f.profile&&record.firing_started_at!=RecoilTime{}&&
                    record.firing_started_at<=record.intent.planned_at&&
                    record.firing_source==RecoilFiringSource::INPUT_ESTIMATED,"日志保留确切profile、起点与输入估计来源");
                if(record.backend_called) {
                    ++acknowledged;
                    check(record.receipt.status==RecoilReceiptStatus::ACKNOWLEDGED&&
                        record.dispatch_rejection==RecoilDispatchRejection::NONE&&
                        record.sampled_at!=RecoilTime{}&&record.sampled_at<=record.arbitration_at&&
                        record.arbitration_at<=record.intent.planned_at&&record.intent.planned_at<=record.context_checked_at&&
                        record.context_checked_at<=record.backend_called_at&&record.backend_called_at<=record.receipt.completed_at&&
                        record.receipt.completed_at<=record.backend_returned_at,"派发时点与真实回执有序且成功不伪造拒绝");
                } else {
                    ++rejected;
                    check(cancel_before_dispatch&&record.receipt.status==RecoilReceiptStatus::NOT_SENT&&
                        record.dispatch_rejection==RecoilDispatchRejection::PERMISSION_DENIED&&
                        record.backend_called_at==RecoilTime{}&&record.backend_returned_at==RecoilTime{},
                        "提交前失焦保留NOT_SENT证据且不伪造后端调用");
                }
            }
            check(acknowledged==static_cast<std::size_t>(count)&&rejected==(cancel_before_dispatch?1u:0u)&&
                log.dropped_count==0,"每个确认和提交前拒绝分别对应唯一执行证据");
            for(const auto& record:log.records)check(record.source_firing_id==0&&!record.firing_uncertainty_ns,
                "实体输入没有软件命令id和软件调用区间");
            const auto events=f.worker->read_execution_events(0);
            check(events.events.size()==log.records.size()+2&&events.events.front().kind==RecoilExecutionEventKind::BEGIN&&
                events.events.back().kind==RecoilExecutionEventKind::END&&events.events.back().end_reason==
                    (cancel_before_dispatch?RecoilBatchEndReason::NOT_SENT:RecoilBatchEndReason::CONTEXT),
                "首命令前BEGIN、失焦唯一END保留实际终结原因");
            const auto again=f.worker->read_execution_events(0);
            check(again.events.size()==events.events.size()&&again.latest_sequence==events.latest_sequence,
                "事件读取非破坏性，两个消费者可独立读取");
        }
        {
            Fixture f; f.ready(); f.mouse->unknown = true; f.mouse->held = true;
            check(until([&]{return f.worker->snapshot().faulted;}), "未知回执故障");
            check(f.mouse->moves == 1 && !f.ledger->snapshot(RecoilClock::now()).complete, "未知位移不能重试");
            auto log=f.worker->execution_log();check(log.records.size()==1&&log.records[0].receipt.status==RecoilReceiptStatus::UNKNOWN,"未知回执独立保留");
            check(f.worker->read_execution_events(0).events.back().end_reason==RecoilBatchEndReason::UNKNOWN,"未知回执必须结束批次且不标自然耗尽");
        }
        {
            Fixture f;f.ready();f.ledger->reset(0,16,RecoilClock::now());f.mouse->held=true;
            check(until([&]{return !f.worker->execution_log().records.empty();}),"不可信账本产生NOT_SENT证据");
            auto log=f.worker->execution_log();check(f.mouse->moves==0&&!log.records[0].backend_called&&
                log.records[0].receipt.status==RecoilReceiptStatus::NOT_SENT,"NOT_SENT不伪造提交或成功");
            check(log.records[0].dispatch_rejection==RecoilDispatchRejection::ARBITER_OUTPUT_FAULT&&
                log.records[0].backend_called_at==RecoilTime{}&&log.records[0].backend_returned_at==RecoilTime{},
                "账本故障独立记录且不伪造调用时点");
        }
        {
            Fixture f;f.ready();std::unique_lock<std::timed_mutex> owner;
            // 前置建场本身可以发生Aim争用，不能把该计数归到之后的Recoil观察区间。
            std::promise<bool> setup_locked;
            std::promise<void> release_setup;
            auto release_future=release_setup.get_future();
            auto setup=std::async(std::launch::async,[&] {
                std::unique_lock<std::timed_mutex> lock;
                const bool acquired=until([&]{lock=f.arbiter->try_enter_cleanup();return lock.owns_lock();});
                setup_locked.set_value(acquired);
                if(acquired)release_future.wait();
            });
            const bool setup_owns_lock=setup_locked.get_future().get();
            auto setup_attempt=f.arbiter->try_enter_aim();
            const bool setup_rejected=!setup_attempt.owns_lock();
            if(setup_attempt.owns_lock())setup_attempt.unlock();
            release_setup.set_value();setup.get();
            check(setup_owns_lock&&setup_rejected&&f.arbiter->aim_skips()>0,"夹具确定制造前置Aim争用");
            check(until([&]{owner=f.arbiter->try_enter_aim();return owner.owns_lock();}), "争用测试实际取得共享锁");
            const auto aim_skips_before=f.arbiter->aim_skips();
            const auto recoil_busy_before=f.arbiter->snapshot().sources[2].lock_busy;
            f.mouse->held=true;
            check(until([&]{return f.arbiter->snapshot().sources[2].lock_busy>recoil_busy_before;}),"观察区间内Recoil争用计数增长");
            check(f.mouse->moves==0 && f.worker->execution_log().records.empty(),"未取得锁不规划或伪造后端回执");
            owner.unlock();
            check(until([&]{return f.mouse->moves>0;}),"短事务完成后继续当前合法弹序");
            check(f.arbiter->aim_skips()==aim_skips_before,"Recoil争用不污染Aim统计");
        }
        {
            Fixture f(true);f.ready();f.mouse->held=true;
            check(until([&]{return !f.worker->execution_log().records.empty();}),"提交前新代际形成拒绝证据");
            check(f.mouse->moves==0&&f.worker->execution_log().records.front().receipt.status==RecoilReceiptStatus::NOT_SENT,"二次复核拒绝旧上下文");
            check(f.worker->execution_log().records.front().dispatch_rejection==RecoilDispatchRejection::CONTEXT_CHANGED,
                "代际变更拒绝与额度、仲裁拒绝区分");
        }
        {
            Fixture f;f.ready();f.mouse->pre_call_receipt=true;f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().faulted;}),"早于实际调用的完成时间不能接受");
            const auto record=f.worker->execution_log().records.front();
            check(record.receipt.completed_at>=record.intent.planned_at&&record.receipt.completed_at<record.backend_called_at&&
                record.receipt.status==RecoilReceiptStatus::UNKNOWN,"回执必须属于实际调用区间，不仅晚于规划时刻");
        }
        {
            Fixture f;f.ready();f.mouse->missing_time=true;f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().faulted;}),"成功但缺完成时刻视为未知");
            auto record=f.worker->execution_log().records.front();
            check(record.receipt.status==RecoilReceiptStatus::UNKNOWN&&record.receipt.completed_at==RecoilTime{},"不以now伪造完成证据");
        }
        {
            Fixture f;f.ready();f.mouse->dirty=true;f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}),"未对应Trigger的按钮债务阻止运行");
            check(f.mouse->moves==0,"known-down不能冒充干净状态");
        }
        {
            Fixture f(true,false);f.ready();f.synthetic_start=RecoilClock::now()-2ms;
            f.synthetic_uncertainty_ns=2000;f.replace_signal_after_read=true;f.synthetic_down=true;
            check(until([&]{return !f.worker->execution_log().records.empty();}),"二次复核换信号仍保存旧意图关联");
            const auto record=f.worker->execution_log().records.front();
            check(record.source_firing_id==1&&record.firing_uncertainty_ns==2000&&
                record.receipt.status==RecoilReceiptStatus::NOT_SENT&&f.mouse->moves==0,
                "旧意图不能被第二次输入的新命令id或区间覆盖");
        }
        {
            Fixture f;f.ready();f.synthetic_start=RecoilClock::now();f.synthetic_down=true;
            check(until([&]{return f.mouse->moves>0;}),"Trigger已确认down启动补偿");
            check(until([&]{return !f.worker->execution_log().records.empty();}),"确认软件命令证据完成");
            check(f.worker->execution_log().records.front().source_firing_id==1&&
                !f.worker->execution_log().records.front().firing_uncertainty_ns,
                "旧三字段信号保留命令id但不能伪造零不确定区间");
            const auto old_session=f.worker->snapshot().session_id;
            f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().session_id==old_session+1;}),"人工接管只建立一次从第一发开始的新弹序");
            auto count=f.mouse->moves.load();f.synthetic_down=false;
            check(until([&]{return f.mouse->moves>count;}),"软件UP后持续人工左键继续压枪");
            std::this_thread::sleep_for(25ms);
            check(f.worker->snapshot().session_id==old_session+1,"持续人工按住不能逐帧重置弹序");
            const auto events=f.worker->read_execution_events(0);
            std::vector<RecoilExecutionEvent> begins;
            for(const auto& event:events.events)if(event.kind==RecoilExecutionEventKind::BEGIN)begins.push_back(event);
            check(begins.size()==2&&begins[1].firing_source==RecoilFiringSource::INPUT_ESTIMATED&&
                begins[1].firing_started_at>begins[0].firing_started_at,"新人工批次记录自己的起点而不继承软件点射起点");
            f.mouse->healthy=false;
            check(until([&]{return f.worker->snapshot().reason==RecoilReason::CONTEXT;}),"接管后失联仍取消");
            count=f.mouse->moves.load();
            f.mouse->held=false;f.mouse->healthy=false;std::this_thread::sleep_for(10ms);
            f.mouse->held=true;f.mouse->healthy=true;std::this_thread::sleep_for(25ms);
            check(f.mouse->moves==count,"不可信释放不能解除来源冲突");
            f.mouse->held=false;check(until([&]{return f.worker->snapshot().phase==RecoilPhase::READY;}),"必须完整健康释放");
        }
        {
            Fixture f;f.ready();f.mouse->block=true;f.mouse->held=true;
            check(until([&]{return f.mouse->entered.load();}),"取消前move在途");
            f.worker->cancel();f.mouse->proceed=true;
            check(until([&]{return f.worker->snapshot().phase==RecoilPhase::WAIT_RELEASE;}),"迟到ACK后取消不复活，保持等待健康释放");
            check(f.mouse->moves==1&&f.worker->execution_log().records.size()==1,"在途完成仍有执行证据且不追发");
        }
        {
            Fixture f(false,true,true);f.ready();f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().phase==RecoilPhase::EXHAUSTED;}),"全零曲线按时自然结束");
            const auto events=f.worker->read_execution_events(0);
            check(f.mouse->moves==0&&events.events.size()==2&&events.events.front().kind==RecoilExecutionEventKind::BEGIN&&
                events.events.back().end_reason==RecoilBatchEndReason::EXHAUSTED,
                "零增量终点仍有BEGIN/END且不伪造零ACK");
        }
        {
            Fixture f(true,false);f.ready();f.mouse->held=true;
            check(until([&]{return f.worker->snapshot().phase==RecoilPhase::EXHAUSTED;}),"ACK终点自然结束");
            const auto events=f.worker->read_execution_events(0);
            check(events.events.size()>=3&&events.events[events.events.size()-2].kind==RecoilExecutionEventKind::COMMAND&&
                events.events.back().end_reason==RecoilBatchEndReason::EXHAUSTED,"最后ACK之后也必须END");
        }
        {
            Fixture f(false,true,false,true);f.ready();f.mouse->held=true;
            check(until([&]{return f.mouse->moves>0;}),"校准异常先进入执行");f.throw_context=true;
            check(until([&]{return f.worker->calibration_snapshot().terminal;}),"校准异常关闭预算");
            check(f.worker->calibration_snapshot().end==RecoilCalibrationEnd::UNKNOWN_RECEIPT,
                "校准异常不能先误标取消覆盖UNKNOWN");
        }
        {
            Fixture f;f.ready();f.mouse->held=true;
            check(until([&]{return f.mouse->moves>0;}),"停止测试先进入执行");
            f.mouse->block_poll=true;
            const bool blocked=until([&]{return f.mouse->poll_entered.load();});
            std::promise<void> stopping;
            auto started=stopping.get_future();
            auto stopped=std::async(std::launch::async,[&]{stopping.set_value();f.worker->stop();});
            started.wait();
            const bool waiting=stopped.wait_for(20ms)==std::future_status::timeout;
            f.mouse->release_poll=true;f.mouse->release_poll.notify_all();
            stopped.get();
            check(blocked&&waiting,"假输入屏障必须截住采样，stop等待输出线程收尾");
            check(f.worker->read_execution_events(0).events.back().end_reason==RecoilBatchEndReason::STOPPED,
                "worker停机发布最后STOPPED事件供归档drain");
        }
        {
            Fixture f;f.ready();f.mouse->held=true;
            check(until([&]{return f.mouse->moves>0;}),"异常测试先进入执行");f.throw_context=true;
            check(until([&]{return f.worker->snapshot().faulted;}),"上下文异常被收敛");
            check(f.worker->read_execution_events(0).events.back().end_reason==RecoilBatchEndReason::EXCEPTION,
                "异常结束不能伪造正常停止");
        }
        {
            Fixture f; f.ready();
            const auto acquired_before = f.arbiter->snapshot().sources[2].acquired;
            std::this_thread::sleep_for(35ms);
            const auto acquired_after = f.arbiter->snapshot().sources[2].acquired;
            check(acquired_after == acquired_before, "空闲未开枪时RecoilWorker不得持续争用全局输出仲裁锁");
        }
        {
            Fixture f; f.ready(); f.mouse->held = true;
            check(until([&]{return f.mouse->moves.load() > 0;}), "换枪前先执行");
            ++f.generation;
            check(until([&]{return f.worker->snapshot().reason == RecoilReason::WAIT_RELEASE;}), "换枪需新边沿");
            const auto count = f.mouse->moves.load(); std::this_thread::sleep_for(25ms);
            check(count == f.mouse->moves, "换枪按住不重新起压");
        }
        {
            // 回归 XEN-CS2-20261221-007（batch-12-134.json command_id=158）：
            // mixed_aim 的 tracking_x=+1 与压枪配方 (-1, 0) 相抵为零位移时，
            // 真实 KMBOX NET 会拒收 (0,0) 返回空回执，不得触发共享输出故障锁存。
            auto mouse = std::make_shared<Mouse>();
            mouse->reject_zero_move = true;
            auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            auto ledger = std::make_shared<MotionLedger>();
            auto profile = std::make_shared<RecoilProfile>();
            const std::string json = R"({"schema_version":3,"id":"worker_zero_cancel","revision":1,
                "weapon_id":"mac10","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
                "events":[[5,0,0],[20,-1,0]]})";
            std::string error;
            check(load_recoil_profile(json, *profile, error), "零抵消曲线通过Loader");
            check(confirm_recoil_profile(*profile, error), "零抵消曲线显式确认");
            ledger->reset(14, 16, RecoilClock::now());
            std::atomic<RecoilTime> firing_at{RecoilTime{}};
            bool injected = false;
            RecoilWorker worker(mouse, arbiter, ledger, [&] {
                RecoilInput input;
                input.permission = true; input.focused = true; input.profile = profile;
                input.weapon_block = RecoilWeaponBlock::NONE; input.profile_conditions_match = true;
                input.device_epoch = 1; input.weapon_generation = 1; input.weapon_trust_generation = 1;
                return input;
            }, [&] {
                TriggerFiringSignal signal{};
                signal.started_at = firing_at.load();
                signal.confirmed_down = signal.started_at != RecoilTime{};
                signal.id = signal.confirmed_down ? 1 : 0;
                return signal;
            });
            // 两个离散事件均已到期，每轮只消费一步。首轮处理 5ms 零步并发布 FIRING，
            // 下一轮在同一工作线程采样时注入 X，确保与 20ms 子步融合。
            mouse->on_poll = [&] {
                if (!injected && worker.snapshot().phase == RecoilPhase::FIRING) {
                    worker.submit_tracking_x(1);
                    injected = true;
                }
            };
            RecoilConfig config; config.enabled = true; config.mixed_aim = true;
            check(worker.start(config), "零抵消Worker启动");
            check(until([&]{ return worker.snapshot().phase == RecoilPhase::READY; }), "零抵消Worker就绪");
            std::unique_lock<std::timed_mutex> owner;
            check(until([&]{ owner = arbiter->try_enter_aim(); return owner.owns_lock(); }), "测试取得Aim仲裁锁");
            firing_at = RecoilClock::now() - 30ms;
            owner.unlock();
            check(until([&]{
                const auto st = worker.snapshot();
                return st.phase == RecoilPhase::EXHAUSTED || st.faulted || arbiter->output_faulted();
            }, 1500ms), "等待零抵消子步执行完毕");
            const auto log = worker.execution_log();
            worker.stop();
            check(!arbiter->output_faulted(), "混合瞄准零抵消不得锁存共享输出故障");
            check(ledger->healthy(), "混合瞄准零抵消不得污染MotionLedger");
            check(injected, "零抵消Worker进入FIRING并在下一轮注入追踪量");
            check(mouse->moves.load() == 0, "零位移合并命令不得下发后端move(0,0)");
            check(log.records.size() == 1 && !log.records[0].backend_called &&
                  log.records[0].intent.dx_counts == -1 && log.records[0].intent.dy_counts == 0 &&
                  log.records[0].receipt.status == RecoilReceiptStatus::ACKNOWLEDGED,
                  "零抵消子步须以ACKNOWLEDGED完成并记入账本");
            const auto snap = ledger->snapshot(RecoilClock::now());
            check(snap.complete && snap.events.size() == 1 &&
                  snap.events[0].dx_counts == -1 && snap.events[0].dy_counts == 0,
                  "MotionLedger须完整记录压枪配方(-1,0)以与Aim内部tracking_x守恒");
        }
        {
            // Phase 2 回归：mixed_aim 下在 FIRING 期间提交的 tracking_x 在仲裁争用期间不得丢失，
            // 释放仲裁后应被独立/合并发出并通过 consume_completed_tracking() 回传真实回执，且停压清 recoil_y_owned。
            auto mouse = std::make_shared<Mouse>();
            auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            auto ledger = std::make_shared<MotionLedger>();
            auto profile = std::make_shared<RecoilProfile>();
            const std::string json = R"({"schema_version":3,"id":"worker_tracking_preserve","revision":1,
                "weapon_id":"ak47","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
                "events":[[5,0,2],[120,0,2]]})";
            std::string error;
            check(load_recoil_profile(json, *profile, error), "追踪保持曲线通过Loader");
            check(confirm_recoil_profile(*profile, error), "追踪保持曲线显式确认");
            ledger->reset(14, 16, RecoilClock::now());
            RecoilWorker worker(mouse, arbiter, ledger, [&] {
                RecoilInput input;
                input.permission = true; input.profile = profile;
                input.weapon_block = RecoilWeaponBlock::NONE; input.profile_conditions_match = true;
                input.device_epoch = 1; input.weapon_generation = 1; input.weapon_trust_generation = 1;
                input.focused = true;
                return input;
            }, [] { return TriggerFiringSignal{}; });
            RecoilConfig config; config.enabled = true; config.mixed_aim = true;
            check(worker.start(config), "追踪保持Worker启动");
            check(until([&]{ return worker.snapshot().phase == RecoilPhase::READY; }), "追踪保持就绪");
            mouse->held = true;
            check(until([&]{ return mouse->moves.load() == 1 && arbiter->recoil_y_owned(); }), "首步已发且持有Y");
            std::unique_lock<std::timed_mutex> hold;
            check(until([&]{ hold = arbiter->try_enter_aim(); return hold.owns_lock(); }), "测试取得输出门模拟争用");
            worker.submit_tracking_x(3, 42);
            std::this_thread::sleep_for(12ms);
            check(mouse->moves.load() == 1, "仲裁争用期间不得下发后端");
            check(worker.consume_completed_tracking().empty(), "仲裁争用期间不得提前丢弃tracking_x");
            hold.unlock();
            check(until([&]{ return mouse->moves.load() >= 2; }), "争用解除后保留的 tracking_x 发出");
            bool sent_dx3 = false;
            for (const auto& call : mouse->recorded_calls()) {
                if (call.command.dx_counts == 3) sent_dx3 = true;
            }
            check(sent_dx3, "未丢失的 tracking_x 必须以完整 dx=3 发出");
            bool saw_seq42 = false;
            check(until([&]{
                for (const auto& c : worker.consume_completed_tracking()) {
                    if (c.aim_sequence == 42 && c.succeeded && c.dx_counts == 3 &&
                        c.effective_at != RecoilTime{}) saw_seq42 = true;
                }
                return saw_seq42;
            }), "必须通过 consume_completed_tracking() 回传真实回执");
            mouse->held = false;
            check(until([&]{ return !arbiter->recoil_y_owned(); }), "松键停压后必须立即归还 recoil_y_owned");
            worker.stop();
        }
        {
            // Phase 2 回归：第二步复核遇失焦拒发（NOT_FOCUSED）时，既不得下发 tracking_x 到后端，
            // 也必须安全归还 recoil_y_owned 并通过 consume_completed_tracking() 回传失败回执避免 Aim 账本失步。
            auto mouse = std::make_shared<Mouse>();
            auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            auto ledger = std::make_shared<MotionLedger>();
            auto profile = std::make_shared<RecoilProfile>();
            const std::string json = R"({"schema_version":3,"id":"worker_tracking_not_focused","revision":1,
                "weapon_id":"ak47","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
                "events":[[5,0,2],[20,0,2]]})";
            std::string error;
            check(load_recoil_profile(json, *profile, error), "失焦拒发曲线通过Loader");
            check(confirm_recoil_profile(*profile, error), "失焦拒发曲线显式确认");
            ledger->reset(14, 16, RecoilClock::now());
            std::atomic<bool> focused{true};
            RecoilWorker worker(mouse, arbiter, ledger, [&] {
                RecoilInput input;
                input.permission = true; input.profile = profile;
                input.weapon_block = RecoilWeaponBlock::NONE; input.profile_conditions_match = true;
                input.device_epoch = 1; input.weapon_generation = 1; input.weapon_trust_generation = 1;
                input.focused = focused.load();
                return input;
            }, [] { return TriggerFiringSignal{}; });
            RecoilConfig config; config.enabled = true; config.mixed_aim = true;
            check(worker.start(config), "失焦拒发Worker启动");
            check(until([&]{ return worker.snapshot().phase == RecoilPhase::READY; }), "失焦拒发就绪");
            mouse->block_on_move = 1;
            mouse->held = true;
            check(until([&]{ return mouse->moves.load() == 1 && arbiter->recoil_y_owned(); }), "首步已进入move且持有Y");
            mouse->block_poll = true;
            mouse->proceed = true;
            check(until([&]{ return mouse->poll_entered.load(); }), "首步完成后工作线程已读before并停在poll_input");
            worker.submit_tracking_x(5, 77);
            std::this_thread::sleep_for(25ms);
            focused.store(false);
            mouse->block_poll = false;
            mouse->release_poll = true;
            mouse->release_poll.notify_all();
            check(until([&]{
                for (const auto& rec : worker.execution_log().records) {
                    if (rec.dispatch_rejection == RecoilDispatchRejection::NOT_FOCUSED ||
                        rec.dispatch_rejection == RecoilDispatchRejection::PERMISSION_DENIED) {
                        return true;
                    }
                }
                return false;
            }), "第二步遇失焦短暂拒发");
            check(mouse->moves.load() == 1, "失焦拒发时不得下发后端");
            check(until([&]{ return !arbiter->recoil_y_owned(); }), "失焦拒发后必须归还 recoil_y_owned");
            bool saw_seq77_failed = false;
            check(until([&]{
                for (const auto& c : worker.consume_completed_tracking()) {
                    if (c.aim_sequence == 77 && !c.succeeded && c.dx_counts == 0) saw_seq77_failed = true;
                }
                return saw_seq77_failed;
            }), "失焦取消时必须通知 Aim 账本该 tracking_x 未发出");
            worker.stop();
        }
        // 蹲姿自适应缩放：按住 VK_LCONTROL 时按 0.85 缩放且小数残差守恒，关闭时零缩放。
        {
            auto mouse = std::make_shared<Mouse>();
            auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            auto ledger = std::make_shared<MotionLedger>();
            auto profile = std::make_shared<RecoilProfile>();
            std::string error;
            check(load_recoil_profile(R"({"schema_version":3,"id":"synthetic_crouch","revision":1,
                "weapon_id":"ak47","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
                "events":[[10,0,10],[20,0,10],[30,0,10],[40,0,10]]})", *profile, error),
                "蹲姿测试曲线加载");
            check(confirm_recoil_profile(*profile, error), "蹲姿测试曲线确认");
            ledger->reset(40, 16, RecoilClock::now());
            RecoilWorker worker(mouse, arbiter, ledger, [&] {
                RecoilInput input;
                input.permission = true; input.focused = true; input.profile = profile;
                input.weapon_block = RecoilWeaponBlock::NONE; input.profile_conditions_match = true;
                input.device_epoch = 1; input.weapon_generation = 1; input.weapon_trust_generation = 1;
                return input;
            }, [] { return TriggerFiringSignal{}; });
            RecoilConfig cfg;
            cfg.enabled = true;
            cfg.crouch_scale_enabled = true;
            cfg.crouch_scale = 0.85;
            cfg.crouch_virtual_key = 0xA2;
            check(worker.start(cfg), "蹲姿缩放Worker启动");
            check(until([&]{ return worker.snapshot().phase == RecoilPhase::READY; }), "蹲姿缩放就绪");
            mouse->crouch_key = true;
            mouse->held = true;
            check(until([&]{ return worker.snapshot().phase == RecoilPhase::EXHAUSTED; }), "蹲姿弹序完成");
            const auto calls = mouse->recorded_calls();
            check(calls.size() == 4, "蹲姿弹序4步完整下发");
            int sum_dy = 0;
            for (const auto& c : calls) sum_dy += c.command.dy_counts;
            check(sum_dy == 34, "蹲姿0.85缩放4x10总位移必须严格守恒为34（8+9+8+9）");
            const auto log = worker.execution_log();
            check(log.records.size() == 4, "蹲姿执行日志应记录4步");
            int log_intent_dy = 0, log_actual_dy = 0;
            for (const auto& rec : log.records) {
                check(rec.crouch_scaled, "蹲姿执行日志应标记 crouch_scaled=true");
                log_intent_dy += rec.intent.dy_counts;
                log_actual_dy += rec.actual_dy_counts;
            }
            check(log_intent_dy == 40 && log_actual_dy == 34,
                  "蹲姿执行日志必须同时保留原始 intent(40) 与实际缩放位移(34)");
            worker.stop();
        }
        std::cout << "recoil_worker_tests passed\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
