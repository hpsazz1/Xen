#include "aim/aim.h"
#include "log/log.h"
#include "recoil/recoil_worker.h"
#include "recoil/human_recoil_profile_internal.h"
#include "weapon/weapon_catalog.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
template<class F> void wait_for(F condition, const char* message) {
    const auto deadline = RecoilClock::now() + 2s;
    while (!condition() && RecoilClock::now() < deadline) std::this_thread::sleep_for(1ms);
    check(condition(), message);
}
// 仅内存假设备；Aim 与 Recoil 都经过同一个真实仲裁器和账本。
class FakeMouse final : public IMouseController {
public:
    std::atomic<bool> held{false};
    std::atomic<bool> block_move{false}, entered{false}, release_move{false};
    std::atomic<unsigned> calls{0};
    bool open() noexcept override { return true; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    bool poll_input(InputSnapshot& out) noexcept override {
        out = {}; out.state_valid = true; out.status = InputMonitorStatus::READY;
        out.virtual_keys[1] = held; out.sequence = ++sequence_; return true;
    }
    MouseMoveReceipt move(const MouseMoveCommand&) noexcept override {
        ++calls;
        entered = true;
        while (block_move && !release_move) std::this_thread::sleep_for(1ms);
        MouseMoveReceipt receipt; receipt.succeeded = true;
        receipt.backend_completed_at = RecoilClock::now(); return receipt;
    }
private:
    std::atomic<std::uint64_t> sequence_{0};
};
void test_live_worker_handoff() {
    check(weapon::normalize_weapon_id("weapon_cz75a") == "cz75", "CZ75 GSI名称归一");
    auto profile = std::make_shared<RecoilProfile>();
    std::string error;
    check(load_recoil_profile(R"({"schema_version":3,"id":"synthetic_cz75","revision":1,
        "weapon_id":"cz75","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
        "events":[[40,0,2],[100,0,2],[200,0,2],[300,0,2],[400,0,2]]})", *profile, error),
        "CZ75自制离散曲线通过生产Loader");
    check(confirm_recoil_profile(*profile,error),"CZ75自制离散夹具显式人工确认");
    check(profile->weapon_id == weapon::normalize_weapon_id("weapon_cz75a"), "GSI身份匹配Loader曲线");
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    auto ledger = std::make_shared<MotionLedger>();
    ledger->reset(14, 16, RecoilClock::now());
    RecoilWorker worker(mouse, arbiter, ledger, [profile] {
        RecoilInput input; input.permission = input.focused = input.profile_conditions_match = true;
        input.profile = profile; input.device_epoch = input.weapon_generation = input.weapon_trust_generation = 1;
        return input;
    }, [] { return TriggerFiringSignal{}; });
    RecoilConfig recoil; recoil.enabled = recoil.mixed_aim = true;
    check(worker.start(recoil), "假设备Worker启动");
    wait_for([&] { return worker.snapshot().phase == RecoilPhase::READY; }, "健康释放建立READY");
    AimConfig config; config.min_confirmed_hits = 1; config.control_delay_ms = 0;
    config.enable_prediction = config.enable_delay_compensation = false;
    config.max_counts_per_frame = 14; config.soft_zone_radius_percent = 30;
    config.soft_zone_min_strength = .2f; config.body_aim_height_ratio = .5f;
    config.counts_per_pixel_x = .425f; config.counts_per_pixel_y = .4f; config.smoothing = .475f;
    Aim aim(config);
    mouse->held = true;
    wait_for([&] { return arbiter->recoil_y_owned(); }, "生产Worker接管Y");
    unsigned aim_owned_sends = 0, owned_external_sends = 0, restored_y_sends = 0, seen_external = 0;
    std::uint64_t sequence = 0;
    const auto deadline = RecoilClock::now() + 900ms;
    while (RecoilClock::now() < deadline) {
        {
            auto guard = arbiter->enter_aim_until(RecoilClock::now() + 50ms);
            check(guard.owns_lock(), "Aim取得共享输出事务");
            AimFrame frame; frame.sequence = ++sequence; frame.observation_epoch = 1;
            frame.captured_at = frame.control_at = RecoilClock::now();
            frame.roi_width = frame.roi_height = 320;
            frame.control_center_x = frame.control_center_y = 160;
            frame.lock_active = true; frame.ease_first_activation = true;
            frame.detections = {{210,190,250,250,.95f,0}};
            frame.external_motion = ledger->snapshot(frame.control_at);
            frame.recoil_y_owned = arbiter->recoil_y_owned();
            seen_external += !frame.external_motion.events.empty();
            const auto result = aim.process(frame);
            check(result.status == AimStatus::SUCCESS && result.has_target, "生产Aim持续跟踪");
            if (frame.recoil_y_owned) check(result.command.dy_counts == 0, "Worker持有Y期间Aim不发送Y");
            if (result.has_command) {
                const MouseMoveCommand command{result.command.dx_counts, result.command.dy_counts};
                check(frame.external_motion.revision == ledger->revision() &&
                      frame.recoil_y_owned == arbiter->recoil_y_owned(), "锁内账本与所有权快照稳定");
                check(ledger->permits(command, RecoilClock::now()), "Aim实际命令满足生产输出合同");
                const auto receipt = mouse->move(command);
                check(ledger->record(command, receipt, false), "Aim回执进入共享账本");
                check(aim.record_backend_completed_command(result.command.sequence, receipt.backend_completed_at,
                      command.dx_counts, command.dy_counts), "Aim真实假后端回执绑定当前命令");
                aim_owned_sends += frame.recoil_y_owned && command.dx_counts != 0;
                owned_external_sends += frame.recoil_y_owned && frame.external_motion.revision > 0 && command.dx_counts != 0;
                restored_y_sends += !frame.recoil_y_owned && command.dy_counts != 0;
            }
        }
        std::this_thread::sleep_for(4ms);
    }
    check(worker.snapshot().phase == RecoilPhase::EXHAUSTED && !arbiter->recoil_y_owned(), "完整弹序耗尽归还Y");
    const auto execution = worker.execution_log();
    check(execution.records.size() == 5 && execution.dropped_count == 0, "CZ75自制五步恰好执行一次");
    for (const auto& record : execution.records)
        check(record.backend_called && record.receipt.status == RecoilReceiptStatus::ACKNOWLEDGED &&
              record.intent.dx_counts == 0 && record.intent.dy_counts == 2, "每步通过实际假后端且不合并或改量");
    check(ledger->revision() == 5 && seen_external > 0, "非空Worker外部运动账本传入生产Aim");
    check(owned_external_sends > 0, "首个Recoil ACK之后且Y尚未归还期间Aim X确实提交");
    check(aim_owned_sends > 0 && restored_y_sends > 0, "实际Aim X与压枪并行且耗尽后恢复Y输出");
    check(mouse->calls > 5, "同一个假后端确有Aim和Recoil两类输出");
    worker.stop();
}

