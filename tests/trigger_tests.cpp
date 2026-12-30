#include "trigger/trigger.h"

#include <iostream>
#include <limits>

namespace {
int failures = 0;
void expect(bool value, const char* message) {
    if (!value) { ++failures; std::cerr << message << '\n'; }
}
TriggerTime at(int ms) { return TriggerTime(std::chrono::milliseconds(1000 + ms)); }
TriggerConfig config() {
    TriggerConfig c;
    c.enabled = true; c.hold_virtual_key = 5;
    return c;
}
TriggerPermit permit(bool held = true) {
    TriggerPermit p;
    p.enabled = p.healthy = p.focused = p.armed = true; p.held = held;
    return p;
}
TriggerPermit context_permit(std::uint64_t generation, bool valid = true, bool held = true) {
    auto p = permit(held);
    p.context = {generation, true, valid};
    return p;
}
TriggerObservation frame(int ms, std::uint64_t sequence = 1) {
    TriggerObservation o;
    o.valid = o.timing_valid = true;
    o.epoch = 1; o.sequence = sequence; o.observed_at = at(ms);
    o.roi_width = o.roi_height = 300; o.center_x = o.center_y = 150;
    o.detections.push_back({100, 100, 200, 200, 0.9f, 0});
    return o;
}
void arm(TriggerController& controller, TriggerConfig c = config()) {
    expect(controller.configure(c), "合法配置应接纳");
    controller.tick(permit(false), at(0));
}
TriggerDecision ack(TriggerController& c, TriggerDecision d, int ms, TriggerReceiptStatus status = TriggerReceiptStatus::ACKNOWLEDGED) {
    return c.acknowledge({d.command_id, d.button_action, status, at(ms)}, at(ms));
}
void team_filter_epoch_and_cleanup() {
    TriggerConfig cfg = config(); cfg.fire_delay_ms = 0; cfg.fire_mode = TriggerFireMode::AUTOMATIC;
    TriggerController c; expect(c.configure(cfg), "阵营过滤配置合法");
    auto p = permit(false); p.context.team_filter_required = p.context.team_filter_valid = true;
    p.context.team_epoch = 1;
    c.tick(p, at(0)); p.held = true;
    auto old = frame(1); old.team_epoch = 1;
    auto down = c.observe(old, p, at(1));
    expect(down.button_action == TriggerButtonAction::DOWN, "同代敌方观察可开火"); ack(c, down, 2);
    p.context.team_epoch = 2;
    auto up = c.tick(p, at(3));
    expect(up.button_action == TriggerButtonAction::UP, "无新图时换边立即清理旧按下"); ack(c, up, 4);
    old = frame(130, 2); old.team_epoch = 1;
    expect(c.observe(old, p, at(130)).button_action == TriggerButtonAction::NONE &&
        c.snapshot().reason == TriggerReason::CONTEXT_CHANGED, "新阵营拒绝旧过滤观察");
    auto current = frame(131, 3); current.team_epoch = 2;
    down = c.observe(current, p, at(131));
    expect(down.button_action == TriggerButtonAction::DOWN, "换边只撤销旧目标不额外要求松键"); ack(c, down, 132);
    p.context.team_filter_valid = false;
    up = c.tick(p, at(133));
    expect(up.button_action == TriggerButtonAction::UP, "阵营过期立即释放旧按钮"); ack(c, up, 134);
    expect(c.observe(current, p, at(135)).button_action == TriggerButtonAction::NONE, "未知阵营不能续用旧候选");
    p.context.team_filter_valid = true; p.context.team_epoch = 3;
    c.tick(p, at(260)); current = frame(261, 4); current.team_epoch = 3;
    expect(c.observe(current, p, at(261)).button_action == TriggerButtonAction::DOWN, "新可信代际可持键恢复");
    TriggerController disabled; arm(disabled, cfg);
    current = frame(1); current.team_epoch = 99;
    expect(disabled.observe(current, permit(), at(1)).button_action == TriggerButtonAction::DOWN,
        "未启用过滤保持旧观察语义");
}
void geometry_and_timing() {
    TriggerController c; arm(c);
    auto o = frame(1);
    expect(c.observe(o, permit(), at(1)).snapshot.phase == TriggerPhase::QUALIFYING, "当前身体内域可独立开始驻留");
    expect(c.tick(permit(), at(20)).button_action == TriggerButtonAction::NONE, "不能提前消耗延迟");
    auto down = c.tick(permit(), at(21));
    expect(down.button_action == TriggerButtonAction::DOWN, "身体合格不等头部或Aim锁定");
    ack(c, down, 23);
    auto up = c.tick(permit(), at(43));
    expect(up.button_action == TriggerButtonAction::UP, "无新图也按回执起算点射释放");
    ack(c, up, 44);
    auto newer = frame(45, 2);
    c.observe(newer, permit(), at(45));
    expect(c.tick(permit(), at(65)).snapshot.reason == TriggerReason::COOLDOWN, "重进域不能消除冷却");
    newer = frame(130, 3); c.observe(newer, permit(), at(130));
    expect(c.tick(permit(), at(150)).button_action == TriggerButtonAction::DOWN, "新帧和冷却共同满足后点射");

    TriggerConfig fast = config(); fast.fire_delay_ms = 0;
    TriggerController boundary; arm(boundary, fast);
    o = frame(1); o.center_x = 175;
    expect(boundary.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN, "矩形数学边界包含");
    TriggerController outside; arm(outside, fast); o.center_x = 175.01f;
    expect(outside.observe(o, permit(), at(1)).button_action == TriggerButtonAction::NONE, "不添加框外epsilon");
    TriggerController clipped; arm(clipped, fast); o = frame(1); o.detections[0].x1 = 0;
    expect(clipped.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN, "检测器裁剪到ROI边界的有效框仍可开火");
    TriggerController unknown; arm(unknown, fast); o = frame(1); o.detections[0].class_id = 42;
    expect(unknown.observe(o, permit(), at(1)).snapshot.reason == TriggerReason::NO_CANDIDATE, "未知类别不能自动泛化");
    TriggerController stale; arm(stale, fast); o = frame(1); o.uncertainty = std::chrono::milliseconds(40);
    expect(stale.observe(o, permit(), at(11)).snapshot.reason == TriggerReason::STALE, "年龄上界包括时钟不确定性");
    TriggerController nan; arm(nan, fast); o = frame(1); o.detections[0].x1 = std::numeric_limits<float>::quiet_NaN();
    expect(nan.observe(o, permit(), at(1)).button_action == TriggerButtonAction::NONE, "NaN框必须拒绝");
}

void randomized_action_timing() {
    auto cfg=config(); cfg.random_timing_enabled=true;
    cfg.fire_delay_ms=0; cfg.max_observation_age_ms=5000;
    for (int run=0;run<64;++run) {
        TriggerController c; arm(c,cfg);
        const auto start=c.observe(frame(1),permit(),at(1));
        const int wait=start.snapshot.sampled_fire_delay_ms;
        expect(wait>=45 && wait<=65,"随机按下等待最终须在45–65ms内");
        expect(start.button_action==TriggerButtonAction::NONE,"随机首发不能绕过等待");
        if (wait<45 || wait>65) continue;
        for (int time=2;time<1+wait;++time) {
            const auto tick=c.tick(permit(),at(time));
            expect(tick.button_action==TriggerButtonAction::NONE &&
                tick.snapshot.sampled_fire_delay_ms==wait,"重复tick不提前开火或重抽等待");
        }
        const auto down=c.tick(permit(),at(1+wait));
        expect(down.button_action==TriggerButtonAction::DOWN,"抽样截止时刻可按下");
        ack(c,down,2+wait);
        const auto up=c.tick(permit(),at(2+wait+cfg.press_duration_ms));
        expect(up.button_action==TriggerButtonAction::UP,"随机模式不延长按住时长");
        const int released=3+wait+cfg.press_duration_ms;
        const auto cleared=ack(c,up,released);
        const int gap=cleared.snapshot.sampled_release_interval_ms;
        expect(gap>=120 && gap<=180,"松开间隔最终须在120–180ms内");
        if (gap<120 || gap>180) continue;
        c.observe(frame(released+1,2),permit(),at(released+1));
        expect(c.tick(permit(),at(released+gap-1)).button_action==TriggerButtonAction::NONE,
               "UP确认后完整松开间隔内不能再按下");
        expect(c.tick(permit(),at(released+gap)).button_action==TriggerButtonAction::DOWN,
               "随机首发等待与松开间隔并行，不额外串联另一段等待");
    }
    TriggerController canceled; arm(canceled,cfg);
    canceled.observe(frame(1),permit(),at(1));
    canceled.tick(permit(false),at(2));
    expect(canceled.tick(permit(),at(100)).button_action==TriggerButtonAction::NONE,
           "松键取消随机待发，不在稍后补发");
    TriggerController held; arm(held,cfg);
    held.observe(frame(1),permit(),at(1));
    const auto down=held.tick(permit(),at(66)); ack(held,down,67);
    expect(held.tick(permit(false),at(68)).button_action==TriggerButtonAction::UP,
           "松键立即弹起，不等待随机松开间隔");
    cfg.require_stop=cfg.allow_estimated_stop=true;
    for (bool late_stop : {false,true}) {
        TriggerController stopped; arm(stopped,cfg);
        auto p=permit();
        const auto pending=stopped.observe(frame(1),p,at(1));
        const int wait=pending.snapshot.sampled_fire_delay_ms;
        const int ready=late_stop ? 90 : 1+wait;
        expect(stopped.tick(p,at(ready)).button_action==TriggerButtonAction::NONE,
               "随机等待结束仍不得跳过急停资格");
        p.stop_estimated_qualified=true; p.estimated_stop_request_id=70;
        const auto down=stopped.tick(p,at(ready));
        expect(down.button_action==TriggerButtonAction::DOWN,
               "急停与随机等待并行，到齐后不再串联等待");
        ack(stopped,down,ready+1);
        p.stop_estimated_qualified=false;
        expect(stopped.tick(p,at(ready+2)).button_action==TriggerButtonAction::UP,
               "急停资格失效立即UP，不等按住或随机间隔");
    }
    cfg.require_stop=cfg.allow_estimated_stop=false;
    TriggerController weapon; expect(weapon.configure(cfg),"随机武器配置合法");
    auto p=permit(false);
    p.context={1,true,true,true,true,20,500};
    weapon.tick(p,at(0)); p.held=true;
    weapon.observe(frame(1),p,at(1));
    auto weapon_down=weapon.tick(p,at(66)); ack(weapon,weapon_down,67);
    auto up=weapon.tick(p,at(87)); ack(weapon,up,88);
    weapon.observe(frame(89,2),p,at(89));
    expect(weapon.tick(p,at(566)).button_action==TriggerButtonAction::NONE &&
           weapon.tick(p,at(567)).button_action==TriggerButtonAction::DOWN,
           "随机松开间隔不能缩短既有武器DOWN间隔下限");
}
void roi_clipped_detection_bounds() {
    auto cfg = config(); cfg.fire_delay_ms = 0;
    cfg.body_width_percent = cfg.body_height_percent = 100;
    for (int edge = 0; edge < 5; ++edge) {
        TriggerController c; arm(c, cfg);
        auto o = frame(1);
        if (edge == 0 || edge == 4) o.detections[0].x1 = 0;
        if (edge == 1 || edge == 4) o.detections[0].y1 = 0;
        if (edge == 2 || edge == 4) o.detections[0].x2 = 300;
        if (edge == 3 || edge == 4) o.detections[0].y2 = 300;
        expect(c.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN,
            "四边贴边及全ROI身体框均遵循检测器闭区间裁剪契约");
    }
    for (int invalid = 0; invalid < 8; ++invalid) {
        TriggerController c; arm(c, cfg);
        auto o = frame(1);
        if (invalid == 0) o.detections[0].x1 = -.01f;
        if (invalid == 1) o.detections[0].y1 = -.01f;
        if (invalid == 2) o.detections[0].x2 = 300.01f;
        if (invalid == 3) o.detections[0].y2 = 300.01f;
        if (invalid == 4) o.detections[0].x1 = std::numeric_limits<float>::quiet_NaN();
        if (invalid == 5) o.detections[0].x2 = o.detections[0].x1;
        if (invalid == 6) o.detections[0].y2 = o.detections[0].y1;
        if (invalid == 7) o.detections[0].x2 = o.detections[0].x1 - 1;
        expect(c.observe(o, permit(), at(1)).snapshot.reason == TriggerReason::NO_CANDIDATE,
            "包含ROI边界不放行真越界、NaN、零面积或反向框");
    }
}
void full_detection_bounds() {
    auto cfg = config(); cfg.fire_delay_ms = 0;
    cfg.body_width_percent = cfg.body_height_percent = 100;
    cfg.head_width_percent = cfg.head_height_percent = 100;
    // 最近报告的身体仍完整包围准星；框内角部也必须与急停矩形判据一致。
    auto o = frame(1); o.center_x = 160; o.center_y = 160;
    o.detections = {{133.3125f, 134.5f, 175.1875f, 240.25f, .9f, 0}};
    TriggerController body; arm(body, cfg);
    expect(body.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN,
        "实际身体框内准星不额外等待中心驻留");
    TriggerController corner; arm(corner, cfg);
    o.center_x = o.detections[0].x2; o.center_y = o.detections[0].y2;
    expect(corner.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN,
        "完整有效矩形角部与急停使用相同范围");
    TriggerController outside; arm(outside, cfg); o.center_x += .01f;
    expect(outside.observe(o, permit(), at(1)).button_action == TriggerButtonAction::NONE,
        "矩形外不因范围统一获得资格");
}
void configured_range() {
    auto cfg = config(); cfg.fire_delay_ms = 0;
    cfg.head_width_percent = cfg.head_height_percent = 100;
    cfg.body_width_percent = cfg.body_height_percent = 100;
    cfg.range_percent = 50;
    auto o = frame(1); o.center_x = 175.01f;
    TriggerController outside; arm(outside, cfg);
    expect(outside.observe(o, permit(), at(1)).button_action == TriggerButtonAction::NONE,
        "50%范围拒绝框内但位于中央一半以外的准星");
    o.center_x = 175; o.center_y = 175;
    TriggerController edge; arm(edge, cfg);
    expect(edge.observe(o, permit(), at(1)).button_action == TriggerButtonAction::DOWN,
        "50%范围包含中央矩形边角且不增加首发等待");
    for (const float invalid : {0.0f, 100.01f, std::numeric_limits<float>::quiet_NaN()}) {
        cfg.range_percent = invalid;
        expect(!valid_trigger_config(cfg), "范围必须有限且位于1到100%，不允许框外开火");
    }
}
void acknowledged_single_shot_can_leave_trigger_region() {
    auto cfg = config(); cfg.fire_delay_ms = 0; cfg.press_duration_ms = 60;
    cfg.max_observation_age_ms = 1000; cfg.body_width_percent = cfg.body_height_percent = 100;
    TriggerController c; arm(c, cfg);
    auto first = frame(1); first.detections = {{145,100,245,200,.9f,0}};
    auto down = c.observe(first, permit(), at(1));
    expect(down.button_action == TriggerButtonAction::DOWN, "范围内首发正常准入");
    ack(c, down, 2);
    auto outside = frame(20, 2); outside.detections = {{155,100,255,200,.9f,0}};
    auto held = c.observe(outside, permit(), at(20));
    expect(held.button_action == TriggerButtonAction::NONE && held.snapshot.phase == TriggerPhase::HELD &&
        held.snapshot.candidate_id == down.snapshot.candidate_id,
        "已ACK短点射的唯一原目标离域仍完成原按住时长");
    auto up = c.tick(permit(), at(62));
    expect(up.button_action == TriggerButtonAction::UP, "离域保持不延长原ACK起算的60ms期限");
    ack(c, up, 63);
    expect(c.tick(permit(), at(122)).button_action == TriggerButtonAction::NONE,
        "冷却结束不得复用离域观测再次开火");
    outside.sequence = 3; outside.observed_at = at(123);
    expect(c.observe(outside, permit(), at(123)).button_action == TriggerButtonAction::NONE,
        "新鲜但仍离域的原目标不能产生下一枪");
    first.sequence = 4; first.observed_at = at(124);
    expect(c.observe(first, permit(), at(124)).button_action == TriggerButtonAction::DOWN,
        "重新进入触发范围后才允许下一枪");
}
void acknowledged_shot_region_fallback_keeps_safety_boundaries() {
    for (int cause = 0; cause < 9; ++cause) {
        auto cfg = config(); cfg.fire_delay_ms = 0; cfg.press_duration_ms = 60;
        cfg.max_observation_age_ms = 1000; cfg.body_width_percent = cfg.body_height_percent = 100;
        if (cause == 5) cfg.fire_mode = TriggerFireMode::AUTOMATIC;
        TriggerController c; arm(c, cfg);
        auto first = frame(1); first.detections = {{145,100,245,200,.9f,0}};
        const auto down = c.observe(first, permit(), at(1));
        if (cause != 4) ack(c, down, 2);
        auto next = frame(20, 2); next.detections = {{155,100,255,200,.9f,0}};
        auto p = permit();
        if (cause == 0) next.detections.clear();
        if (cause == 1) next.detections.push_back({156,100,256,200,.8f,0});
        if (cause == 2) next.detections = {{205,100,295,200,.9f,0}};
        if (cause == 3) next.detections.push_back({100,100,170,200,.9f,0});
        if (cause == 6) p.focused = false;
        if (cause == 7) next.observed_at = at(-1000);
        if (cause == 8) p.held = false;
        const auto stopped = c.observe(next, p, at(20));
        expect(stopped.button_action == TriggerButtonAction::UP,
            "空框歧义换目标、未ACK、连续扫射、失焦过期松键均不能使用短点射离域保持");
    }
    auto cfg = config(); cfg.fire_delay_ms = 0; cfg.press_duration_ms = 60;
    cfg.max_observation_age_ms = 1000; cfg.body_width_percent = cfg.body_height_percent = 100;
    cfg.head_width_percent = cfg.head_height_percent = 100;
    TriggerController paired; arm(paired, cfg);
    auto first = frame(1);
    first.detections = {{145,100,245,220,.9f,0}, {170,110,190,140,.9f,1}};
    auto down = paired.observe(first, permit(), at(1)); ack(paired, down, 2);
    auto outside = frame(20, 2);
    outside.detections = {{155,100,255,220,.9f,0}, {180,110,200,140,.9f,1}};
    const auto held = paired.observe(outside, permit(), at(20));
    expect(held.button_action == TriggerButtonAction::NONE && held.snapshot.phase == TriggerPhase::HELD &&
        held.snapshot.candidate_id == down.snapshot.candidate_id,
        "唯一头身配对折叠为一个原目标，离域不被误判为多人歧义");
}
void association() {
    TriggerController c; arm(c);
    auto o = frame(1);
    o.detections = {{100, 40, 200, 220, 0.9f, 0}, {130, 50, 170, 90, 0.9f, 1}};
    // 准星保持固定：同一人物头域移动到准星，人体IoU仍唯一。
    c.observe(o, permit(), at(1));
    const auto id = c.snapshot().candidate_id;
    o.sequence = 2; o.observed_at = at(11);
    o.detections[1] = {130, 130, 170, 170, 0.9f, 1};
    c.observe(o, permit(), at(11));
    expect(c.snapshot().candidate_id == id, "唯一头身配对共享人物身份");
    expect(c.tick(permit(), at(21)).button_action == TriggerButtonAction::DOWN, "连续头身交接保留驻留");

    TriggerController ambiguous; arm(ambiguous);
    ambiguous.observe(frame(1), permit(), at(1));
    auto both = frame(11, 2); both.detections.push_back({101, 100, 201, 200, 0.8f, 0});
    ambiguous.observe(both, permit(), at(11));
    expect(ambiguous.tick(permit(), at(21)).button_action == TriggerButtonAction::NONE, "多人关联歧义须重计驻留");
    expect(ambiguous.tick(permit(), at(31)).button_action == TriggerButtonAction::DOWN, "歧义不永久排除当前几何合格域");
}
void permissions_and_receipts() {
    auto fast = config(); fast.fire_delay_ms = 0;
    TriggerController startup; expect(startup.configure(fast), "配置");
    expect(startup.observe(frame(1), permit(), at(1)).snapshot.reason == TriggerReason::WAIT_RELEASE, "启动已按住不能自动激活");
    TriggerController c; arm(c, fast);
    auto down = c.observe(frame(1), permit(), at(1));
    auto unknown = ack(c, down, 2, TriggerReceiptStatus::UNKNOWN);
    expect(unknown.button_action == TriggerButtonAction::UP && unknown.snapshot.faulted, "未知down不重发，执行释放并锁故障");
    expect(c.tick(permit(), at(3)).button_action == TriggerButtonAction::NONE, "故障不重复提交释放或down");
    ack(c, unknown, 4);
    expect(c.snapshot().faulted && !c.snapshot().button_may_be_down, "释放ACK清债但不自动解锁故障");
    expect(!c.configure(fast), "故障不能通过热更配置抹除");

    TriggerController lost; arm(lost, fast);
    down = lost.observe(frame(1), permit(), at(1));
    auto up = lost.cancel(TriggerReason::CANCELED, at(2));
    expect(up.button_action == TriggerButtonAction::UP, "在途down取消仍需释放");
    ack(lost, down, 3);
    expect(lost.snapshot().phase == TriggerPhase::UP_PENDING, "迟到down ACK不能使取消会话HELD");
    ack(lost, up, 4);
    lost.tick(permit(false), at(5));
    expect(lost.observe(frame(6, 2), permit(), at(6)).snapshot.reason == TriggerReason::COOLDOWN, "取消在途down保留保守冷却");

    TriggerController focus; arm(focus, fast);
    down = focus.observe(frame(1), permit(), at(1)); ack(focus, down, 2);
    auto p = permit(); p.focused = false;
    up = focus.tick(p, at(3));
    expect(up.button_action == TriggerButtonAction::UP, "失焦不等下一帧释放"); ack(focus, up, 4);
    expect(focus.observe(frame(5, 2), permit(), at(5)).snapshot.reason == TriggerReason::WAIT_RELEASE, "恢复前台仍需新人手边沿");

    TriggerController repeated; arm(repeated, fast);
    auto o = frame(1); down = repeated.observe(o, permit(), at(1)); ack(repeated, down, 2);
    expect(repeated.observe(o, permit(), at(3)).button_action == TriggerButtonAction::UP, "重复发布不能续命并须撤销持有");
}
void stop_and_automatic() {
    auto cfg = config(); cfg.require_stop = true; cfg.fire_delay_ms = 0; cfg.fire_mode = TriggerFireMode::AUTOMATIC;
    TriggerController c; arm(c, cfg);
    auto p = permit(); p.next_stop_request_id = 41;
    auto request = c.observe(frame(1), p, at(1));
    expect(request.stop_action == TriggerStopAction::REQUEST && request.stop_request_id == 41, "消费Runtime请求id一次");
    p.stop_request_id = 41; p.stop_observation_epoch = 1;
    p.stop_release_deadline = at(400); p.stop_expires_at = at(25);
    expect(c.tick(p, at(2)).button_action == TriggerButtonAction::NONE, "ESTIMATED false不能放行");
    p.stop_observed_qualified = true;
    auto down = c.tick(p, at(3));
    expect(down.button_action == TriggerButtonAction::DOWN, "同请求有效观测停稳可授予资格"); ack(c, down, 4);
    auto up = c.tick(p, at(25));
    expect(up.button_action == TriggerButtonAction::UP && up.stop_action == TriggerStopAction::CANCEL && up.stop_request_id == 41,
        "HELD中资格过期须释放再取消原急停");
    ack(c, up, 26);
    auto same_id = c.observe(frame(27, 2), p, at(27));
    expect(same_id.stop_action == TriggerStopAction::NONE, "取消后不能复用id续租");

    cfg.require_stop = false;
    TriggerController age; arm(age, cfg);
    down = age.observe(frame(1), permit(), at(1)); ack(age, down, 2);
    expect(age.tick(permit(), at(51)).button_action == TriggerButtonAction::UP, "Automatic无图到原有效期释放，worker tick不能延寿");
}
void weapon_context_cancels_qualification() {
    TriggerController c;
    expect(c.configure(config()), "上下文驻留配置");
    c.tick(context_permit(1, true, false), at(0));
    expect(c.observe(frame(1), context_permit(1), at(1)).snapshot.phase == TriggerPhase::QUALIFYING,
        "有效上下文及松键后允许新驻留");
    const auto changed = c.tick(context_permit(2), at(10));
    expect(changed.snapshot.region == TriggerRegion::NONE && changed.snapshot.reason == TriggerReason::CONTEXT_CHANGED,
        "QUALIFYING 换武器立即清除旧驻留");
    expect(c.observe(frame(11, 2), context_permit(2), at(11)).snapshot.reason == TriggerReason::WAIT_RELEASE,
        "换武器后保持许可键和新帧不能复活旧会话");
    c.tick(context_permit(2, true, false), at(12));
    expect(c.observe(frame(13, 3), context_permit(2), at(13)).snapshot.phase == TriggerPhase::QUALIFYING,
        "新上下文完整松键再按下可重新驻留");
    expect(c.tick(context_permit(2), at(32)).button_action == TriggerButtonAction::NONE &&
        c.tick(context_permit(2), at(33)).button_action == TriggerButtonAction::DOWN,
        "新会话重新等待完整全局延迟，不能沿用旧驻留");

    TriggerController heartbeat;
    expect(heartbeat.configure(config()), "心跳兼容配置");
    heartbeat.tick(context_permit(4, true, false), at(0));
    heartbeat.observe(frame(1), context_permit(4), at(1));
    const auto candidate = heartbeat.snapshot().candidate_id;
    heartbeat.observe(frame(10, 2), context_permit(4), at(10));
    expect(heartbeat.snapshot().candidate_id == candidate &&
        heartbeat.tick(context_permit(4), at(21)).button_action == TriggerButtonAction::DOWN,
        "同武器持续有效心跳保留驻留并正常开火");

    TriggerController manual; arm(manual);
    manual.observe(frame(1), permit(), at(1));
    auto disabled = permit(); disabled.context = {99, false, false};
    expect(manual.tick(disabled, at(21)).button_action == TriggerButtonAction::DOWN,
        "未要求 GSI 上下文时保留全局手动模式");
}
void weapon_context_invalidity_and_held_cleanup() {
    auto cfg = config(); cfg.fire_delay_ms = 0; cfg.fire_mode = TriggerFireMode::AUTOMATIC;
    TriggerController c;
    expect(c.configure(cfg), "上下文失效配置");
    c.tick(context_permit(1, true, false), at(0));
    auto down = c.observe(frame(1), context_permit(1), at(1));
    expect(down.button_action == TriggerButtonAction::DOWN, "失效回归先确认有效上下文确实能 DOWN");
    ack(c, down, 2);
    auto up = c.tick(context_permit(2, false), at(3));
    expect(up.button_action == TriggerButtonAction::UP && up.snapshot.reason == TriggerReason::CONTEXT_UNAVAILABLE,
        "HELD 上下文失效不等新图立即 UP");
    ack(c, up, 4);
    expect(c.observe(frame(5, 2), context_permit(3), at(5)).button_action == TriggerButtonAction::NONE &&
        c.tick(context_permit(3), at(6)).snapshot.reason == TriggerReason::WAIT_RELEASE,
        "来源恢复但仍持键不能自动重开");
    c.tick(context_permit(3, true, false), at(7));
    expect(c.observe(frame(130, 3), context_permit(3), at(130)).button_action == TriggerButtonAction::DOWN,
        "来源恢复并完成松键、新按下及冷却后可正常开火");

    cfg.require_stop = true;
    TriggerController strict;
    expect(strict.configure(cfg), "上下文取消急停配置");
    strict.tick(context_permit(7, true, false), at(0));
    auto p = context_permit(7); p.next_stop_request_id = 41;
    expect(strict.observe(frame(1), p, at(1)).stop_action == TriggerStopAction::REQUEST,
        "上下文有效时仍沿用原急停请求契约");
    p.stop_request_id = 41; p.stop_observation_epoch = 1; p.stop_observed_qualified = true;
    p.stop_expires_at = p.stop_release_deadline = at(400);
    down = strict.tick(p, at(2)); ack(strict, down, 3);
    p.context.generation = 8;
    up = strict.tick(p, at(4));
    expect(up.button_action == TriggerButtonAction::UP && up.stop_action == TriggerStopAction::CANCEL && up.stop_request_id == 41,
        "HELD 切枪同时释放旧按钮和取消原急停 id");
    ack(strict, up, 5, TriggerReceiptStatus::UNKNOWN);
    expect(strict.snapshot().faulted && strict.snapshot().button_may_be_down,
        "上下文变化引发的未知 UP 仍保留故障和清理责任");
    ack(strict, up, 6);
    expect(strict.snapshot().faulted && !strict.snapshot().button_may_be_down,
        "随后 UP ACK 只消债，不用新上下文解除故障");
}
}

