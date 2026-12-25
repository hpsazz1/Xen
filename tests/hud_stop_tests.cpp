#include "auto_stop/hud_stop.h"
#include "auto_stop/stop_driver_internal.h"
#include <cmath>
#include <iostream>

namespace {
int failures = 0;
constexpr std::int64_t ms = 1000000, base = 1000000000;
void expect(bool ok, const char* message) { if (!ok) { ++failures; std::cerr << message << '\n'; } }
struct Fixture {
    HudStopController core;
    WasdInputHistory history;
    WasdMotionIntent input;
    std::uint64_t sequence = 0;
    void observe(std::uint8_t mask, std::int64_t time) {
        input = history.observe(mask, 1, ++sequence, time);
        core.observe(input, time);
    }
    void start(std::uint8_t mask = 8) { observe(0, base); observe(mask, base + ms); }
    AutoStopDecision ack(std::int64_t time) {
        auto d = core.decision(); return core.acknowledge(d.request_id, d.command_id, d.desired_mask, time);
    }
    AutoStopDecision brake(std::int64_t time) {
        core.request(1, time); ack(time); return ack(time);
    }
};
void lateral_release_after_overlap_contracts() {
    // 第五段录像按接收时间回放。124 从前次归还起算，镜像仅交换 A/D。
    struct Trial { std::int64_t held, pair, switched, released, pressed, request, ack; };
    constexpr Trial cases[] = {
        {-885958500, -375111100, -367100600, -59055400, -39145700, -24237900, -22089700},
        {-871314600, -385379000, -381382100, -69438600, -39427300, -23926600, -21911200},
        {-386173700, -278740200, -224729800, -6745400, 0, 0, 0},
    };
    for (const auto& c : cases) for (const std::uint8_t key : {2, 8}) {
        Fixture f;
        f.observe(0, base + c.held - ms);
        f.observe(key, base + c.held);
        f.observe(10, base + c.pair);
        f.observe(key ^ 10, base + c.switched);
        expect(!f.input.history_valid && !f.core.idle_for_trigger(base + c.switched),
            "重叠后的单键不得伪造完整历史或免制动");
        f.observe(0, base + c.released);
        expect(f.input.history_valid && !f.core.idle_for_trigger(base + c.released),
            "已解除横向重叠再全松，仍应保留单向滑行量");
        const auto velocity = f.core.telemetry().velocity[1];
        expect((key == 8 ? velocity < 0 : velocity > 0) && !f.core.telemetry().seeded,
            "全松沿用末段运动方向，不能直接重置或按键重建满速");
        if (c.pressed) {
            f.observe(key, base + c.pressed);
            auto zero = f.core.request(1, base + c.request);
            expect(zero.phase == AutoStopPhase::WAITING_ACK && zero.desired_mask == 0,
                "全松重按后的新请求仍需先发零报告");
            auto brake = f.ack(base + c.ack);
            expect(brake.phase == AutoStopPhase::WAITING_ACK && brake.desired_mask == key,
                "短暂重按未越零时按剩余运动方向制动");
        } else {
            expect(!f.core.idle_for_trigger(base) && f.core.idle_for_trigger(base + 500 * ms),
                "松键后不能立即免制动，自然归零后恢复");
        }
    }
    for (const std::uint8_t key : {2, 8}) {
        Fixture f; f.start(key);
        f.observe(10, base + 350 * ms);
        f.observe(key ^ 10, base + 360 * ms);
        f.observe(0, base + 365 * ms);
        expect((key == 8 ? 1 : -1) * f.core.telemetry().velocity[1] > 0 &&
            !f.core.idle_for_trigger(base + 366 * ms),
            "极短反向后全松仍保留原方向，不能将最后按键当作速度");
        Fixture gap; gap.start(key);
        gap.observe(10, base + 350 * ms);
        gap.observe(key ^ 10, base + 360 * ms);
        const auto broken = gap.history.observe(0, 1, gap.sequence + 2, base + 365 * ms, true, true);
        gap.core.observe(broken, base + 365 * ms);
        expect(!gap.core.idle_for_trigger(base + 900 * ms), "缺口不能沿用重叠横量取得免制动资格");
    }
}
void lateral_overlap_contracts() {
    // 第三段录像，纳秒相对 DOWN。保留接收边沿和 ACK 间隔，只压缩重复同键报告。
    struct Turn {
        std::int64_t held, both, switched, request, masked_ack, returned, next, zero_ack;
        double expected;
    };
    constexpr Turn turns[] = {
        {-549166000, -111203600, -95210100, -94017800, -91667000, -89145800, -89112200, -87079100, -0.87517605},
        {-474644900, -111677500, -93699200, -109300300, -107168300, -91045000, -90575900, -88556400, -0.91357835},
        {-505962600, -109132700, -95130200, -96694600, -94524200, -91299500, -91263700, -89068400, -0.9241816},
        {-480134000, -147066900, -119160400, -94018900, -91974300, -89122200, -89090700, -87114200, -0.5143861},
    };
    for (const auto& t : turns) for (const std::uint8_t next : {2, 8}) {
        Fixture f;
        f.observe(0, base - 600000000);
        f.observe(next ^ 10, base + t.held);
        f.observe(10, base + t.both);
        // 安装窗口用只读游标复核。正式游标到归还时才提供接管期间的新方向。
        if (t.switched <= t.request) {
            f.observe(next, base + t.switched);
            expect(f.core.request(1, base + t.request).phase == AutoStopPhase::INVALID,
                "旧请求只能屏蔽，不能直接制动");
        } else {
            f.input = f.history.observe(next, 1, ++f.sequence, base + t.switched);
        }
        expect(f.core.restart_after_cleanup(f.input, base + t.returned, base + t.masked_ack),
            "重叠解除且清理已确认");
        const auto zero = f.core.request(2, base + t.next);
        expect(zero.phase == AutoStopPhase::WAITING_ACK && zero.desired_mask == 0,
            "新请求必须先确认独立零报告");
        const auto counter = f.ack(base + t.zero_ack);
        const double expected = next == 8 ? t.expected : -t.expected;
        expect(counter.phase == AutoStopPhase::WAITING_ACK && counter.desired_mask == next &&
            !f.core.telemetry().seeded && std::abs(f.core.telemetry().velocity[1] - expected) < 1e-7,
            "短暂重叠换向尚有旧向余速，屏蔽期间只应自然衰减");
    }
    {
        Fixture f; f.start(2);
        f.observe(10, base + 301 * ms);
        f.observe(8, base + 321 * ms);
        expect(f.core.restart_after_cleanup(f.input, base + 621 * ms, base + 620 * ms) &&
            f.brake(base + 623 * ms).desired_mask == 2 && !f.core.telemetry().seeded,
            "改按D足够久后模型已经越零，不能固定沿用旧方向");
    }
    {
        Fixture f; f.start(2);
        f.observe(10, base + 301 * ms);
        f.observe(8, base + 321 * ms);
        expect(f.core.restart_after_cleanup(f.input, base + 391 * ms, base + 390 * ms) &&
            f.core.defer_target_brake(base + 392 * ms) && !f.core.defer_target_brake(base + 420 * ms),
            "余速进入原裕度时暂缓，越零后按实际新方向恢复");
    }
    {
        Fixture f; f.start(8);
        f.observe(10, base + 301 * ms);
        f.observe(2, base + 351 * ms);
        f.observe(2, base + 481 * ms);
        f.observe(10, base + 751 * ms);
        f.observe(8, base + 767 * ms);
        expect(!f.input.history_valid && f.core.restart_after_cleanup(f.input, base + 773 * ms,
            base + 770 * ms) && f.brake(base + 775 * ms).desired_mask == 8 &&
            !f.core.telemetry().seeded, "两次重叠间无全松，须按最后一次换向前的余速制动");
    }
    for (int bad = 0; bad < 4; ++bad) {
        Fixture f; f.start(2);
        f.observe(10, base + 301 * ms);
        if (bad == 0) ++f.sequence;
        f.observe(8, base + 321 * ms);
        const auto ack = base + (bad == 1 ? 320 : bad == 2 ? 332 : 325) * ms;
        const bool ok = f.core.restart_after_cleanup(f.input, base + 330 * ms, bad == 3 ? 0 : ack);
        expect(!ok || (f.core.telemetry().seeded && f.core.telemetry().velocity[1] == 1),
            "序号缺口、早于边沿、晚于归还或缺少零应答时不能沿用重叠历史");
    }
}
void trigger_idle_model_contracts() {
    {
        Fixture f;
        expect(!f.core.idle_for_trigger(base), "未同步不能免制动");
        f.observe(0, base);
        expect(f.core.idle_for_trigger(base), "最初真实全松及模型真零立即免制动，不添加固定等待");
        expect(!f.core.idle_for_trigger(0) && !f.core.idle_for_trigger(base - 1), "非法或回退时刻不能免制动");
        expect(f.core.idle_for_trigger(base), "只读无效查询不能污染健康模型");
    }
    {
        Fixture f; f.start(1);
        const auto released = base + 251 * ms;
        f.observe(0, released);
        const auto before = f.core.telemetry().velocity;
        const auto command = f.core.decision().command_id;
        expect(!f.core.idle_for_trigger(released + 104 * ms), "长按W全松104ms仍有自然滑行量，不得以零键免制动");
        expect(!f.core.idle_for_trigger(released + 399 * ms), "自然减速尚未到两轴零时持续拒绝");
        expect(f.core.idle_for_trigger(released + 400 * ms), "既有归一化自然减速归零后无需补反向即可免制动");
        expect(f.core.telemetry().velocity == before && f.core.decision().command_id == command,
            "查询不得修改积分时间、速度或生成新反向命令");
        f.observe(0, released + 10 * ms);
        expect(f.core.decision().phase == AutoStopPhase::IDLE &&
            !f.core.idle_for_trigger(released + 104 * ms), "未来查询不得跨过队列中稍早真实输入并污染积分顺序");
    }
    {
        Fixture f; f.start(8);
        const auto released = base + 11 * ms;
        f.observe(0, released);
        expect(!f.core.idle_for_trigger(released + 21 * ms) &&
            f.core.idle_for_trigger(released + 23 * ms), "短按按真实dt和当前模型量更早归零，不能固定等400ms");
    }
    {
        Fixture f; f.start(1);f.observe(9, base + 191 * ms);
        const auto released = base + 201 * ms;f.observe(0, released);
        expect(!f.core.idle_for_trigger(released + 23 * ms) &&
            f.core.idle_for_trigger(released + 400 * ms), "对角输入必须两轴自然归零，短轴停止不替代长轴");
    }
    {
        Fixture f; f.start();auto d=f.brake(base + 51 * ms);
        expect(!f.core.idle_for_trigger(base + 1000 * ms), "活动或仍接管输出时不能借未来模型零量免制动");
        f.core.tick(d.axis_deadline_ns[1]);d=f.ack(d.axis_deadline_ns[1]);
        f.core.tick(d.completion_ready_ns);
        const auto zero=f.history.observe(0,1,++f.sequence,d.completion_ready_ns);
        expect(f.core.resume_after_masked_hold(zero,d.completion_ready_ns) &&
            f.core.idle_for_trigger(d.completion_ready_ns + 15 * ms), "已完成制动并清理后残余裕度迅速自然归零");
    }
    {
        Fixture f;f.start();auto invalid=f.input;invalid.sequence+=2;
        f.core.observe(invalid,base + 10 * ms);
        expect(!f.core.idle_for_trigger(base + 1000 * ms), "输入缺口失信后自然时间流逝不能恢复资格");
        AutoStopConfig config;config.shot_after_release_ms=-1;HudStopController bad(config);
        WasdInputHistory history;bad.observe(history.observe(0,1,1,base),base);
        expect(!bad.idle_for_trigger(base), "非法时序配置不能由初始零模型获取资格");
    }
    {
        AutoStopConfig config;config.experimental_hud_model=false;detail::StopDriver h40(config);
        expect(h40.idle_for_trigger(base), "H40兼容路径保持原有免制动策略");
    }
}

// 合成标定只用于测试阈值分支，不代表训练场实测值。
struct Calibrated {
    HudSpeedShadowContext context;
    Fixture f;
    explicit Calibrated(int stable = 65, std::uint8_t mask = 8) {
        AutoStopConfig config;
        config.experimental_hud_model = config.calibrated_speed_shadow = true;
        config.ak47_stable_speed = stable;
        f.core = HudStopController(config);
        context.input_valid = context.weapon_valid = true;
        context.max_player_speed = 215;
        context.accurate_speed = 73;
        context.weapon = {true, true, 1, "ak47", 7, true};
        f.observe(0, base);
        update(0);
        update(1);
        update(301);
        f.observe(mask, base + 301 * ms);
    }
    std::int64_t update(int offset) {
        const auto now = base + offset * ms;
        f.core.update_speed_shadow(context, now);
        return now;
    }
};
void threshold_coast_contracts() {
    for (std::uint8_t key : {2, 8}) {
        Calibrated sample(65, key);
        auto& f = sample.f;
        const auto first = f.core.request(1, sample.update(341));
        expect(first.phase == AutoStopPhase::WAITING_ACK && first.desired_mask == 0,
            "低速横移仍须先发全松并等应答");
        const auto settling = f.ack(sample.update(343));
        expect(settling.phase == AutoStopPhase::SETTLING && settling.desired_mask == 0 &&
            settling.completion_ready_ns == base + 361 * ms && f.core.telemetry().ak47_threshold_used,
            "AK 在实测档减五以内，首条零应答开始等待，免反向");
        expect(f.core.tick(base + 361 * ms - 1).phase == AutoStopPhase::SETTLING,
            "免反向保留完整的释放后等待");
        auto done = f.core.tick(base + 361 * ms);
        expect(done.phase == AutoStopPhase::COMPLETE_ESTIMATED && !done.fire_permitted,
            "免反向也仅报告估计完成");
    }
}

void threshold_brake_contracts() {
    for (std::uint8_t key : {2, 8}) {
        Calibrated sample(65, key);
        auto& f = sample.f;
        auto braking = f.brake(sample.update(411));
        expect(braking.phase == AutoStopPhase::BRAKING && braking.desired_mask == (key ^ 10),
            "超过实测档位仍须反向应答");
        const auto deadline = braking.axis_deadline_ns[1];
        auto before = f.core.tick(sample.update(418));
        expect(before.phase == AutoStopPhase::BRAKING && before.axis_deadline_ns[1] == deadline,
            "尚未达到目标保持原制动期限");
        expect(f.core.tick(sample.update(429)).phase == AutoStopPhase::BRAKING &&
            f.core.speed_shadow_telemetry().horizontal_speed > 60 &&
            f.core.speed_shadow_telemetry().horizontal_speed < 65,
            "达到实测档尚未扣除五个单位，不得提前释放");
        auto release = f.core.tick(sample.update(432));
        expect(base + 432 * ms < deadline && release.phase == AutoStopPhase::WAITING_ACK &&
            release.desired_mask == 0 && f.core.telemetry().ak47_threshold_used,
            "速度回落到目标可在原期限前请求松开");
        expect(f.core.tick(base + 433 * ms).phase == AutoStopPhase::WAITING_ACK,
            "提前释放也须等待零应答");
        expect(f.ack(base + 433 * ms).completion_ready_ns == base + 451 * ms,
            "释放应答决定等待起点");
    }
}

void threshold_fallback_contracts() {
    for (int bad = 0; bad < 13; ++bad) {
        Calibrated sample(bad == 0 ? 0 : bad == 1 ? 5 : bad == 2 ? 74 : 65,
            bad == 3 ? 9 : bad == 4 ? 1 : 8);
        auto& f = sample.f;
        auto& context = sample.context;
        auto request = f.core.request(1, sample.update(341));
        expect(request.phase == AutoStopPhase::WAITING_ACK, "回退也须发初始零报告");
        if (bad == 5) context.weapon.canonical_id = "galil";
        if (bad == 6) context.walking = true;
        if (bad == 7) context.ducking = true;
        if (bad == 8) context.jump = true;
        if (bad == 9) ++context.weapon.generation;
        if (bad == 10) context.input_valid = false;
        if (bad == 12) context.direction_current = false;
        auto next = f.ack(bad == 11 ? base + 366 * ms : sample.update(343));
        expect(next.phase == AutoStopPhase::WAITING_ACK && next.desired_mask != 0 &&
            !f.core.telemetry().ak47_threshold_used, "未标定、非 AK 横移、过期或失信须保持原反向流程");
    }
    Calibrated sample;
    auto& f = sample.f;
    const auto start = f.brake(sample.update(411));
    sample.context.weapon.session_trusted = false;
    expect(f.core.tick(sample.update(432)).phase == AutoStopPhase::BRAKING,
        "制动期间来源失信不得提前释放");
    sample.context.weapon.session_trusted = true;
    expect(f.core.tick(sample.update(433)).phase == AutoStopPhase::BRAKING &&
        f.core.tick(start.axis_deadline_ns[1]).desired_mask == 0,
        "本次中途失信后只沿用原制动期限，不重复切换资格");
}

void threshold_cleanup_resets_shadow() {
    Calibrated sample(65, 8);
    auto& f = sample.f;
    const auto first = f.core.request(1, sample.update(341));
    expect(first.phase == AutoStopPhase::WAITING_ACK && first.desired_mask == 0,
        "清理复位夹具须先走阈值免反向");
    expect(f.ack(sample.update(343)).phase == AutoStopPhase::SETTLING,
        "阈值免反向须以首个零应答进入等待");
    expect(f.core.tick(base + 361 * ms).phase == AutoStopPhase::COMPLETE_ESTIMATED,
        "阈值免反向须在释放后等待结束时给出估计完成");
    expect(f.core.restart_after_cleanup(f.input, base + 361 * ms), "估计完成后应可重启控制器");
    for (int offset = 2; offset <= 40; offset += 2) sample.update(361 + offset);
    expect(!f.core.speed_shadow_telemetry().model_valid,
        "清理/回收后仍按住方向键不得沿用清理前影子，必须重新中性同步");
    const auto second = f.core.request(2, sample.update(401));
    expect(second.phase == AutoStopPhase::WAITING_ACK && second.desired_mask == 0,
        "清理后新请求仍须先发初始零报告");
    const auto next = f.ack(sample.update(403));
    expect(next.phase == AutoStopPhase::WAITING_ACK && next.desired_mask != 0 &&
        !f.core.telemetry().ak47_threshold_used,
        "清理后未重新同步中性输入前不得使用阈值免反向");
}

void speed_shadow_contracts() {
    {
        AutoStopConfig config;
        config.calibrated_speed_shadow = true;
        HudStopController core(config);
        WasdInputHistory history;
        const auto neutral = history.observe(0, 1, 1, base);
        core.observe(neutral, base);
        HudSpeedShadowContext context;
        context.input_valid = true;
        context.weapon_valid = true;
        context.max_player_speed = 215;
        context.accurate_speed = 73;
        core.update_speed_shadow(context, base);
        core.update_speed_shadow(context, base + ms);
        core.update_speed_shadow(context, base + 301 * ms);
        auto idle = core.speed_shadow_telemetry();
        expect(idle.enabled && idle.model_valid && idle.mode_stable &&
                   idle.horizontal_speed == 0.0 && idle.would_allow,
               "影子需等待初始模式窗口，随后静止速度满足阈值");
        auto moving = history.observe(1, 1, 2, base + 302 * ms);
        core.observe(moving, base + 302 * ms);
        core.update_speed_shadow(context, base + 312 * ms);
        const auto early = core.speed_shadow_telemetry();
        expect(early.model_valid && early.horizontal_speed < 73 && early.would_allow,
               "影子模型在阈值下给出只读速度资格");
        core.update_speed_shadow(context, base + 1000 * ms);
        const auto fast = core.speed_shadow_telemetry();
        expect(fast.model_valid && fast.horizontal_speed > 200 && !fast.would_allow,
               "影子模型超过阈值后不得给出速度资格");
        context.ducking = true;
        core.update_speed_shadow(context, base + 1001 * ms);
        const auto transition = core.speed_shadow_telemetry();
        expect(!transition.mode_stable && !transition.model_valid && !transition.would_allow &&
                   transition.horizontal_speed > 200,
               "Shift/Ctrl 边沿后的过渡窗口必须使影子失效且不瞬间钳速");
        core.update_speed_shadow(context, base + 1302 * ms);
        const auto settled = core.speed_shadow_telemetry();
        expect(settled.mode_stable && settled.model_valid &&
                   settled.horizontal_speed > 73.0 && settled.horizontal_speed <= 73.2 &&
                   !settled.would_allow,
               "Ctrl 稳定后影子速度仍高于整数阈值 73");
    }
    {
        AutoStopConfig config;
        HudStopController core(config);
        WasdInputHistory history;
        core.observe(history.observe(0, 1, 1, base), base);
        HudSpeedShadowContext context;
        context.input_valid = true;
        context.weapon_valid = true;
        context.max_player_speed = 215;
        context.accurate_speed = 73;
        core.update_speed_shadow(context, base + ms);
        expect(!core.speed_shadow_telemetry().enabled,
               "速度影子默认关闭且不影响旧急停路径");
    }
}
void initial_zero_ack_margin_contracts() {
    for (const std::uint8_t key : {2, 8}) {
        Fixture f; f.start(key);
        const auto released = base + 301 * ms;
        f.observe(0, released);
        // 释放 367ms 后归一速度约 0.0825（略高于 0.08 裕度），请求前不暂缓；
        // 零应答延迟 2ms 到达时速度自然衰减至约 0.0775（落入 [-0.08, 0.08]）。
        const auto req_at = released + 367 * ms;
        const auto ack_at = req_at + 2 * ms;
        expect(!f.core.defer_target_brake(req_at), "裕度外请求前不应暂缓");
        const auto zero = f.core.request(1, req_at);
        expect(zero.phase == AutoStopPhase::WAITING_ACK && zero.desired_mask == 0,
            "裕度外请求仍先发初始零报告");
        const auto settling = f.ack(ack_at);
        expect(settling.phase == AutoStopPhase::SETTLING && settling.desired_mask == 0 &&
            !f.core.telemetry().ak47_threshold_used &&
            settling.completion_ready_ns == ack_at + 18 * ms,
            "零应答落入原裕度时应进入 SETTLING 等待，不返回 INVALID 且不伪报 AK 阈值");
        expect(std::abs(f.core.telemetry().velocity[1]) <= 0.08 &&
            !f.core.telemetry().seeded,
            "零应答落入原裕度应保留自然衰减后的速度，不重建满速");
        expect(f.core.tick(settling.completion_ready_ns - 1).phase == AutoStopPhase::SETTLING,
            "释放后等待未到不得提前完成");
        const auto done = f.core.tick(settling.completion_ready_ns);
        expect(done.phase == AutoStopPhase::COMPLETE_ESTIMATED && !done.fire_permitted,
            "等待结束后进入估计完成且不直接授权开火");
        auto zero_input = f.history.observe(0, 1, ++f.sequence, settling.completion_ready_ns);
        expect(f.core.resume_after_masked_hold(zero_input, settling.completion_ready_ns) &&
            !f.core.telemetry().seeded && std::abs(f.core.telemetry().velocity[1]) <= 0.08,
            "完成后归还应保持自然速度而不是重建满速");
    }
    // 零应答到达时速度仍在裕度外，仍必须发出反向脉冲。
    for (const std::uint8_t key : {2, 8}) {
        Fixture f; f.start(key);
        const auto req_at = base + 301 * ms;
        expect(f.core.request(1, req_at).desired_mask == 0, "满速请求仍先发零报告");
        const auto reverse = f.ack(req_at + 2 * ms);
        expect(reverse.phase == AutoStopPhase::WAITING_ACK && reverse.desired_mask == (key ^ 10),
            "裕度外零应答必须继续发出反向脉冲");
    }
}
}
int main() {
    initial_zero_ack_margin_contracts();
    lateral_release_after_overlap_contracts();
    lateral_overlap_contracts();
    trigger_idle_model_contracts();
    speed_shadow_contracts();
    threshold_coast_contracts();
    threshold_brake_contracts();
    threshold_fallback_contracts();
    threshold_cleanup_resets_shadow();
    constexpr double kMargin = 0.08;
    constexpr double kInvSqrt2 = 0.7071067811865475244;
    for (const int hold : {30, 50, 250}) {
        Fixture f; f.start();
        auto d = f.brake(base + (1 + hold) * ms);
        const double speed = std::min(1.0, hold * .0055);
        const double excess = std::max(0.0, speed - kMargin);
        const auto duration = std::int64_t(std::ceil(excess / 14 * 1e9));
        expect(d.phase == AutoStopPhase::BRAKING && d.desired_mask == 2, "反向来自模型，零ACK之后才制动");
        expect(std::abs(d.axis_deadline_ns[1] - (base + (1 + hold) * ms + duration)) <= 1, "短长按留裕度制动时长不同");
        expect(std::abs(f.core.telemetry().planned_ms[1] - excess / 14 * 1000) < 1e-8, "遥测计划留出反拉裕度且不等于固定H40");
        auto wrong = f.core.acknowledge(999, d.command_id, 0, base + 500 * ms);
        expect(wrong.phase == d.phase, "错误ACK不推进模型");
        f.core.tick(d.axis_deadline_ns[1]);
        auto up = f.ack(d.axis_deadline_ns[1]);
        expect(up.phase == AutoStopPhase::SETTLING, "UP ACK后独立等待18ms");
        expect(f.core.tick(up.completion_ready_ns - 1).phase == AutoStopPhase::SETTLING, "18ms尚未到不能完成");
        const auto done = f.core.tick(up.completion_ready_ns);
        expect(done.phase == AutoStopPhase::COMPLETE_ESTIMATED && !done.fire_permitted, "完成仅估计");
        expect(f.core.resume_after_masked_hold(f.input, up.completion_ready_ns), "清理归还可接当前持续物理键");
        const auto again = f.core.request(2, up.completion_ready_ns + 10 * ms);
        expect(again.phase == AutoStopPhase::WAITING_ACK && again.desired_mask == 0, "归还后新积分新计划");
    }
    {
        Fixture f; f.start(); auto d = f.brake(base + 251 * ms);
        f.core.tick(d.axis_deadline_ns[1]);
        d = f.ack(d.axis_deadline_ns[1] + 20 * ms);
        const double residual = f.core.telemetry().velocity[1];
        expect(residual < -.05, "迟到20ms UP ACK保留反向残余");
        f.core.tick(d.completion_ready_ns);
        const double decayed = f.core.telemetry().velocity[1];
        expect(std::abs(decayed - (residual + .045)) < 1e-8, "18ms等待按2.5自然衰减，不强制归零");
        auto current = f.input;
        current.sequence += 5; current.received_at_ns = d.completion_ready_ns;
        expect(f.core.restart_after_cleanup(current, d.completion_ready_ns) &&
            f.core.telemetry().velocity[1] == decayed && !f.core.telemetry().seeded,
            "健康清理跨报告保留剩余量");
    }
    {
        Fixture f; f.start(1); f.observe(9, base + 101 * ms);
        auto d = f.brake(base + 121 * ms);
        expect(d.desired_mask == 6 && d.axis_deadline_ns[0] > d.axis_deadline_ns[1], "逐轴不同deadline");
        const auto longer = d.axis_deadline_ns[0];
        const auto shorter = d.axis_deadline_ns[1];
        auto part = f.core.tick(shorter);
        expect(part.desired_mask == 4, "仅到期横轴释放");
        part = f.ack(shorter + ms);
        expect(part.axis_deadline_ns[0] == longer, "部分释放ACK不能重置另一轴deadline");
        auto zero = f.core.tick(longer);
        expect(zero.desired_mask == 0 && zero.phase == AutoStopPhase::WAITING_ACK, "另一轴独立到期");
        f.ack(longer + 5 * ms);
        expect(std::abs(f.core.telemetry().velocity[0]) > 0, "迟到UP ACK积分实际旧mask，不伪造零速度");
    }
    {
        Fixture f; f.start(); auto d = f.core.request(1, base + 51 * ms);
        const auto before = f.core.telemetry().velocity;
        f.core.acknowledge(1, d.command_id + 1, 0, base + 60 * ms);
        expect(f.core.telemetry().velocity == before, "错误command不积分");
        f.ack(base + 52 * ms);
        auto reverse = f.core.decision();
        f.core.acknowledge(1, d.command_id, 0, base + 80 * ms);
        expect(f.core.decision().command_id == reverse.command_id, "重复zero ACK不得误认后续ACK");
        f.ack(base + 53 * ms);
        f.observe(2, base + 54 * ms);
        expect(f.core.decision().phase == AutoStopPhase::CANCELLED, "AD换向取消现计划");
        expect(f.core.restart_after_cleanup(f.input, base + 55 * ms), "清理ACK允许连续方向重建");
        expect(f.core.request(2, base + 56 * ms).phase == AutoStopPhase::WAITING_ACK, "清理后不继承旧完成");
    }
    {
        Fixture f; f.start(); f.observe(10, base + 31 * ms);
        expect(f.core.decision().phase == AutoStopPhase::INVALID, "冲突使模型失效");
        f.observe(8, base + 32 * ms);
        expect(f.core.restart_after_cleanup(f.input, base + 33 * ms), "冲突解除连续方向显式清理重建");
        expect(f.core.telemetry().seeded && f.core.telemetry().velocity[1] == 1, "不可信历史保守上界seed可追溯");
        expect(f.core.request(1, base + 33 * ms).phase == AutoStopPhase::WAITING_ACK, "seed仍完整零ACK流程");
    }
    {
        Fixture f; f.observe(8, base);
        expect(f.core.request(1, base + 100 * ms).phase == AutoStopPhase::INVALID, "首次持键不可伪造零初值");
    }
    {
        Fixture f; f.start(); f.observe(0, base + 51 * ms);
        auto d = f.core.request_manual_release(1, 8, base + 51 * ms);
        expect(d.phase == AutoStopPhase::WAITING_ACK && d.desired_mask == 0, "手动松键仍按剩余模型制动");
        f.ack(base + 51 * ms); d = f.ack(base + 51 * ms);
        expect(d.phase == AutoStopPhase::BRAKING && d.desired_mask == 2, "手动松键非固定H40");
    }
    for (int bad = 0; bad < 5; ++bad) {
        Fixture f; f.start(); auto intent = f.input;
        if (bad == 0) intent.sequence += 2;
        if (bad == 1) intent.received_at_ns = base + 50 * ms;
        if (bad == 2) { intent.held_mask = 2; intent.horizontal = -1; }
        if (bad == 3) ++intent.epoch;
        if (bad == 4) intent.input_continuous = false;
        f.core.observe(intent, base + 10 * ms);
        expect(f.core.request(1, base + 11 * ms).phase == AutoStopPhase::INVALID, "缺口未来同序换键换代失信拒绝");
    }
    {
        Fixture f; f.start(); auto d = f.brake(base + 51 * ms);
        f.core.tick(base + 52 * ms);
        f.input = f.history.observe(8, 1, ++f.sequence, base + 51 * ms);
        f.core.observe(f.input, base + 52 * ms);
        expect(f.core.decision().phase == AutoStopPhase::BRAKING, "同键迟到仅更新连续性不回拨模型");
        f.core.cancel(1, base + 53 * ms);
        expect(f.core.restart_after_cleanup(f.input, base + 54 * ms), "取消后清理持续键可恢复");
    }
    {
        // 斜向满速归一与防反拉回归：W+D 满速应归一到 1/sqrt(2)，双轴制动约 44.8ms 而非 71.4ms
        Fixture f; f.start(9); auto d = f.brake(base + 251 * ms);
        const double expected_ms = (kInvSqrt2 - kMargin) / 14.0 * 1000.0;
        expect(d.phase == AutoStopPhase::BRAKING && d.desired_mask == 6, "斜向W+D应给S+A反向");
        expect(std::abs(f.core.telemetry().planned_ms[0] - expected_ms) < 0.05 &&
            std::abs(f.core.telemetry().planned_ms[1] - expected_ms) < 0.05,
            "斜向满速按1/sqrt(2)归一并留裕度，避免多拉21ms反移");
        // 单轴满速叠加2ms释放过冲时不得越零反向移动
        Fixture ov; ov.start(8); auto od = ov.brake(base + 251 * ms);
        ov.core.tick(od.axis_deadline_ns[1]);
        ov.ack(od.axis_deadline_ns[1] + 2 * ms);
        expect(ov.core.telemetry().velocity[1] >= 0.0, "2ms释放过冲不应越零反向加速");
        // 极小速度(<=0.08，如10ms轻点)不再发出多余反向脉冲
        Fixture held; held.start(8);
        const auto original = held.core.decision().command_id;
        expect(held.core.defer_target_brake(base + 15 * ms) &&
            !held.core.defer_target_brake(base + 16 * ms) &&
            held.core.decision().command_id == original && !held.core.telemetry().seeded,
            "连续短按在原裕度内暂缓，越界后可制动，查询不申请命令或重建");
        held.observe(0, base + 11 * ms);
        expect(!held.core.defer_target_brake(base + 12 * ms) &&
            held.core.idle_for_trigger(base + 34 * ms),
            "预判不能推进正式时间，较早的松键事件仍须按原时刻衰减");
        Fixture tiny; tiny.start(8);
        expect(tiny.core.request(1, base + 11 * ms).phase == AutoStopPhase::INVALID,
            "低于制动裕度的极微移速不发反向脉冲");
        AutoStopController h40;
        WasdInputHistory history;
        h40.observe(history.observe(0, 1, 1, base), base);
        h40.observe(history.observe(8, 1, 2, base + ms), base + ms);
        auto fixed = h40.request(1, base + 251 * ms);
        fixed = h40.acknowledge(1, fixed.command_id, 0, base + 251 * ms);
        fixed = h40.acknowledge(1, fixed.command_id, fixed.desired_mask, base + 251 * ms);
        expect(fixed.axis_deadline_ns[1] - (base + 251 * ms) == 40 * ms &&
            fixed.axis_deadline_ns[1] != od.axis_deadline_ns[1], "参考控制与生产H40为两个不同模型");
    }
    {
        Fixture f; f.start(); auto d = f.brake(base + 51 * ms);
        f.core.tick(d.axis_deadline_ns[1]);
        d = f.ack(d.axis_deadline_ns[1]);
        f.core.tick(d.completion_ready_ns);
        auto current = f.input;
        current.sequence += 5; current.received_at_ns = d.completion_ready_ns;
        expect(f.core.resume_after_masked_hold(current, d.completion_ready_ns),
            "worker已逐事件验证后的cleanup快照允许跨序号");
        expect(f.core.telemetry().velocity[1] >= 0.0 && f.core.telemetry().velocity[1] <= kMargin && !f.core.telemetry().seeded,
            "正常屏蔽持键期间只按已ACK零输出积分，保留正裕度且不反向");
        current.sequence -= 1;
        expect(!f.core.restart_after_cleanup(current, d.completion_ready_ns + ms), "cleanup拒绝旧序号");
    }
    std::cout << "hud_stop_tests failures=" << failures << '\n';
    return failures ? 1 : 0;
}