void test_late_worker_issue_time(std::chrono::milliseconds backend_hold) {
    auto profile = std::make_shared<RecoilProfile>();
    std::string error;
    check(load_recoil_profile(R"({"schema_version":3,"id":"late_synthetic","revision":1,
        "weapon_id":"ak47","sensitivity":1.4,"verified":false,"sample_semantics":"discrete_delta",
        "events":[[16,6,0]]})", *profile, error), "迟到曲线经真实Loader验证");
    check(confirm_recoil_profile(*profile,error),"迟到执行夹具显式人工确认");
    auto mouse = std::make_shared<FakeMouse>();
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    auto ledger = std::make_shared<MotionLedger>();
    ledger->reset(14, 16, RecoilClock::now() - 1s);
    RecoilWorker worker(mouse, arbiter, ledger, [profile] {
        RecoilInput input; input.permission = input.focused = input.profile_conditions_match = true;
        input.profile = profile; input.device_epoch = input.weapon_generation = input.weapon_trust_generation = 1;
        return input;
    }, [] { return TriggerFiringSignal{}; });
    // 异常路径先解开内存假后端，避免Worker析构被夹具自身卡住。
    struct Release { std::shared_ptr<FakeMouse> mouse; ~Release() { mouse->release_move = true; } } release{mouse};
    RecoilConfig recoil; recoil.enabled = recoil.mixed_aim = true;
    check(worker.start(recoil), "迟到假设备Worker启动");
    wait_for([&] { return worker.snapshot().phase == RecoilPhase::READY; }, "迟到场景建立健康释放");
    auto owner = arbiter->enter_aim_until(RecoilClock::now() + 1s);
    check(owner.owns_lock(), "占有真实仲裁器，延后合法离散事件的实际提交");
    mouse->block_move = mouse->held = true;
    wait_for([&] { return arbiter->snapshot().sources[2].lock_busy > 0; }, "Worker确实遇到仲裁阻塞");
    const auto not_before = RecoilClock::now() + 150ms;
    wait_for([&] { return RecoilClock::now() >= not_before; }, "产生大于配置延迟的真实事件迟到");
    const auto before = ledger->snapshot(RecoilClock::now());
    check(mouse->calls == 0 && before.complete && before.events.empty(), "发送前计划事件不能冒充已执行账本");
    owner.unlock();
    wait_for([&] { return mouse->entered.load(); }, "真实Worker进入假后端");
    const auto in_flight = ledger->snapshot(RecoilClock::now());
    check(in_flight.complete && in_flight.events.empty(), "后端未完成时不能发布外部执行事实");
    const auto complete_after = RecoilClock::now() + backend_hold;
    wait_for([&] { return RecoilClock::now() >= complete_after; }, "实际后端延迟达到本场景下限");
    mouse->release_move = true;
    wait_for([&] { return worker.execution_log().records.size() == 1; }, "真实Worker记录执行和ACK");
    worker.stop();
    const auto record = worker.execution_log().records.front();
    const auto control = record.backend_called_at;
    const auto completed = record.receipt.completed_at;
    const auto backend_ms = std::chrono::duration<double,std::milli>(completed-control).count();
    const int delay_ms = static_cast<int>(std::ceil(backend_ms)) + 15;
    const auto effect = control + std::chrono::milliseconds(delay_ms);
    std::cout << "late actual K=" << backend_ms << " D=" << delay_ms << " C-P="
              << std::chrono::duration<double,std::milli>(control-record.intent.planned_at).count() << '\n';
    const auto after = ledger->snapshot(std::max(RecoilClock::now(), effect + 1ms));
    check(record.backend_called && record.receipt.status == RecoilReceiptStatus::ACKNOWLEDGED &&
          record.intent.dx_counts == 6 && record.intent.dy_counts == 0 &&
          after.complete && after.events.size() == 1 && mouse->calls == 1,
          "真实Worker恰好执行一次并发布健康账本，不通过丢失事件获得零库存");
    check(record.intent.planned_at == record.firing_started_at + 16ms && control - record.intent.planned_at >= 60ms,
          "曲线计划P必须保留16ms绝对偏移，同时实际提交C确实迟到");
    check(completed >= control + backend_hold && delay_ms <= 100 && control-record.intent.planned_at > 100ms,
          "使用实测后端区间校准D=ceil(K)+15，且迟到大于允许的D上界；调度超预算不可当通过");

    AimConfig config; config.min_confirmed_hits = 1; config.control_delay_ms = static_cast<float>(delay_ms);
    config.max_delay_compensation_ms = 100; config.enable_prediction = false;
    config.enable_delay_compensation = true; config.acquisition_range_percent = 100;
    config.counts_per_pixel_x = config.counts_per_pixel_y = .5f;
    config.soft_zone_radius_percent = 0;
    Aim aim(config);
    AimFrame previous;
    std::uint64_t identity = 0;
    float previous_camera = 0;
    unsigned mismatches = 0, pending_samples = 0, effected_samples = 0;
    const auto origin = before.covered_until - 160ms;
    auto frame_at = [&](RecoilTime observed, RecoilTime aim_control, const ExternalMotionWindow& window, bool verify) {
        const float camera = observed >= effect ? 12.0f : 0.0f; // 独立plant：6count / 0.5count每source像素。
        const float world = 180 + 100 * std::chrono::duration<float>(observed - origin).count();
        const float center = world - camera;
        AimFrame frame; frame.sequence = previous.sequence + 1; frame.observation_epoch = 1;
        frame.captured_at = observed; frame.control_at = aim_control;
        frame.roi_width = frame.roi_height = 320; frame.control_center_x = frame.control_center_y = 160;
        frame.lock_active = true; frame.external_motion = window;
        frame.detections = {{center-40,141.1f,center+40,195.1f,.95f,0}};
        if (previous.sequence) frame.background_motion_x = {AimBackgroundMotionStatus::VALID,
            previous.sequence,frame.sequence,previous.captured_at,observed,1,-(camera-previous_camera),1,0,2};
        const auto result = aim.process(frame);
        if (!identity && result.has_target) identity = result.target.track_id;
        check(result.status == AimStatus::SUCCESS && result.has_target && identity != 0 &&
              result.target.track_id == identity && result.target.state == TrackState::CONFIRMED &&
              result.target.matched_observation_valid && !result.target.predicted, "迟到链逐帧保持同一实测目标");
        if (previous.sequence) check(result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED,
                                     "迟到链逐帧消费真实同源背景");
        if (!verify && previous.sequence > 20)
            check(result.control.residual_role_x && std::abs(result.control.execution_unseen_command_x_counts) < .001,
                  "发送前的真实账本在Aim中必须是零未见库存");
        if (verify) {
            check(result.control.residual_role_x, "迟到库存必须由真实Aim执行误差角色消费");
            const double expected = observed < effect ? 6 : 0;
            if (expected) ++pending_samples; else ++effected_samples;
            if (std::abs(result.control.execution_unseen_command_x_counts - expected) > .001) ++mismatches;
            std::cout << "late Kmin=" << backend_hold.count() << " O-C="
                      << std::chrono::duration<double,std::milli>(observed-control).count()
                      << " true_unseen=" << expected << " aim_unseen="
                      << result.control.execution_unseen_command_x_counts << '\n';
        }
        check(aim.record_backend_completed_command(frame.sequence, aim_control, 0, 0), "Aim自身以真实零回执隔离外部库存");
        previous = frame; previous_camera = camera;
    };
    for (int n = 0; n < 40; ++n) frame_at(origin + n*4ms, origin + n*4ms + 1ms, before, false);
    // 使用完成后的不可变真实账本做确定性源时间回放，覆盖C+D之前、恰好到达和之后。
    std::vector<int> offsets;
    for (int offset = 0; offset < delay_ms; offset += 4) offsets.push_back(offset);
    offsets.insert(offsets.end(), {delay_ms-1, delay_ms, delay_ms+1, delay_ms+4});
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    for (int offset : offsets) {
        const auto observed = control + std::chrono::milliseconds(offset);
        const auto aim_control = completed + 1ms + std::chrono::milliseconds(offset);
        frame_at(observed, aim_control, ledger->snapshot(aim_control), true);
    }
    check(pending_samples == offsets.size()-3 && pending_samples > 1 && effected_samples == 3,
          "必须检查非空预计效果前后与边界样本");
    check(mismatches == 0, "迟到但刚执行的Recoil命令必须保留到实际C+D，不能按曲线P提前出库");
    check(after.events.front().issued_at == control, "Worker外部账本使用实际提交C并保留独立计划P");
}