void fire_disabled_preserves_qualification_and_stop() {
    auto cfg = config(); cfg.fire_enabled = false; cfg.fire_delay_ms = 0;
    TriggerController c; arm(c, cfg);
    auto d = c.observe(frame(1), permit(), at(1));
    expect(d.button_action == TriggerButtonAction::NONE && d.snapshot.reason == TriggerReason::FIRE_DISABLED &&
        d.snapshot.region == TriggerRegion::BODY && !d.snapshot.button_may_be_down && d.command_id == 0,
        "关闭开枪仍保留候选资格且不生成DOWN或按钮债务");
    expect(c.tick(permit(), at(2)).button_action == TriggerButtonAction::NONE, "调试等待不延迟补发DOWN");
    cfg.require_stop = true;
    TriggerController stopped; arm(stopped, cfg);
    auto p = permit(); p.next_stop_request_id = 41;
    d = stopped.observe(frame(1), p, at(1));
    expect(d.stop_action == TriggerStopAction::REQUEST && d.stop_request_id == 41 &&
        d.button_action == TriggerButtonAction::NONE, "关闭开枪仍请求急停");
    p.stop_request_id = 41; p.stop_observation_epoch = 1; p.stop_observed_qualified = true;
    p.stop_expires_at = p.stop_release_deadline = at(40);
    d = stopped.tick(p, at(2));
    expect(d.button_action == TriggerButtonAction::NONE && d.snapshot.reason == TriggerReason::FIRE_DISABLED,
        "即使停稳资格齐全关闭开枪仍无DOWN");
    d = stopped.tick(permit(false), at(3));
    expect(d.stop_action == TriggerStopAction::CANCEL && d.stop_request_id == 41,
        "调试模式松键仍取消急停");
    TriggerController active; auto enabled = cfg; enabled.require_stop = false; enabled.fire_enabled = true;
    arm(active, enabled);
    auto down = active.observe(frame(1), permit(), at(1)); ack(active, down, 2);
    expect(!active.configure(cfg), "切为不开枪不能绕过既有按钮债务");
    auto up = active.cancel(TriggerReason::CANCELED, at(3));
    expect(up.button_action == TriggerButtonAction::UP, "关闭前仍生成真实UP清理决策");
    ack(active, up, 4);
    expect(active.configure(cfg), "UP明确确认后才能应用不开枪配置");
}

void calibrated_speed_gate_contracts() {
    auto cfg = config();
    cfg.fire_delay_ms = 0;
    cfg.calibrated_speed_allow = true;
    TriggerController gated;
    arm(gated, cfg);
    auto permit_value = permit();
    permit_value.speed_gate_allow = false;
    auto blocked = gated.observe(frame(1), permit_value, at(1));
    expect(blocked.button_action == TriggerButtonAction::NONE &&
               blocked.snapshot.reason == TriggerReason::SPEED_GATE &&
               blocked.snapshot.speed_gate_required &&
               !blocked.snapshot.speed_gate_observed_allow,
           "P4-C 速度门禁未允许时不得开火并明确报告阻断原因");
    expect(gated.snapshot().candidate_id != 0,
           "速度门禁未放行只阻塞开火，不丢弃已取得的候选观察");
    permit_value.speed_gate_allow = true;
    auto allowed = gated.tick(permit_value, at(2));
    expect(allowed.button_action == TriggerButtonAction::DOWN &&
               allowed.snapshot.speed_gate_required &&
               allowed.snapshot.speed_gate_observed_allow,
           "速度门禁转为允许后沿用原候选开火");

    auto ungated_config = config();
    ungated_config.fire_delay_ms = 0;
    TriggerController ungated;
    arm(ungated, ungated_config);
    auto untracked = permit();
    untracked.speed_gate_allow = false;
    auto fired = ungated.observe(frame(1), untracked, at(1));
    expect(fired.button_action == TriggerButtonAction::DOWN &&
               !fired.snapshot.speed_gate_required &&
               fired.snapshot.speed_gate_observed_allow,
           "默认关闭 P4-C 时不得改变旧扳机开火语义");
}