void test_humanizer_conservation_and_aim_recoil_assist() {
    // 1. 验证 Schema 2 人手画像解析与零均值严格位移守恒
    const auto parsed = recoil::detail::parse_human_recoil_profile(nlohmann::json::parse(
        R"({"schema":2,"recoil_profile":{"straightness_p50":0.92,"micro_jitter_std_p50":0.35,"recommended_slew_match_ratio":1.18}})"));
    check(parsed.loaded && std::fabs(parsed.slew_match_ratio - 1.18) < 1e-6, "Schema2人手压枪画像解析正确");
    recoil::detail::RecoilHumanizer humanizer(parsed, 1234567ULL);
    int raw_sum_x = 0, raw_sum_y = 0, hum_sum_x = 0, hum_sum_y = 0;
    bool observed_jitter = false;
    for (int i = 0; i < 60; ++i) {
        const int orig_x = (i % 3 == 0) ? 3 : -2;
        const int orig_y = 4;
        int dx = orig_x, dy = orig_y;
        humanizer.apply(1, dx, dy, i == 59);
        raw_sum_x += orig_x; raw_sum_y += orig_y;
        hum_sum_x += dx; hum_sum_y += dy;
        if (dx != orig_x || dy != orig_y) observed_jitter = true;
    }
    check(observed_jitter, "高密度多子步曲线确实叠加了温和微拟人抖动");
    check(hum_sum_x == raw_sum_x && hum_sum_y == raw_sum_y, "RecoilHumanizer全弹匣累计位移严格守恒");
    check(humanizer.debt_x() == 0 && humanizer.debt_y() == 0, "末步结束挂账必须归零");

    // 2. 验证压枪占Y期间纯粹正交铁律：
    //    - 即使残留开启旧 recoil_y_assist_enabled，recoil_y_owned==true 期间 dy_counts 必须恒为 0；
    //    - 起压 90ms 平滑过渡横向增益至 0.78x，扫射转火大偏移放宽至 0.92x；
    //    - 顶边截断 (y1 <= 4.0f) 依靠 X 重叠保持同一轨迹不断锁，且 max_lost_frames 放宽至 20；
    //    - 收枪后 150ms Y 轴软恢复斜坡。
    AimConfig cfg;
    cfg.min_confirmed_hits = 1;
    cfg.control_delay_ms = 0.0f;
    cfg.enable_prediction = cfg.enable_delay_compensation = false;
    cfg.max_counts_per_frame = 14.0f;
    cfg.counts_per_pixel_x = 0.5f;
    cfg.counts_per_pixel_y = 0.5f;
    cfg.smoothing = 0.5f;
    cfg.recoil_y_assist_enabled = true; // 残留开启也不得污染 Y 轴
    cfg.recoil_y_deadzone_pixels = 14.0f;
    cfg.recoil_y_gain = 0.25f;
    cfg.recoil_y_max_counts_per_frame = 2.0f;
    cfg.recoil_x_transfer_threshold_pixels = 28.0f;
    cfg.recoil_x_transfer_max_counts_per_frame = 7.0f;
    cfg.recoil_human_slew_match_ratio = 1.15f;
    Aim aim(cfg);

    const auto t0 = RecoilClock::now();
    // 帧1：小竖直偏移 + 大横向转火偏移（+80px）
    AimFrame f1;
    f1.sequence = 1; f1.observation_epoch = 1; f1.captured_at = f1.control_at = t0;
    f1.roi_width = f1.roi_height = 320; f1.control_center_x = f1.control_center_y = 160;
    f1.lock_active = true; f1.recoil_y_owned = true;
    f1.detections = {{220, 145, 260, 185, 0.95f, 0}}; // center (240, 165) => dx=+80, dy=+5
    const auto r1 = aim.process(f1);
    check(r1.status == AimStatus::SUCCESS && r1.has_command, "转火帧Aim输出成功");
    check(r1.command.dx_counts > 3, "大偏移扫射转火横向限幅高于窄窗3 counts");
    check(r1.command.dy_counts == 0, "压枪占Y期间dy_counts必须恒为0");

    // 帧2：大幅竖直高低差（目标下蹲偏低 +55px）——即使 recoil_y_assist_enabled=true，Y 也必须恒为 0
    AimFrame f2 = f1;
    f2.sequence = 2; f2.captured_at = f2.control_at = t0 + 8ms;
    f2.detections = {{145, 195, 185, 235, 0.95f, 0}}; // center (165, 215) => dy=+55
    const auto r2 = aim.process(f2);
    check(r2.status == AimStatus::SUCCESS && r2.has_target, "高低差帧Aim保持跟踪");
    check(r2.command.dy_counts == 0, "压枪占Y铁律：即使存在大高低差且配置残留开关，dy_counts也必须恒为0");

    // 3. 验证压枪顶边截断保追踪与 20 帧丢框容忍、90ms 起压平滑过渡及收枪 150ms Y 软恢复
    AimConfig ortho_cfg;
    ortho_cfg.min_confirmed_hits = 1;
    ortho_cfg.control_delay_ms = 0.0f;
    ortho_cfg.enable_prediction = ortho_cfg.enable_delay_compensation = false;
    ortho_cfg.max_counts_per_frame = 14.0f;
    ortho_cfg.counts_per_pixel_x = 0.5f;
    ortho_cfg.counts_per_pixel_y = 0.5f;
    ortho_cfg.smoothing = 1.0f;
    ortho_cfg.target_transition_ms = 0.0f;
    ortho_cfg.deadzone_pixels = 0.0f;
    ortho_cfg.max_lost_frames = 8;
    ortho_cfg.body_aim_height_ratio = 0.5f;
    ortho_cfg.human_trajectory_enabled = true;
    ortho_cfg.human_arc_strength = 0.0f;
    ortho_cfg.human_micro_jitter_scale = 0.0f;

    // 起压 0ms vs 95ms 横向增益对比（同横向误差 16px）
    {
        Aim early_aim(ortho_cfg);
        AimFrame fe;
        fe.sequence = 1; fe.observation_epoch = 1; fe.captured_at = fe.control_at = t0;
        fe.roi_width = fe.roi_height = 320; fe.control_center_x = fe.control_center_y = 160;
        fe.lock_active = true; fe.recoil_y_owned = true;
        fe.detections = {{156, 120, 196, 220, 0.95f, 0}}; // cx=176 => dx=+16px
        const auto re0 = early_aim.process(fe);
        check(re0.has_command && re0.command.dy_counts == 0, "起压首帧X有输出且Y=0");
        for (int k = 1; k <= 12; ++k) {
            fe.sequence = 1 + k;
            fe.captured_at = fe.control_at = t0 + std::chrono::milliseconds(k * 8);
            const auto rek = early_aim.process(fe);
            check(rek.command.dy_counts == 0, "起压90ms过渡期间Y必须持续为0");
            if (k == 12) {
                check(std::fabs(rek.control.proportional_x_counts) < std::fabs(re0.control.proportional_x_counts),
                      "压枪90ms后横向P增益平滑过渡至0.78x（低于0ms初始增益）");
            }
        }
    }

    // 顶边截断（y1 <= 4.0f）与压枪期 20 帧失锁保持 + 收枪 150ms Y 软恢复
    {
        Aim clip_aim(ortho_cfg);
        AimFrame fc;
        fc.sequence = 1; fc.observation_epoch = 1; fc.captured_at = fc.control_at = t0;
        fc.roi_width = fc.roi_height = 320; fc.control_center_x = fc.control_center_y = 160;
        fc.lock_active = true; fc.recoil_y_owned = true;
        fc.detections = {{150, 100, 190, 240, 0.95f, 0}}; // 完整框 h=140
        const auto r_init = clip_aim.process(fc);
        check(r_init.has_target, "建立初始目标轨迹");
        const auto base_id = r_init.target.track_id;

        // 压枪下压导致目标滑出顶边：y1=0, y2=45 (高度骤减但X高度重叠)
        fc.sequence = 2; fc.captured_at = fc.control_at = t0 + 8ms;
        fc.detections = {{155, 0, 195, 45, 0.95f, 0}};
        const auto r_clip = clip_aim.process(fc);
        check(r_clip.has_target && r_clip.target.track_id == base_id && r_clip.command.dy_counts == 0,
              "压枪顶边截断时必须保持同一track_id、继续X追踪且dy=0");

        // 连续丢框 12 帧（超过默认 max_lost_frames=8，但在压枪放宽 20 帧内）
        for (int lost = 0; lost < 12; ++lost) {
            ++fc.sequence;
            fc.captured_at += 4ms; fc.control_at += 4ms;
            fc.detections.clear();
            const auto r_lost = clip_aim.process(fc);
            check(r_lost.command.dy_counts == 0, "压枪丢框期间dy=0");
        }
        ++fc.sequence;
        fc.captured_at += 4ms; fc.control_at += 4ms;
        fc.detections = {{158, 0, 198, 50, 0.95f, 0}};
        const auto r_reacq = clip_aim.process(fc);
        check(r_reacq.has_target && r_reacq.target.track_id == base_id,
              "压枪期丢框12帧以内不得清轨（max_lost_frames放宽至20）");

        // 收枪归还 Y：释放后立即保持同轨近区误差，前几帧受 150ms 软恢复斜坡抑制（远小于满额 14 counts），
        // 按 4ms 帧率推进超过 150ms 后恢复完整输出
        fc.recoil_y_owned = false;
        ++fc.sequence;
        fc.captured_at += 4ms; fc.control_at += 4ms;
        fc.detections = {{158, 0, 198, 80, 0.95f, 0}}; // 同轨下拉恢复可见，误差 dy=-120px
        const auto r_rel_early = clip_aim.process(fc);
        check(std::abs(r_rel_early.command.dy_counts) <= 3,
              "刚收枪瞬间Y受150ms软恢复斜坡抑制（<=3 counts），不得猛拉满额14 counts");

        AimResult r_rel_full = r_rel_early;
        for (int step = 0; step < 42; ++step) {
            ++fc.sequence;
            fc.captured_at += 4ms; fc.control_at += 4ms;
            r_rel_full = clip_aim.process(fc);
        }
        check(std::abs(r_rel_full.command.dy_counts) > std::abs(r_rel_early.command.dy_counts) &&
                  std::abs(r_rel_full.command.dy_counts) >= 5,
              "收枪超过150ms后Y轴恢复更大完整控制输出");
    }
    // 压枪期连杀换靶快速衔接 & 近距大框平滑自适应回归：
    {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.control_delay_ms = 0.0f;
        cfg.enable_prediction = false;
        cfg.enable_delay_compensation = false;
        cfg.max_counts_per_frame = 14.0f;
        cfg.deadzone_pixels = 1.0f;
        cfg.soft_zone_radius_percent = 0.0f;
        cfg.body_aim_height_ratio = 0.5f;
        cfg.counts_per_pixel_x = 0.45f;
        cfg.counts_per_pixel_y = 0.45f;
        cfg.smoothing = 0.45f;
        cfg.target_transition_ms = 100.0f;
        cfg.human_trajectory_enabled = false;
        Aim aim_transfer(cfg);
        Aim aim_normal(cfg);
        const auto t0 = RecoilClock::now();
        std::uint64_t seq = 0;

        auto make_frame = [&](std::uint64_t s, RecoilTime t, bool recoil_owned, std::vector<Detection> dets) {
            AimFrame f;
            f.sequence = s;
            f.observation_epoch = 1;
            f.captured_at = f.control_at = t;
            f.roi_width = f.roi_height = 320;
            f.control_center_x = f.control_center_y = 160;
            f.lock_active = true;
            f.ease_first_activation = false;
            f.recoil_y_owned = recoil_owned;
            f.detections = std::move(dets);
            return f;
        };

        // 先稳定锁定左侧目标 10 帧（使 recoil_owned 完成 90ms 稳态过渡）
        for (int i = 0; i < 10; ++i) {
            const auto ts = t0 + std::chrono::milliseconds(4 * (++seq));
            aim_transfer.process(make_frame(seq, ts, true, {{115, 130, 145, 200, 0.95f, 0}}));
            auto cold_frame = make_frame(seq, ts, true, {{115, 130, 145, 200, 0.95f, 0}});
            cold_frame.lock_active = false;
            aim_normal.process(cold_frame);
        }
        // 比较同在 recoil_y_owned=true 增益下的两种起步：
        // - aim_transfer：由左目标击杀换靶至右目标（触发 0.55x 快速衔接斜坡，55ms）；
        // - aim_normal：由未锁定冷启动至右目标（常规 100ms 斜坡）。
        int transfer_dx_sum = 0;
        int cold_dx_sum = 0;
        for (int i = 0; i < 4; ++i) {
            const auto ts = t0 + std::chrono::milliseconds(4 * (++seq));
            const auto rt = aim_transfer.process(make_frame(seq, ts, true, {{200, 130, 230, 200, 0.95f, 0}}));
            const auto rn = aim_normal.process(make_frame(seq, ts, true, {{200, 130, 230, 200, 0.95f, 0}}));
            check(rt.command.dy_counts == 0, "压枪换靶期间dy必须恒为0");
            transfer_dx_sum += std::abs(rt.command.dx_counts);
            cold_dx_sum += std::abs(rn.command.dx_counts);
        }
        check(transfer_dx_sum > 0 && transfer_dx_sum > cold_dx_sum,
              "压枪期连杀换靶必须比常规100ms斜坡更快衔接且无旧目标反向积分拖尾");

        // 近距大框 (>48% ROI高) 平滑自适应响应对比中远距小框（静止目标隔离，避免瞬移速度前馈顶死限幅）：
        {
            AimConfig smooth_cfg = cfg;
            smooth_cfg.target_transition_ms = 0.0f;
            smooth_cfg.output_slew_counts_per_second = 0.0f;
            smooth_cfg.max_counts_per_frame = 20.0f;
            smooth_cfg.counts_per_pixel_x = 0.50f;
            smooth_cfg.smoothing = 0.38f;
            const Detection close_box{158, 50, 218, 270, 0.95f, 0};   // h=220/320=0.6875 > 0.48, center=(188,160)
            const Detection far_box{173, 125, 203, 195, 0.95f, 0};    // h=70/320=0.21875 <= 0.48, center=(188,160)
            Aim aim_close(smooth_cfg), aim_far(smooth_cfg);
            // 第 1 帧 lock_active=false 建立 controller_has_history=true；第 2~4 帧接管进入 effective_smoothing 滤波分支。
            auto f_init_c = make_frame(1, t0 + 4ms, false, {close_box});
            auto f_init_f = make_frame(1, t0 + 4ms, false, {far_box});
            f_init_c.lock_active = false;
            f_init_f.lock_active = false;
            (void)aim_close.process(f_init_c);
            (void)aim_far.process(f_init_f);
            int close_dx_sum = 0;
            int far_dx_sum = 0;
            for (int i = 2; i <= 4; ++i) {
                const auto ts = t0 + std::chrono::milliseconds(4 * i);
                const auto rc = aim_close.process(make_frame(static_cast<std::uint64_t>(i), ts, false, {close_box}));
                const auto rf = aim_far.process(make_frame(static_cast<std::uint64_t>(i), ts, false, {far_box}));
                close_dx_sum += std::abs(rc.command.dx_counts);
                far_dx_sum += std::abs(rf.command.dx_counts);
            }
            check(close_dx_sum > far_dx_sum && far_dx_sum > 0,
                  ("近距大框在多帧 EMA 滤波分支中必须比中远距小框更快响应 (close=" +
                      std::to_string(close_dx_sum) + ", far=" + std::to_string(far_dx_sum) + ")").c_str());

            // 当配置 smoothing > 0.78 时，贴脸大框不得反向将其压低到 0.78。
            AimConfig high_cfg = smooth_cfg;
            high_cfg.smoothing = 0.85f;
            Aim aim_high_close(high_cfg), aim_high_far(high_cfg);
            (void)aim_high_close.process(f_init_c);
            (void)aim_high_far.process(f_init_f);
            int high_close_dx_sum = 0;
            int high_far_dx_sum = 0;
            for (int i = 2; i <= 4; ++i) {
                const auto ts = t0 + std::chrono::milliseconds(4 * i);
                const auto rc = aim_high_close.process(make_frame(static_cast<std::uint64_t>(i), ts, false, {close_box}));
                const auto rf = aim_high_far.process(make_frame(static_cast<std::uint64_t>(i), ts, false, {far_box}));
                high_close_dx_sum += std::abs(rc.command.dx_counts);
                high_far_dx_sum += std::abs(rf.command.dx_counts);
            }
            check(high_close_dx_sum == high_far_dx_sum && high_close_dx_sum > 0,
                  "smoothing > 0.78 时贴脸大框不得反向压低响应");
        }
    }
}
}
int main() {
    LogConfig config; config.enable_console = config.enable_file = config.enable_ringbuf = false;
    Log::init(config);
    try { test_live_worker_handoff(); test_late_worker_issue_time(5ms); test_late_worker_issue_time(15ms);
        test_humanizer_conservation_and_aim_recoil_assist();
        Log::shutdown(); std::cout << "aim_recoil_integration_tests passed\n"; }
    catch (const std::exception& error) { Log::shutdown(); std::cerr << error.what() << '\n'; return 1; }
}