void weapon_timing_submission_and_cleanup() {
    auto cfg = config(); cfg.fire_delay_ms = 0; cfg.max_observation_age_ms = 5000;
    auto p = context_permit(1); p.context.timing_required = p.context.timing_valid = true;
    p.context.shot_hold_ms = 60; p.context.fire_interval_ms = 600;
    const auto arm_weapon = [&](TriggerController& c) {
        expect(c.configure(cfg), "武器点射配置应通过");
        auto released = p; released.held = false; c.tick(released, at(0));
    };
    TriggerController c; arm_weapon(c);
    const auto down = c.observe(frame(1), p, at(1));
    expect(down.button_action == TriggerButtonAction::DOWN, "首发不等待虚构的武器间隔");
    c.acknowledge({down.command_id, down.button_action, TriggerReceiptStatus::ACKNOWLEDGED, at(11), at(3)}, at(11));
    expect(c.tick(p, at(70)).button_action == TriggerButtonAction::NONE, "按住60ms由ACK而非提交起算");
    auto up = c.tick(p, at(71));
    expect(up.button_action == TriggerButtonAction::UP, "ACK加60ms才请求松开");
    ack(c, up, 72);
    expect(c.observe(frame(602, 2), p, at(602)).snapshot.reason == TriggerReason::COOLDOWN,
        "提交3ms加600ms前不能下发第二次按下");
    auto second = c.tick(p, at(603));
    expect(second.button_action == TriggerButtonAction::DOWN, "下一DOWN取提交加间隔，不把ACK延迟叠加");

    TriggerController waiting; arm_weapon(waiting);
    auto d = waiting.observe(frame(1), p, at(1));
    waiting.acknowledge({d.command_id, d.button_action, TriggerReceiptStatus::ACKNOWLEDGED, at(11), at(3)}, at(11));
    up = waiting.tick(p, at(71));
    expect(waiting.observe(frame(650, 2), p, at(650)).button_action == TriggerButtonAction::NONE,
        "间隔虽到UP未确认仍不能新DOWN");
    ack(waiting, up, 651);
    d = waiting.tick(p, at(652));
    expect(d.button_action == TriggerButtonAction::DOWN && waiting.tick(p, at(652)).button_action == TriggerButtonAction::NONE,
        "延误后仅发一次，不能补发积压枪");

    TriggerController legacy; arm_weapon(legacy);
    d = legacy.observe(frame(1), p, at(1)); ack(legacy, d, 11);
    up = legacy.tick(p, at(71)); ack(legacy, up, 72);
    expect(legacy.observe(frame(603, 2), p, at(603)).button_action == TriggerButtonAction::NONE &&
        legacy.tick(p, at(611)).button_action == TriggerButtonAction::DOWN,
        "旧回执缺少提交时间时使用ACK保守兼容");

    TriggerController changed; arm_weapon(changed);
    d = changed.observe(frame(1), p, at(1));
    auto next = p; next.context.generation = 2; next.context.fire_interval_ms = 100;
    up = changed.tick(next, at(2));
    expect(up.button_action == TriggerButtonAction::UP, "在途换时序先清理旧DOWN");
    ack(changed, up, 3);
    next.held = false; changed.tick(next, at(4)); next.held = true;
    expect(changed.observe(frame(103, 2), next, at(103)).snapshot.reason == TriggerReason::COOLDOWN,
        "旧DOWN未确认时使用旧600ms快照，不被新100ms缩短");
    expect(changed.tick(next, at(603)).button_action == TriggerButtonAction::DOWN, "旧冷却完成后才采用新资料");

    TriggerController invalid; arm_weapon(invalid);
    auto invalid_p = p; invalid_p.context.shot_hold_ms = 601;
    expect(invalid.observe(frame(1), invalid_p, at(1)).snapshot.reason == TriggerReason::CONTEXT_UNAVAILABLE,
        "时序不合法拒绝开火，不能回退全局较短时序");
    TriggerController receipt_time; arm_weapon(receipt_time);
    d = receipt_time.observe(frame(1), p, at(1));
    auto rejected = receipt_time.acknowledge({d.command_id, d.button_action, TriggerReceiptStatus::ACKNOWLEDGED, at(3), at(4)}, at(4));
    expect(rejected.button_action == TriggerButtonAction::UP && rejected.snapshot.faulted,
        "提交晚于ACK的回执锁故障并清理");

    TriggerController protocol; arm_weapon(protocol);
    d = protocol.observe(frame(1), p, at(1));
    protocol.acknowledge({d.command_id,d.button_action,TriggerReceiptStatus::ACKNOWLEDGED,at(11),at(3),at(5)},at(11));
    expect(protocol.tick(p,at(64)).button_action == TriggerButtonAction::NONE &&
        protocol.tick(p,at(65)).button_action == TriggerButtonAction::UP,
        "点射60ms从协议ACK5ms起算，不叠加后端完成到11ms的延迟");
    for (const int invalid_ack : {2,12}) {
        TriggerController invalid_protocol; arm_weapon(invalid_protocol);
        d = invalid_protocol.observe(frame(1),p,at(1));
        rejected = invalid_protocol.acknowledge({d.command_id,d.button_action,TriggerReceiptStatus::ACKNOWLEDGED,
            at(11),at(3),at(invalid_ack)},at(11));
        expect(rejected.button_action == TriggerButtonAction::UP && rejected.snapshot.faulted,
            "协议ACK必须在提交和后端完成之间，否则故障清理");
    }

    cfg.fire_mode = TriggerFireMode::AUTOMATIC;
    TriggerController automatic; arm_weapon(automatic);
    d = automatic.observe(frame(1), invalid_p, at(1)); ack(automatic, d, 2);
    expect(d.button_action == TriggerButtonAction::DOWN && automatic.tick(invalid_p, at(62)).button_action == TriggerButtonAction::NONE &&
        automatic.tick(invalid_p, at(302)).button_action == TriggerButtonAction::UP,
        "连续扫射忽略点射资料且保留max_hold释放期限");
    TriggerController automatic_protocol; arm_weapon(automatic_protocol);
    d = automatic_protocol.observe(frame(1),invalid_p,at(1));
    automatic_protocol.acknowledge({d.command_id,d.button_action,TriggerReceiptStatus::ACKNOWLEDGED,at(11),at(3),at(5)},at(11));
    expect(automatic_protocol.tick(invalid_p,at(305)).button_action == TriggerButtonAction::NONE &&
        automatic_protocol.tick(invalid_p,at(311)).button_action == TriggerButtonAction::UP,
        "连续扫射仍从后端完成11ms起算300ms，不受点射协议ACK相位调整影响");
}

void estimated_stop_is_explicit_and_parallel() {
    auto cfg = config(); cfg.fire_delay_ms = 0; cfg.max_observation_age_ms = 5000;
    cfg.require_stop = cfg.allow_estimated_stop = true;
    TriggerController c; arm(c, cfg);
    auto p = permit(); p.next_stop_request_id = 41;
    auto d = c.observe(frame(1), p, at(1));
    expect(d.stop_action == TriggerStopAction::NONE && d.snapshot.reason == TriggerReason::STOP_UNVERIFIED,
        "估计策略缺少资格等待但不申请观察租约");
    p.stop_estimated_qualified = true; p.estimated_stop_request_id = 70;
    d = c.tick(p, at(2));
    expect(d.button_action == TriggerButtonAction::DOWN && d.snapshot.estimated_stop_request_id == 70,
        "显式估计策略记录独立request id后开火");
    ack(c, d, 3);
    auto up = c.tick(p, at(23));
    expect(c.tick(p, at(24)).snapshot.reason == TriggerReason::COMMAND_PENDING,
        "正常UP待确认不把已经清理的估计id误判为停稳失效");
    ack(c, up, 25);
    p.estimated_stop_request_id = 71;
    expect(c.observe(frame(120, 2), p, at(120)).snapshot.reason == TriggerReason::COOLDOWN,
        "新的独立急停已完成仍须等待上一发间隔");
    d = c.tick(p, at(123));
    expect(d.button_action == TriggerButtonAction::DOWN && d.stop_action == TriggerStopAction::NONE,
        "间隔与独立急停并行到期，不追加一段急停等待");
    ack(c, d, 124);
    p.stop_estimated_qualified = false;
    up = c.tick(p, at(125));
    expect(up.button_action == TriggerButtonAction::UP && up.stop_action == TriggerStopAction::NONE &&
        up.snapshot.reason == TriggerReason::STOP_EXPIRED, "HELD估计资格失效立刻UP且不取消不属于扳机的急停");

    cfg.allow_estimated_stop = false;
    TriggerController strict; arm(strict, cfg);
    p.stop_estimated_qualified = true;
    d = strict.observe(frame(1), p, at(1));
    expect(d.stop_action == TriggerStopAction::REQUEST && strict.tick(p, at(2)).button_action == TriggerButtonAction::NONE,
        "严格模式不能拿估计完成冒充观察停稳");
}

void blocked_status_does_not_alternate_with_observations() {
    TriggerController c; arm(c);
    auto p = permit(); p.focused = false;
    auto o = frame(1); o.timing_valid = false;
    for (int n = 1; n <= 20; ++n) {
        o.sequence = n; o.observed_at = at(n * 2);
        expect(c.observe(o, p, at(n * 2)).snapshot.reason == TriggerReason::PERMISSION,
            "焦点持续不满足时新帧不能覆盖为缺少时序");
        expect(c.tick(p, at(n * 2 + 1)).snapshot.reason == TriggerReason::PERMISSION,
            "观察与轮询报告同一持续许可阻断");
        expect(c.snapshot().permission_block == TriggerPermissionBlock::NOT_FOCUSED,
            "许可阻断明确指出源焦点");
    }
    p.focused = true; p.held = false;
    c.tick(p, at(42)); p.held = true;
    o.sequence = 21; o.observed_at = at(43);
    expect(c.observe(o, p, at(43)).snapshot.reason == TriggerReason::TIMING_UNAVAILABLE,
        "许可恢复后显示实际图像时序不足");
    expect(c.tick(p, at(44)).snapshot.reason == TriggerReason::TIMING_UNAVAILABLE,
        "没有新帧时不得把时序不足覆写为无候选");
    o = frame(45, 22);
    c.observe(o, p, at(45));
    expect(c.snapshot().permission_block == TriggerPermissionBlock::NONE &&
        c.snapshot().reason == TriggerReason::DELAY, "有效新帧清除旧时序失败并重新驻留");
}

void observation_epoch_preserves_healthy_hold() {
    // 相机测量重建只淘汰旧观测，不撤销此前健康释放建立的输入许可。
    TriggerController qualifying; arm(qualifying);
    qualifying.observe(frame(1), permit(), at(1));
    const auto old_candidate = qualifying.snapshot().candidate_id;
    auto rebuilt = frame(10, 2); rebuilt.epoch = 2;
    auto decision = qualifying.observe(rebuilt, permit(), at(10));
    expect(decision.snapshot.reason == TriggerReason::DELAY &&
        decision.snapshot.candidate_id != old_candidate,
        "观察epoch变化须重新驻留，但持续健康按住不得变WAIT_RELEASE");
    expect(qualifying.tick(permit(), at(29)).button_action == TriggerButtonAction::NONE &&
        qualifying.tick(permit(), at(30)).button_action == TriggerButtonAction::DOWN,
        "重建后的新候选须等待完整驻留且无需松键即可发下一枪");

    auto cfg = config(); cfg.shot_interval_ms = 40;
    TriggerController held; arm(held, cfg);
    held.observe(frame(1), permit(), at(1));
    auto down = held.tick(permit(), at(21));
    expect(down.button_action == TriggerButtonAction::DOWN, "epoch交接须先产生旧DOWN");
    ack(held, down, 22);
    rebuilt = frame(23, 2); rebuilt.epoch = 2;
    auto up = held.observe(rebuilt, permit(), at(23));
    expect(up.button_action == TriggerButtonAction::UP && up.snapshot.reason == TriggerReason::TARGET_CHANGED,
        "观察重建必须先释放旧按钮事务，不能沿用旧HELD");
    expect(held.tick(permit(), at(24)).button_action != TriggerButtonAction::DOWN,
        "旧UP确认前新观察不得发DOWN");
    ack(held, up, 25);
    rebuilt = frame(50, 3); rebuilt.epoch = 2;
    held.observe(rebuilt, permit(), at(50));
    expect(held.tick(permit(), at(69)).button_action == TriggerButtonAction::NONE &&
        held.tick(permit(), at(70)).button_action == TriggerButtonAction::DOWN,
        "旧UP已确认后仍持续按住，可按新候选完整驻留恢复");

    auto stop_cfg = config(); stop_cfg.require_stop = true; stop_cfg.fire_delay_ms = 0;
    TriggerController stopped; arm(stopped, stop_cfg);
    auto p = permit(); p.next_stop_request_id = 41;
    auto request = stopped.observe(frame(1), p, at(1));
    expect(request.stop_action == TriggerStopAction::REQUEST && request.stop_request_id == 41,
        "epoch交接须先建立旧观察停稳请求");
    rebuilt = frame(2, 2); rebuilt.epoch = 2;
    p.stop_request_id = 41; p.stop_observation_epoch = 1;
    p.stop_observed_qualified = true; p.stop_expires_at = p.stop_release_deadline = at(100);
    auto canceled = stopped.observe(rebuilt, p, at(2));
    expect(canceled.stop_action == TriggerStopAction::CANCEL && canceled.stop_request_id == 41 &&
        canceled.button_action == TriggerButtonAction::NONE,
        "epoch变化不得复用旧停稳证据，必须取消旧请求");
    rebuilt = frame(3, 3); rebuilt.epoch = 2; p.next_stop_request_id = 42;
    request = stopped.observe(rebuilt, p, at(3));
    expect(request.stop_action == TriggerStopAction::REQUEST && request.stop_request_id == 42,
        "持续按住应为新观察重新申请停稳，而非锁死等待松键");
    expect(stopped.tick(p, at(4)).button_action == TriggerButtonAction::NONE,
        "旧epoch停稳结果不能授权新请求");
    p.stop_request_id = 42; p.stop_observation_epoch = 2;
    expect(stopped.tick(p, at(5)).button_action == TriggerButtonAction::DOWN,
        "新观察及新停稳证据共同合格后可恢复DOWN");

    for (int invalidation = 0; invalidation < 5; ++invalidation) {
        TriggerController safety; arm(safety);
        safety.observe(frame(1), permit(), at(1));
        auto unsafe = permit();
        if (invalidation == 0) unsafe.healthy = false;
        if (invalidation == 1) unsafe.focused = false;
        if (invalidation == 2) unsafe.armed = false;
        if (invalidation == 3) unsafe.physical_left_down = true;
        if (invalidation == 4) unsafe.enabled = false;
        safety.tick(unsafe, at(2));
        rebuilt = frame(3, 2); rebuilt.epoch = 2;
        const auto reason = safety.observe(rebuilt, permit(), at(3)).snapshot.reason;
        if (invalidation == 3)
            expect(reason != TriggerReason::WAIT_RELEASE,
                "人工左键松开且允许键仍按住时应自动重新武装，不要求松开再按");
        else
            expect(reason == TriggerReason::WAIT_RELEASE,
                "真实输入/焦点/武装/停用取消不能借新观察epoch恢复");
    }
    TriggerController trust;
    expect(trust.configure(config()), "信任反例配置");
    auto trusted = context_permit(1, true, false);
    trusted.context.trust_generation = 7; trusted.context.session_trusted = true;
    trust.tick(trusted, at(0)); trusted.held = true;
    trust.observe(frame(1), trusted, at(1));
    trusted.context.trust_generation = 8;
    trust.tick(trusted, at(2));
    rebuilt = frame(3, 2); rebuilt.epoch = 2;
    expect(trust.observe(rebuilt, trusted, at(3)).snapshot.reason == TriggerReason::WAIT_RELEASE,
        "真实weapon trust变化仍要求健康松键，测量重建不能授权");

    TriggerController startup;
    expect(startup.configure(config()), "启动持键反例配置");
    startup.observe(frame(1), permit(), at(1));
    rebuilt = frame(2, 2); rebuilt.epoch = 2;
    expect(startup.observe(rebuilt, permit(), at(2)).snapshot.reason == TriggerReason::WAIT_RELEASE,
        "启动未见健康松键时新观察epoch不能制造输入许可");

    TriggerController unknown; arm(unknown, cfg);
    unknown.observe(frame(1), permit(), at(1));
    down = unknown.tick(permit(), at(21)); ack(unknown, down, 22);
    rebuilt = frame(23, 2); rebuilt.epoch = 2;
    up = unknown.observe(rebuilt, permit(), at(23));
    expect(up.button_action == TriggerButtonAction::UP, "未知UP反例必须实际产生清理事务");
    ack(unknown, up, 24, TriggerReceiptStatus::UNKNOWN);
    rebuilt = frame(25, 3); rebuilt.epoch = 3;
    const auto faulted = unknown.observe(rebuilt, permit(), at(25));
    expect(faulted.snapshot.faulted && faulted.button_action != TriggerButtonAction::DOWN,
        "UP结果未知时任何新观察epoch都不得绕过按钮债务故障");
}

void weapon_class_region_preference() {
    auto cfg = config();
    cfg.fire_delay_ms = 0;
    cfg.require_stop = false;
    cfg.head_width_percent = cfg.head_height_percent = 100.0f;
    cfg.body_width_percent = cfg.body_height_percent = 100.0f;
    const auto make = [](bool with_body, bool with_head, float center_y) {
        TriggerObservation observation = frame(1);
        observation.detections.clear();
        observation.center_x = 150.0f;
        observation.center_y = center_y;
        if (with_body) observation.detections.push_back({100, 80, 200, 200, 0.9f, 0});
        if (with_head) observation.detections.push_back({130, 80, 170, 110, 0.9f, 1});
        return observation;
    };
    const auto run = [&](weapon::WeaponClass value, bool with_body,
                         bool with_head, float center_y = 95.0f) {
        TriggerController controller;
        arm(controller, cfg);
        auto p = permit();
        p.context.weapon_class = value;
        return controller.observe(make(with_body, with_head, center_y), p, at(1));
    };
    const auto pistol = run(weapon::WeaponClass::PISTOL, true, true);
    expect(pistol.button_action == TriggerButtonAction::DOWN &&
               pistol.snapshot.region == TriggerRegion::HEAD,
           "手枪双框优先头部且仍可开火");
    const auto sniper = run(weapon::WeaponClass::SNIPER, true, true);
    expect(sniper.button_action == TriggerButtonAction::DOWN &&
               sniper.snapshot.region == TriggerRegion::BODY,
           "狙击双框优先身体且仍可开火");
    const auto sniper_chest =
        run(weapon::WeaponClass::SNIPER, true, false, 99.0f);
    expect(sniper_chest.button_action == TriggerButtonAction::DOWN &&
               sniper_chest.snapshot.region == TriggerRegion::BODY,
           "狙击准星在上半身时正常开火");
    const auto sniper_legs =
        run(weapon::WeaponClass::SNIPER, true, false, 190.0f);
    expect(sniper_legs.button_action == TriggerButtonAction::NONE &&
               sniper_legs.snapshot.reason == TriggerReason::NO_CANDIDATE,
           "狙击准星落在腿脚时不触发");
    const auto rifle = run(weapon::WeaponClass::RIFLE, true, true);
    expect(rifle.button_action == TriggerButtonAction::DOWN &&
               rifle.snapshot.region == TriggerRegion::HEAD,
           "步枪单点优先头部且仍可开火");
    const auto pistol_body_only = run(weapon::WeaponClass::PISTOL, true, false);
    expect(pistol_body_only.button_action == TriggerButtonAction::DOWN &&
               pistol_body_only.snapshot.region == TriggerRegion::BODY,
           (std::string("手枪只有身体单框也必须开火 action=") +
            std::to_string(static_cast<int>(pistol_body_only.button_action)) +
            " region=" +
            std::to_string(static_cast<int>(pistol_body_only.snapshot.region))).c_str());
    const auto pistol_head_only = run(weapon::WeaponClass::PISTOL, false, true);
    expect(pistol_head_only.button_action == TriggerButtonAction::DOWN &&
               pistol_head_only.snapshot.region == TriggerRegion::HEAD,
           "手枪只有头部单框也必须开火");
    const auto rifle_body_center =
        run(weapon::WeaponClass::RIFLE, true, true, 140.0f);
    expect(rifle_body_center.button_action == TriggerButtonAction::DOWN &&
               rifle_body_center.snapshot.region == TriggerRegion::BODY,
           "步枪准星在身体时允许打身体，不再强制等头（降低爆头率）");
    const auto smg_body_center =
        run(weapon::WeaponClass::SMG, true, true, 140.0f);
    expect(smg_body_center.button_action == TriggerButtonAction::DOWN &&
               smg_body_center.snapshot.region == TriggerRegion::BODY,
           "冲锋枪准星在身体时允许打身体");
    const auto heavy_body_center =
        run(weapon::WeaponClass::HEAVY, true, true, 140.0f);
    expect(heavy_body_center.button_action == TriggerButtonAction::DOWN &&
               heavy_body_center.snapshot.region == TriggerRegion::BODY,
           "机枪准星在身体时允许打身体");
    const auto pistol_body_center =
        run(weapon::WeaponClass::PISTOL, true, true, 140.0f);
    expect(pistol_body_center.button_action == TriggerButtonAction::DOWN &&
               pistol_body_center.snapshot.region == TriggerRegion::BODY,
           "手枪头部不满足时允许先打身体");
    const auto rifle_head_only =
        run(weapon::WeaponClass::RIFLE, false, true);
    expect(rifle_head_only.button_action == TriggerButtonAction::DOWN &&
               rifle_head_only.snapshot.region == TriggerRegion::HEAD,
           "步枪只有头部单框时正常开火");
}

void context_outage_while_released_rearms_on_fresh_press() {
    auto cfg = config(); cfg.fire_delay_ms = 0;
    TriggerController c; expect(c.configure(cfg), "上下文恢复边沿配置");
    auto idle = context_permit(1, true, false);
    idle.context.session_trusted = true; idle.context.trust_generation = 7;
    c.tick(idle, at(1));
    // 未按允许键期间发生短暂上下文不可用（换枪/GSI切换）
    auto unavailable = idle; unavailable.context.valid = false; unavailable.context.session_trusted = false;
    c.tick(unavailable, at(2));
    // 上下文恢复当帧玩家首次按下允许键，不得死锁在 WAIT_RELEASE
    auto recovered_press = idle; recovered_press.held = true; recovered_press.context.generation = 2;
    recovered_press.context.trust_generation = 8;
    c.tick(recovered_press, at(3));
    const auto fired = c.observe(frame(4), recovered_press, at(4));
    expect(fired.snapshot.reason != TriggerReason::WAIT_RELEASE && fired.button_action == TriggerButtonAction::DOWN,
        "未按键期间上下文短暂失效后，恢复当帧首次按键必须正常开火而非卡死WAIT_RELEASE");

    // 第 25 轮 M04 实局回归：未按键进入短暂上下文失效后，若玩家在上下文恢复前提前按下允许键，
    // 仍属于从松键态发起的新边沿，恢复后必须正常开火，不得死锁在 WAIT_RELEASE。
    TriggerController early_press_outage;
    expect(early_press_outage.configure(cfg), "提前按键恢复配置");
    early_press_outage.tick(idle, at(1));
    early_press_outage.tick(unavailable, at(2));
    auto unavailable_pressed = unavailable; unavailable_pressed.held = true;
    early_press_outage.tick(unavailable_pressed, at(3));
    early_press_outage.tick(recovered_press, at(4));
    const auto early_fired = early_press_outage.observe(frame(5), recovered_press, at(5));
    expect(early_fired.snapshot.reason != TriggerReason::WAIT_RELEASE &&
               early_fired.button_action == TriggerButtonAction::DOWN,
           "未按键期间进入上下文失效，末尾提前按下允许键并在随后恢复时不得死锁 WAIT_RELEASE");

    // 对照安全边界：若失效期间全程按住允许键，恢复后仍必须要求真实松键（WAIT_RELEASE）
    TriggerController held_outage; expect(held_outage.configure(cfg), "按住失效对照配置");
    held_outage.tick(idle, at(1));
    auto held_ok = idle; held_ok.held = true;
    held_outage.tick(held_ok, at(2));
    auto held_bad = unavailable; held_bad.held = true;
    held_outage.tick(held_bad, at(3));
    held_outage.tick(recovered_press, at(4));
    const auto blocked = held_outage.observe(frame(5), recovered_press, at(5));
    expect(blocked.snapshot.reason == TriggerReason::WAIT_RELEASE && blocked.button_action == TriggerButtonAction::NONE,
        "失效期间持续按住允许键恢复后仍须WAIT_RELEASE");
}

void giant_phantom_head_guard() {
    auto cfg = config();
    cfg.fire_delay_ms = 0;
    cfg.person_class_ids = {0, 2};
    cfg.head_class_ids = {1, 3};
    cfg.ct_class_ids = {0, 1};
    cfg.t_class_ids = {2, 3};

    // 孤立巨型幻影头框不得开火，同时记录过滤计数遥测。
    TriggerController isolated;
    arm(isolated, cfg);
    TriggerObservation o = frame(1);
    o.roi_width = o.roi_height = 320;
    o.center_x = o.center_y = 160;
    o.detections = {{10.0f, 10.0f, 290.0f, 290.0f, 0.95f, 1}};
    const auto blocked = isolated.observe(o, permit(), at(1));
    expect(blocked.button_action == TriggerButtonAction::NONE &&
           blocked.snapshot.reason == TriggerReason::NO_CANDIDATE &&
           blocked.snapshot.filtered_giant_head_count == 1,
           "扳机路径必须拦截孤立巨型幻影头框并递增遥测计数");

    // 异阵营巨大身体包容同位置的敌对头框仍视为巨型幻影框并放行真正的身躯候选。
    TriggerController fallback_body;
    arm(fallback_body, cfg);
    TriggerObservation mixed = frame(1);
    mixed.roi_width = mixed.roi_height = 320;
    mixed.center_x = mixed.center_y = 160;
    mixed.detections = {{20.0f, 20.0f, 300.0f, 300.0f, 0.90f, 2},
                        {40.0f, 40.0f, 210.0f, 210.0f, 0.88f, 1}};
    const auto down_body = fallback_body.observe(mixed, permit(), at(1));
    expect(down_body.button_action == TriggerButtonAction::DOWN &&
           down_body.snapshot.region == TriggerRegion::BODY &&
           down_body.snapshot.filtered_giant_head_count == 1,
           "扳机拦截异阵营巨型幻影头框后应继续评估其余合法身体候选");

    // 极近距离被更大同阵营身体包容的超大真实头框仍正常按头区触发。
    TriggerController close_real;
    arm(close_real, cfg);
    TriggerObservation real_close = frame(1);
    real_close.roi_width = real_close.roi_height = 320;
    real_close.center_x = 160;
    real_close.center_y = 110;
    real_close.detections = {{20.0f, 10.0f, 300.0f, 310.0f, 0.96f, 0},
                             {80.0f, 30.0f, 240.0f, 190.0f, 0.92f, 1}};
    const auto down_head = close_real.observe(real_close, permit(), at(1));
    expect(down_head.button_action == TriggerButtonAction::DOWN &&
           down_head.snapshot.filtered_giant_head_count == 0,
           "被更大同阵营身体包容的近距超大真实头框不应被扳机误过滤");

    // 第 23 轮实局 Mirage B 砖墙无头低置信巨型假身体框（M2 #14: 0.57, 248x317）不得触发开火。
    TriggerController wall_body;
    arm(wall_body, cfg);
    TriggerObservation wall_obs = frame(1);
    wall_obs.roi_width = wall_obs.roi_height = 320;
    wall_obs.center_x = wall_obs.center_y = 160;
    wall_obs.detections = {{0.0f, 3.0f, 248.0f, 320.0f, 0.57f, 2}};
    const auto wall_blocked = wall_body.observe(wall_obs, permit(), at(1));
    expect(wall_blocked.button_action == TriggerButtonAction::NONE &&
           wall_blocked.snapshot.reason == TriggerReason::NO_CANDIDATE &&
           wall_blocked.snapshot.filtered_giant_head_count == 1,
           "扳机路径必须拦截贴墙无头低置信巨型假身体框");

    // M1 #10 同帧右墙假框与左侧真敌并存，准星落在右墙假框上但未落在真敌上时不得提前对墙开火。
    TriggerController wall_hijack;
    arm(wall_hijack, cfg);
    TriggerObservation hijack_obs = frame(1);
    hijack_obs.roi_width = hijack_obs.roi_height = 320;
    hijack_obs.center_x = hijack_obs.center_y = 160;
    hijack_obs.detections = {{59.0f, 190.0f, 113.0f, 276.0f, 0.91f, 2},
                             {74.0f, 190.0f, 88.0f, 209.0f, 0.88f, 3},
                             {149.0f, 0.0f, 320.0f, 249.0f, 0.48f, 2}};
    const auto hijack_blocked = wall_hijack.observe(hijack_obs, permit(), at(1));
    expect(hijack_blocked.button_action == TriggerButtonAction::NONE &&
           hijack_blocked.snapshot.reason == TriggerReason::NO_CANDIDATE,
           "同帧真敌未入准星时，右墙无头巨型假身体框不得截胡触发对墙开火");

    // 贴脸带同阵营头框的真实大身体（即使身体置信度<0.85）仍正常开火。
    TriggerController close_body;
    arm(close_body, cfg);
    TriggerObservation close_body_obs = frame(1);
    close_body_obs.roi_width = close_body_obs.roi_height = 320;
    close_body_obs.center_x = close_body_obs.center_y = 160;
    close_body_obs.detections = {{80.0f, 10.0f, 280.0f, 310.0f, 0.72f, 2},
                                 {150.0f, 20.0f, 220.0f, 105.0f, 0.88f, 3}};
    const auto close_body_fired = close_body.observe(close_body_obs, permit(), at(1));
    expect(close_body_fired.button_action == TriggerButtonAction::DOWN,
           "伴随同阵营头框的近距超大真实身体框必须正常触发开火");

    // 第 24 轮实局 Mirage A 区三箱迷彩捆绑带（#50: 95x319 0.77, #53: 97x217 0.63）与
    // 导弹架立柱（#19: 59x319 0.48）不得触发开火。
    for (const Detection& fake : std::array<Detection, 3>{{
             {144.0f, 0.0f, 239.0f, 319.0f, 0.77f, 2},
             {110.0f, 102.0f, 207.0f, 319.0f, 0.63f, 2},
             {152.0f, 1.0f, 211.0f, 320.0f, 0.48f, 0},
         }}) {
        TriggerController crate_guard;
        arm(crate_guard, cfg);
        TriggerObservation crate_obs = frame(1);
        crate_obs.roi_width = crate_obs.roi_height = 320;
        crate_obs.center_x = crate_obs.center_y = 160;
        crate_obs.detections = {fake};
        const auto res = crate_guard.observe(crate_obs, permit(), at(1));
        expect(res.button_action == TriggerButtonAction::NONE &&
                   res.snapshot.reason == TriggerReason::NO_CANDIDATE &&
                   res.snapshot.filtered_giant_head_count == 1,
               "扳机路径必须拦截三箱捆绑带与导弹架立柱等无头高大背景假框");
    }

    // 第 25 轮实局 Inferno 香蕉道石墙（#14: 83x174 0.48, #15: 58x199 0.48）、A二楼墙壁（#19: 194x204 0.46）、
    // 酒窖木桶架（M04 #64: 107x184 0.56）与 B 商店门缝（M07 #21: 16x171 0.78）不得触发开火。
    for (const Detection& fake : std::array<Detection, 5>{{
             {118.0f, 70.0f, 201.0f, 244.0f, 0.48f, 2},
             {130.0f, 60.0f, 188.0f, 259.0f, 0.48f, 2},
             {62.0f, 58.0f, 256.0f, 262.0f, 0.46f, 2},
             {106.0f, 68.0f, 213.0f, 252.0f, 0.56f, 2},
             {152.0f, 74.0f, 168.0f, 245.0f, 0.78f, 0},
         }}) {
        TriggerController r25_guard;
        arm(r25_guard, cfg);
        TriggerObservation r25_obs = frame(1);
        r25_obs.roi_width = r25_obs.roi_height = 320;
        r25_obs.center_x = r25_obs.center_y = 160;
        r25_obs.detections = {fake};
        const auto res = r25_guard.observe(r25_obs, permit(), at(1));
        expect(res.button_action == TriggerButtonAction::NONE &&
                   res.snapshot.reason == TriggerReason::NO_CANDIDATE &&
                   res.snapshot.filtered_giant_head_count == 1,
               "扳机路径必须拦截第25轮中低置信贴墙/桶架与极端瘦高无头门缝假框");
    }
}

void phase4_aim_track_lead_gate_and_sniper_anchor() {
    // 1. 狙击枪身体锚点与 AimConfig::body_aim_height_ratio 联动。
    {
        auto cfg = config();
        cfg.fire_delay_ms = 0;
        cfg.body_width_percent = 80.0f;
        cfg.body_height_percent = 20.0f; // 高度 100 的身体框 -> 有效垂直半宽 10 px
        cfg.sniper_body_aim_height_ratio = 0.35f;
        TriggerController c;
        arm(c, cfg);
        auto p = permit();
        p.context.weapon_class = weapon::WeaponClass::SNIPER;
        TriggerObservation obs = frame(1);
        obs.roi_width = obs.roi_height = 320;
        obs.center_x = 160.0f;
        obs.center_y = 135.0f; // 身体框 y=[100,200]，0.35 -> y=135（0.16 时为 y=116，半宽10不会命中135）
        obs.detections = {{140.0f, 100.0f, 180.0f, 200.0f, 0.95f, 0}};
        const auto hit = c.observe(obs, p, at(1));
        expect(hit.button_action == TriggerButtonAction::DOWN,
               "狙击枪身体锚点联动 0.35 比例后必须在 y=135 处命中开火");

        cfg.sniper_body_aim_height_ratio = 0.16f;
        TriggerController c_default;
        arm(c_default, cfg);
        const auto miss = c_default.observe(obs, p, at(1));
        expect(miss.button_action == TriggerButtonAction::NONE &&
                   miss.snapshot.reason == TriggerReason::NO_CANDIDATE,
               "狙击枪身体锚点 0.16 比例不得在 y=135 处误判命中");
    }

    // 2. 共享 Aim Track::id 跨帧关联：高速位移单帧 IoU < 0.5 但 track_id 相同不重置延迟；
    //    反之 track_id 切换立即触发 TARGET_CHANGED。
    {
        auto cfg = config();
        cfg.fire_delay_ms = 20;
        cfg.body_width_percent = 100.0f;
        cfg.body_height_percent = 100.0f;
        TriggerController c;
        arm(c, cfg);
        TriggerObservation o1 = frame(10, 1);
        o1.roi_width = o1.roi_height = 320;
        o1.center_x = 160.0f; o1.center_y = 160.0f;
        o1.detections = {{145.0f, 130.0f, 175.0f, 190.0f, 0.95f, 0}};
        o1.aim_track_id = 42;
        o1.aim_target_x1 = 145.0f; o1.aim_target_y1 = 130.0f;
        o1.aim_target_x2 = 175.0f; o1.aim_target_y2 = 190.0f;
        o1.aim_target_confirmed = true;
        const auto d1 = c.observe(o1, permit(), at(10));
        expect(d1.snapshot.phase == TriggerPhase::QUALIFYING, "首帧应进入 QUALIFYING");
        const auto id1 = d1.snapshot.candidate_id;

        // 第二帧位移 12 px（IoU < 0.5，仍覆盖中心 160），同 track_id=42 不得重置 candidate_id。
        TriggerObservation o2 = frame(31, 2);
        o2.roi_width = o2.roi_height = 320;
        o2.center_x = 160.0f; o2.center_y = 160.0f;
        o2.detections = {{157.0f, 130.0f, 187.0f, 190.0f, 0.95f, 0}};
        o2.aim_track_id = 42;
        o2.aim_target_x1 = 157.0f; o2.aim_target_y1 = 130.0f;
        o2.aim_target_x2 = 187.0f; o2.aim_target_y2 = 190.0f;
        o2.aim_target_confirmed = true;
        const auto d2 = c.observe(o2, permit(), at(31));
        expect(d2.snapshot.candidate_id == id1 && d2.button_action == TriggerButtonAction::DOWN,
               "同 Aim Track::id 即使单帧低 IoU 也必须保持候选并按原 fire_delay 触发");

        // 另一组测试：高 IoU 但 track_id 变更必须重置 candidate_id。
        TriggerController c2;
        arm(c2, cfg);
        const auto s1 = c2.observe(o1, permit(), at(10));
        auto o_switch = o1;
        o_switch.sequence = 2;
        o_switch.observed_at = at(31);
        o_switch.aim_track_id = 99;
        const auto s2 = c2.observe(o_switch, permit(), at(31));
        expect(s2.snapshot.candidate_id != s1.snapshot.candidate_id &&
                   s2.button_action == TriggerButtonAction::NONE,
               "Aim Track::id 切换时即使检测框重叠也必须视为换目标并重置延迟");
    }

    // 3. 受控 1 步穿心预判（Lead Gate）：朝准星高速靠近提前触发；远离、predicted 或关闭时不触发。
    {
        auto cfg = config();
        cfg.fire_delay_ms = 0;
        cfg.body_width_percent = 50.0f; // 宽 40 框 -> 半宽 10 px
        cfg.body_height_percent = 60.0f;
        cfg.lead_gate_ms = 12.0f;
        TriggerController c;
        arm(c, cfg);
        TriggerObservation obs = frame(1);
        obs.roi_width = obs.roi_height = 320;
        obs.center_x = 160.0f; obs.center_y = 160.0f;
        // 框中心 145（距准星 15px > 半宽 10px），向右以 600 px/s 靠近 -> 12ms 移动 7.2px -> 152.2（距准星 7.8 <= 10px）
        obs.detections = {{125.0f, 120.0f, 165.0f, 200.0f, 0.95f, 0}};
        obs.aim_track_id = 7;
        obs.aim_target_x1 = 125.0f; obs.aim_target_y1 = 120.0f;
        obs.aim_target_x2 = 165.0f; obs.aim_target_y2 = 200.0f;
        obs.aim_velocity_x = 600.0f;
        obs.aim_velocity_y = 0.0f;
        obs.aim_target_confirmed = true;
        obs.aim_target_predicted = false;
        const auto lead_hit = c.observe(obs, permit(), at(1));
        expect(lead_hit.button_action == TriggerButtonAction::DOWN,
               "确认目标朝准星高速靠近且 1 步预判穿心时应触发 Lead Gate");

        // 远离准星（vx = -600）不得触发。
        TriggerController c_away;
        arm(c_away, cfg);
        auto away = obs;
        away.aim_velocity_x = -600.0f;
        expect(c_away.observe(away, permit(), at(1)).button_action == TriggerButtonAction::NONE,
               "目标远离准星时 Lead Gate 绝不得触发");

        // predicted 目标不得触发 Lead Gate。
        TriggerController c_pred;
        arm(c_pred, cfg);
        auto pred = obs;
        pred.aim_target_predicted = true;
        expect(c_pred.observe(pred, permit(), at(1)).button_action == TriggerButtonAction::NONE,
               "缺失预测帧（aim_target_predicted）不得触发 Lead Gate");
    }
}

void automatic_weapon_manual_left_240ms_backoff() {
    auto cfg = config();
    cfg.fire_delay_ms = 0;
    cfg.shot_interval_ms = 20;
    TriggerController c;
    arm(c, cfg);

    // 1. 全自动武器（RIFLE / SMG / HEAVY）：物理左键按下并松开后 240ms 内必须退避保持 COOLDOWN，满 240ms 恢复 DOWN。
    for (const auto wc : {weapon::WeaponClass::RIFLE, weapon::WeaponClass::SMG, weapon::WeaponClass::HEAVY}) {
        TriggerController w;
        arm(w, cfg);
        auto p = permit();
        p.context.weapon_class = wc;
        p.physical_left_down = true;
        w.tick(p, at(100)); // 观测到人工左键按下
        p.physical_left_down = false;
        w.tick(p, at(110)); // 110ms 松开物理左键

        auto obs = frame(120, 1);
        const auto d_early = w.observe(obs, p, at(120));
        expect(d_early.button_action == TriggerButtonAction::NONE &&
                   d_early.snapshot.phase == TriggerPhase::COOLDOWN &&
                   d_early.snapshot.reason == TriggerReason::COOLDOWN,
               "全自动武器物理左键松开后 10ms 必须退避为 COOLDOWN");

        const auto d_boundary = w.tick(p, at(349));
        expect(d_boundary.button_action == TriggerButtonAction::NONE &&
                   d_boundary.snapshot.reason == TriggerReason::COOLDOWN,
               "全自动武器物理左键松开后 239ms（<240ms）仍必须保持退避");

        const auto d_ready = w.observe(frame(350, 2), p, at(350));
        expect(d_ready.button_action == TriggerButtonAction::DOWN,
               "全自动武器物理左键松开满 240ms 后必须恢复正常开火");
    }

    // 2. 对照组：PISTOL 与 UNKNOWN 不受 240ms 退避影响，松开物理左键后立即可触发。
    for (const auto wc : {weapon::WeaponClass::PISTOL, weapon::WeaponClass::UNKNOWN}) {
        TriggerController w;
        arm(w, cfg);
        auto p = permit();
        p.context.weapon_class = wc;
        p.physical_left_down = true;
        w.tick(p, at(100));
        p.physical_left_down = false;
        const auto d_immediate = w.observe(frame(115, 1), p, at(115));
        expect(d_immediate.button_action == TriggerButtonAction::DOWN,
               "手枪与未知武器松开物理左键后不得施加全自动 240ms 退避");
    }
}

void sniper_ssg08_head_only_and_awp_core_convergence_gates() {
    auto cfg = config();
    cfg.fire_delay_ms = 0;
    cfg.require_stop = false;
    cfg.head_width_percent = cfg.head_height_percent = 100.0f;
    cfg.body_width_percent = cfg.body_height_percent = 100.0f;

    // 1) SSG08：禁止胸腰开火（只有身体框时 NO_CANDIDATE），有头框才触发 HEAD
    {
        TriggerController ssg_body;
        arm(ssg_body, cfg);
        auto p = permit();
        p.context.weapon_class = weapon::WeaponClass::SNIPER;
        p.context.timing_weapon_id = "ssg08";
        p.context.is_headshot_sniper = true;
        p.context.is_bolt_sniper = true;
        TriggerObservation obs = frame(1);
        obs.roi_width = obs.roi_height = 320;
        obs.center_x = 160.0f; obs.center_y = 145.0f;
        obs.detections = {{140.0f, 100.0f, 180.0f, 200.0f, 0.95f, 0}};
        const auto no_body_fire = ssg_body.observe(obs, p, at(1));
        expect(no_body_fire.button_action == TriggerButtonAction::NONE &&
                   no_body_fire.snapshot.reason == TriggerReason::NO_CANDIDATE,
               "SSG08 严禁在仅身体胸腰处自动走火");

        TriggerController ssg_head;
        arm(ssg_head, cfg);
        obs.center_y = 112.0f;
        obs.detections.push_back({152.0f, 104.0f, 168.0f, 120.0f, 0.90f, 1});
        const auto head_fire = ssg_head.observe(obs, p, at(1));
        expect(head_fire.button_action == TriggerButtonAction::DOWN &&
                   head_fire.snapshot.region == TriggerRegion::HEAD,
               "SSG08 清晰开镜且准星入头核必须精准触发 HEAD");
    }

    // 2) AWP：外侧胳膊边缘空墙 (|cross_rel_x|=0.72) 禁止提前走火；模糊/未开镜禁止走火；
    //    Aim 锁定未收敛到位时等待，收敛进中轴核心才触发
    {
        auto p = permit();
        p.context.weapon_class = weapon::WeaponClass::SNIPER;
        p.context.timing_weapon_id = "awp";
        p.context.is_bolt_sniper = true;

        TriggerObservation edge_obs = frame(1);
        edge_obs.roi_width = edge_obs.roi_height = 320;
        // body [110, 80, 210, 200] -> bw=100, center=160; center_x=124 -> |rel_x|=0.72
        edge_obs.center_x = 124.0f; edge_obs.center_y = 112.0f;
        edge_obs.detections = {{110.0f, 80.0f, 210.0f, 200.0f, 0.95f, 0}};
        TriggerController awp_edge;
        arm(awp_edge, cfg);
        expect(awp_edge.observe(edge_obs, p, at(1)).button_action == TriggerButtonAction::NONE,
               "AWP 严禁在人物框外侧边缘空墙处提前走火");

        // 模糊/未开镜阻断
        TriggerObservation blurry_obs = edge_obs;
        blurry_obs.center_x = 160.0f;
        blurry_obs.sniper_scope_ready = false;
        TriggerController awp_blur;
        arm(awp_blur, cfg);
        expect(awp_blur.observe(blurry_obs, p, at(1)).button_action == TriggerButtonAction::NONE,
               "AWP 未开镜或移动模糊态必须阻断自动走火");

        // Aim 锁定时要求收敛至 Aim 目标核内
        TriggerObservation unconverged = edge_obs;
        unconverged.center_x = 148.0f; // 在 36% 核心边缘内 (142..178)，但距 aim_point_x=160 差 12px > tol_x
        unconverged.sniper_scope_ready = true;
        unconverged.aim_lock_active = true;
        unconverged.aim_track_id = 12;
        unconverged.aim_target_x1 = 110.0f; unconverged.aim_target_y1 = 80.0f;
        unconverged.aim_target_x2 = 210.0f; unconverged.aim_target_y2 = 200.0f;
        unconverged.aim_point_x = 160.0f; unconverged.aim_point_y = 111.0f;
        TriggerController awp_conv;
        arm(awp_conv, cfg);
        expect(awp_conv.observe(unconverged, p, at(1)).button_action == TriggerButtonAction::NONE,
               "AWP 持 Aim 锁定时准星尚未收敛到 Aim 目标核不得提前开火");

        auto converged = unconverged;
        converged.sequence = 2;
        converged.observed_at = at(2);
        converged.center_x = 158.0f;
        const auto fired = awp_conv.observe(converged, p, at(2));
        expect(fired.button_action == TriggerButtonAction::DOWN &&
                   fired.snapshot.region == TriggerRegion::BODY,
               "AWP 清晰开镜且 Aim 收敛入上胸中轴核后必须立即击发");
    }
}

int main() {
    sniper_ssg08_head_only_and_awp_core_convergence_gates();
    automatic_weapon_manual_left_240ms_backoff();
    phase4_aim_track_lead_gate_and_sniper_anchor();
    giant_phantom_head_guard();
    context_outage_while_released_rearms_on_fresh_press();
    weapon_class_region_preference();
    team_filter_epoch_and_cleanup();
    observation_epoch_preserves_healthy_hold();
    randomized_action_timing();
    roi_clipped_detection_bounds();
    acknowledged_single_shot_can_leave_trigger_region();
    acknowledged_shot_region_fallback_keeps_safety_boundaries();
    {
        auto cfg = config(); cfg.require_stop = cfg.allow_estimated_stop = true; cfg.fire_delay_ms = 0;
        TriggerController c; arm(c, cfg);
        auto p = permit(); p.stop_not_needed = true;
        auto down = c.observe(frame(1), p, at(1));
        expect(down.button_action == TriggerButtonAction::DOWN && down.snapshot.estimated_stop_request_id == 0,
            "原地无急停事务应直接触发且不伪造停稳编号");
        ack(c, down, 2);
        p.stop_not_needed = false;
        expect(c.tick(p, at(3)).button_action == TriggerButtonAction::UP,
            "原地射击期间重新移动必须释放并等待急停");
    }
    blocked_status_does_not_alternate_with_observations();
    weapon_timing_submission_and_cleanup(); estimated_stop_is_explicit_and_parallel();
    fire_disabled_preserves_qualification_and_stop();
    calibrated_speed_gate_contracts();
    geometry_and_timing(); full_detection_bounds(); configured_range(); association(); permissions_and_receipts(); stop_and_automatic();
    weapon_context_cancels_qualification(); weapon_context_invalidity_and_held_cleanup();
    auto bad = config(); bad.person_class_ids.push_back(1);
    expect(!valid_trigger_config(bad), "头身映射相交必须拒绝");
    bad = config(); bad.shot_interval_ms = 1;
    expect(!valid_trigger_config(bad), "点射间隔小于press必须拒绝");
    if (failures) return 1;
    std::cout << "Trigger 几何、时序、关联、取消和回执专项通过\n";
    return 0;
}
