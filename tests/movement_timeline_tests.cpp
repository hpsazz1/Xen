#include "movement/timeline.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace movement::timeline;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
class Fake final : public IMouseController {
public:
    std::vector<int> keys, mask_bits;
    std::vector<std::string> events;
    int dx = 0, dy = 0, wheels = 0, wheel_calls = 0, cleanups = 0, masks = 0, software = 0;
    int physical = 1;
    bool space = false, ctrl = false, fail_key = false, fail_cleanup = false, fail_move = false;
    bool delay_key = false, ctrl_supported = true;
    bool ctrl_on_w = false, ctrl_on_jump = false, ctrl_at_cleanup = false;
    bool shift = false, shift_supported = true, fail_shift_down = false;
    bool shift_on_w = false, shift_on_jump = false, shift_on_ctrl = false;
    bool shift_on_w_up = false, shift_on_jump_up = false, released_without_shift = false, shift_on_mouse_release = false;
    int shift_downs = 0, shift_ups = 0;
    int ctrl_ups = 0;
    bool stood_before_button_release = false;
    bool button_supported = true, left = false, right = false;
    bool fail_button_down = false, fail_button_up = false, shared_button_fault = false;
    int left_ups = 0, right_ups = 0;
    bool open() noexcept override { return true; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    bool poll_input(InputSnapshot&) noexcept override { return false; }
    bool supports_wasd_keyboard() const noexcept override { return true; }
    bool supports_left_ctrl_key() const noexcept override { return ctrl_supported; }
    bool supports_left_shift_key() const noexcept override { return shift_supported; }
    bool supports_left_button() const noexcept override { return button_supported; }
    bool left_button_faulted() const noexcept override { return shared_button_fault; }
    ButtonReceipt set_left_button(bool down) noexcept override {
        if (!down && left && !ctrl) stood_before_button_release = true;
        if (!down && left) {released_without_shift|=!shift;shift_on_mouse_release|=shift;}
        events.push_back(down ? "left_down" : "left_up");
        if (!down) ++left_ups;
        timed_events.emplace_back(down ? "left_down" : "left_up", std::chrono::steady_clock::now());
        left = down;
        return {((down && fail_button_down) || (!down && fail_button_up)) ?
            ButtonDisposition::APPLICATION_UNKNOWN : ButtonDisposition::ACKNOWLEDGED};
    }
    ButtonReceipt set_right_button(bool down) noexcept override {
        if (!down && right) {released_without_shift|=!shift;shift_on_mouse_release|=shift;}
        events.push_back(down ? "right_down" : "right_up");
        if (!down) ++right_ups;
        right = down;
        return {((down && fail_button_down) || (!down && fail_button_up)) ?
            ButtonDisposition::APPLICATION_UNKNOWN : ButtonDisposition::ACKNOWLEDGED};
    }
    MouseMoveReceipt move(const MouseMoveCommand& c) noexcept override {
        dx += c.dx_counts; dy += c.dy_counts; MouseMoveReceipt r; r.succeeded = !fail_move; return r;
    }
    MouseMoveReceipt scroll_wheel(int value) noexcept override {
        wheels += value; ++wheel_calls; MouseMoveReceipt r; r.succeeded = !fail_move; return r;
    }
    std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> timed_events;
    bool atomic_kb_called = false;
    bool supports_atomic_keyboard_state() const noexcept override { return true; }
    KeyboardReceipt set_keyboard_state(std::uint8_t wasd_mask, bool sp, bool lc, bool ls) noexcept override {
        atomic_kb_called = true;
        if (wasd_mask) { ctrl_on_w = lc; shift_on_w = ls; }
        if (sp) { ctrl_on_jump = lc; shift_on_jump = ls; }
        if (lc && !ctrl) { shift_on_ctrl = ls; }
        if (!wasd_mask && software) shift_on_w_up = ls;
        if (!sp && space) shift_on_jump_up = ls;
        if (ls && !shift) { ++shift_downs; events.push_back("shift_down"); }
        if (!ls && shift) { ++shift_ups; events.push_back("shift_up"); }
        if (wasd_mask != software) { keys.push_back(wasd_mask); events.push_back("keys"); }
        if (sp != space) {
            events.push_back(sp ? "space_down" : "space_up");
            timed_events.emplace_back(sp ? "space_down" : "space_up", std::chrono::steady_clock::now());
        }
        if (lc != ctrl) { if (!lc) ++ctrl_ups; events.push_back(lc ? "ctrl_down" : "ctrl_up"); }
        software = wasd_mask; space = sp; ctrl = lc; shift = ls;
        if (delay_key) std::this_thread::sleep_for(std::chrono::milliseconds(60));
        return {fail_key || (ls && fail_shift_down) ? KeyboardDisposition::APPLICATION_UNKNOWN : KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt set_wasd_keyboard(std::uint8_t value) noexcept override {
        if (value) ctrl_on_w = ctrl;
        if (value) shift_on_w = shift;
        if (!value && software) shift_on_w_up = shift;
        software = value; keys.push_back(value); events.push_back("keys");
        if (delay_key) std::this_thread::sleep_for(std::chrono::milliseconds(60));
        return {fail_key ? KeyboardDisposition::APPLICATION_UNKNOWN : KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt set_space_key(bool value) noexcept override {
        if (value) ctrl_on_jump = ctrl;
        if (value) shift_on_jump = shift;
        if (!value && space) shift_on_jump_up = shift;
        space = value; events.push_back(value ? "space_down" : "space_up"); return {KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt set_left_ctrl_key(bool value) noexcept override {
        if (value) shift_on_ctrl = shift;
        if (!value) ++ctrl_ups;
        events.push_back(value ? "ctrl_down" : "ctrl_up");
        ctrl = value; return {KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt set_left_shift_key(bool value) noexcept override {
        if (value) ++shift_downs; else ++shift_ups;
        events.push_back(value?"shift_down":"shift_up");shift=value;
        return {value&&fail_shift_down?KeyboardDisposition::APPLICATION_UNKNOWN:KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt set_wasd_mask(std::uint8_t key, bool value) noexcept override {
        mask_bits.push_back(key); if (value) masks |= key; else masks &= ~key;
        events.push_back(value ? "mask" : "unmask"); return {KeyboardDisposition::ACKNOWLEDGED};
    }
    KeyboardReceipt cleanup_wasd_keyboard() noexcept override {
        ctrl_at_cleanup = ctrl;
        ++cleanups; events.push_back("cleanup");
        if (fail_cleanup) return {KeyboardDisposition::APPLICATION_UNKNOWN};
        software = 0; space = ctrl = shift = false; masks = 0; return {KeyboardDisposition::ACKNOWLEDGED};
    }
    int effective_keys() const { return software | (physical & ~masks); }
};
Action key(Key value, int start, int duration) { return {ActionKind::KEY, value, start, duration, 25}; }
Action turn(int start, int duration, double angle) { return {ActionKind::TURN, Key::W, start, duration, angle}; }
Action button(Button value, int start, int duration) {
    Action a; a.kind = ActionKind::BUTTON; a.button = value; a.start_ms = start; a.duration_ms = duration; return a;
}
Callbacks permission() { return {[] { return true; }, {}, {}}; }
movement::Config scale() { movement::Config c; c.sensitivity = 1; c.yaw_degrees_per_count = 0.1; return c; }
void shift_json_contract() {
    Plan original;original.actions={key(Key::W,0,100)};
    const auto old_json=plan_json(original);
    auto shifted=old_json;shifted["actions"][0]["key"]="SHIFT";
    Plan parsed;std::string error;
    require(parse_plan(shifted,parsed,error)&&plan_json(parsed)==shifted,
        "SHIFT静步键JSON必须经过生产解析及往返，不能退化为WASD位");
    const auto preserved=plan_json(parsed);
    auto masked=shifted;masked["actions"][0]["type"]="mask";
    require(!parse_plan(masked,parsed,error)&&plan_json(parsed)==preserved,
        "SHIFT不能被当成WASD屏蔽位，拒绝时保留原方案");
    require(parse_plan(old_json,parsed,error)&&plan_json(parsed)==old_json,
        "新增SHIFT不能改写旧方案或旧按键索引");
}
void shift_execution_contract() {
    Plan p;p.mask={true,15,0,0};
    auto physical_shift=key(Key::SHIFT,20,30);physical_shift.physical=true;
    p.actions={key(Key::SHIFT,0,160),physical_shift,key(Key::SHIFT,150,50),key(Key::CTRL,0,200),
        key(Key::W,40,160),key(Key::SPACE,100,100),button(Button::RIGHT,0,99),button(Button::LEFT,0,100)};
    Fake held;
    const auto completed=run_plan(held,p,scale(),permission());
    require(completed.outcome==Outcome::COMPLETED&&completed.cleanup_known&&held.shift_on_w&&held.shift_on_ctrl&&
        held.shift_on_jump&&held.shift_on_w_up&&held.shift_on_jump_up&&held.shift_on_mouse_release&&!held.released_without_shift,
        "静步组合须先持有SHIFT，再发W/Ctrl/Space并松鼠标，最后释放SHIFT");
    require(held.shift_downs==1&&held.shift_ups==1&&held.cleanups==1&&!held.shift&&!held.ctrl&&!held.space&&
        held.software==0&&std::all_of(held.keys.begin(),held.keys.end(),[](int value){return (value&~15)==0;}),
        "重叠物理/软件SHIFT必须按并集合并，不进入WASD位，投后统一清理");
    for (const bool lose_permission:{false,true}) {
        Fake stopped;auto callbacks=permission();
        if(lose_permission) callbacks.permitted=[&]{return !stopped.shift;};
        else callbacks.canceled=[&]{return stopped.shift;};
        const auto result=run_plan(stopped,p,scale(),callbacks);
        require(result.outcome==Outcome::CANCELED&&result.cleanup_known&&stopped.cleanups==1&&!stopped.shift&&
            stopped.software==0&&!stopped.ctrl&&!stopped.space,"SHIFT持有期间取消或失许可仍须统一释放，不查询已撤销许可");
    }
    Fake unknown;unknown.fail_shift_down=true;
    const auto failed=run_plan(unknown,p,scale(),permission());
    require(failed.outcome==Outcome::FAILED&&failed.cleanup_known&&unknown.shift_downs==1&&unknown.cleanups==1&&!unknown.shift,
        "SHIFT按下未确认也须清理，不能重发按下或遗留静步");
    Fake dirty;dirty.fail_cleanup=true;auto cancel=permission();cancel.canceled=[&]{return dirty.shift;};
    const auto unclean=run_plan(dirty,p,scale(),cancel);
    require(unclean.outcome==Outcome::FAILED&&!unclean.cleanup_known&&dirty.cleanups==1,
        "SHIFT清理未确认不得报告成功或继续输出");
    Fake unsupported;unsupported.shift_supported=false;
    const auto rejected=run_plan(unsupported,p,scale(),permission());
    require(rejected.outcome==Outcome::FAILED&&unsupported.events.empty()&&unsupported.cleanups==0,
        "不支持Left Shift的后端必须在任何键鼠输出前拒绝");
    Plan short_interval;short_interval.mask.enabled=false;
    short_interval.actions={key(Key::W,0,100),key(Key::SHIFT,20,1)};
    Fake delayed;delayed.delay_key=true;
    const auto missed=run_plan(delayed,short_interval,scale(),permission());
    require(missed.outcome==Outcome::FAILED&&missed.error.find("区间被错过")!=std::string::npos&&delayed.cleanups==1,
        "未被其他SHIFT区间覆盖的静步动作整段错过时仍须报错并清理");
}
void json_contract() {
    Plan p; p.actions = {key(Key::SPACE, 0, 20), turn(0, 50, -12.3)};
    p.map = "本地训练图"; p.location = "测试点";
    auto j = plan_json(p); Plan read; std::string error;
    require(parse_plan(j, read, error) && plan_json(read) == j, "JSON往返失真");
    const auto original = plan_json(read);
    auto bad = j; bad["actions"][0]["start_ms"] = 0.5;
    require(!parse_plan(bad, read, error) && plan_json(read) == original, "非整数时间被接受或破坏原方案");
    bad = j; bad["unexpected"] = true; require(!parse_plan(bad, read, error), "未知字段未拒绝");
    bad = j; bad["actions"][0]["key"] = "ESC"; require(!parse_plan(bad, read, error), "未知键未拒绝");
    bad = j; bad["schema_version"] = 4; require(!parse_plan(bad, read, error), "未知版本未拒绝");
    bad = j; bad.erase("voice_command"); require(!parse_plan(bad, read, error), "V3缺少口令字段未拒绝");
    bad = j; bad["voice_command"] = 12; require(!parse_plan(bad, read, error), "非文本口令未拒绝");
    bad = j; bad["voice_command"] = std::string(257, 'a');
    require(!parse_plan(bad, read, error), "超长口令未拒绝");
    auto voiced = j; voiced["voice_command"] = "跳箱"; voiced["map"] = "de_dust2";
    require(parse_plan(voiced, read, error) && plan_json(read) == voiced, "地图口令往返丢失或动作变化");
    auto legacy = j; legacy["schema_version"] = 1; legacy.erase("voice_command");
    require(parse_plan(legacy, read, error) && read.actions.size() == 2, "V1方案不兼容");
    require(read.voice_command.empty(), "V1口令未清空");
    legacy["actions"][0]["physical"] = true;
    require(!parse_plan(legacy, read, error), "V1未知字段被接受");
    p.actions.push_back(turn(20, 50, 12)); require(!validate_plan(p, error), "旋转重叠未拒绝");
}
void plan_team_json_contract() {
    Plan p; p.name = "T垃圾桶左 拱门烟"; p.map = "de_mirage";
    p.actions = {key(Key::SPACE, 0, 20)};
    const auto original = plan_json(p);
    require(!original.contains("team"), "未指定阵营的旧方案被增加字段");
    auto explicit_team = original; explicit_team["team"] = "T";
    Plan restored; std::string error;
    require(parse_plan(explicit_team, restored, error) && plan_json(restored) == explicit_team,
        "自定义名称方案的显式阵营无法解析或往返");
    require(restored.team == "T" && plan_team(restored) == "T", "自定义名称方案未使用显式T阵营");
    explicit_team["name"] = "Mirage T1 VIP烟"; explicit_team["team"] = "CT";
    require(parse_plan(explicit_team, restored, error) && plan_team(restored) == "CT" &&
        plan_json(restored) == explicit_team, "显式CT阵营未优先于旧名称推断或往返丢失");
    const auto preserved = plan_json(restored);
    for (const nlohmann::json invalid : {nlohmann::json("t"), nlohmann::json("UNKNOWN"),
            nlohmann::json(" T"), nlohmann::json(1), nlohmann::json(nullptr)}) {
        auto bad = explicit_team; bad["team"] = invalid;
        require(!parse_plan(bad, restored, error) && plan_json(restored) == preserved,
            "非法阵营被接受或解析失败破坏已有方案");
    }
    p.team = "UNKNOWN";
    require(!validate_plan(p, error), "内存方案的非法阵营未拒绝");
    p.team.clear();
    auto empty_team = original; empty_team["team"] = "";
    require(parse_plan(empty_team, restored, error) && restored.team.empty() && plan_json(restored) == original,
        "显式空阵营未恢复旧方案序列化结构");
    restored.team = "CT";
    require(parse_plan(original, restored, error) && restored.team.empty() && plan_json(restored) == original,
        "载入无阵营旧方案未清空上一个显式阵营");
    for (const int version : {1, 2}) {
        auto legacy = original; legacy["schema_version"] = version; legacy.erase("voice_command");
        require(parse_plan(legacy, restored, error) && restored.team.empty(), "旧版本无阵营方案不兼容");
        legacy["team"] = "T";
        require(!parse_plan(legacy, restored, error), "旧版本意外接受显式阵营字段");
    }
    const auto legacy_name = [&](const char* name, const char* expected) {
        p.name = name;
        require(plan_team(p) == expected, "旧方案名称的阵营推断行为变化");
    };
    legacy_name("Mirage T1 VIP烟", "T"); legacy_name("CT5 匪口烟", "CT");
    legacy_name("Mirage T来源烟", "T"); legacy_name("Mirage CT来源烟", "CT");
    legacy_name("T垃圾桶左 拱门烟", ""); legacy_name("Mirage T 自定义烟", "");
    legacy_name("MirageCT1 烟", ""); legacy_name("T未知 T1 烟", "");
    legacy_name("T1 CT2 烟", "CT");
}
void crouch_json_contract() {
    Plan p; p.name = "蹲姿拱门烟"; p.actions = {button(Button::LEFT,0,100)};
    const auto original = plan_json(p);
    require(!original.contains("crouch"), "旧方案不得被增加站姿字段");
    auto crouched = original; crouched["crouch"] = true;
    Plan restored; std::string error;
    require(parse_plan(crouched,restored,error) && restored.crouch && plan_json(restored)==crouched,
        "蹲姿参考标记必须能够生产解析和无损保存");
    crouched["team"] = "CT";
    require(parse_plan(crouched,restored,error) && restored.crouch && restored.team=="CT" &&
        plan_json(restored)==crouched, "可选阵营和蹲姿字段必须可同时保存");
    const auto preserved = plan_json(restored);
    for (const nlohmann::json invalid : {nlohmann::json(1),nlohmann::json("true"),nlohmann::json(nullptr)}) {
        auto bad = crouched; bad["crouch"] = invalid;
        require(!parse_plan(bad,restored,error) && plan_json(restored)==preserved,
            "非布尔蹲姿字段不得被接受或破坏已有草稿");
    }
    auto unknown = crouched; unknown["unexpected"] = true;
    require(!parse_plan(unknown,restored,error), "新增可选蹲姿不得放宽其他未知字段");
    crouched["crouch"] = false;
    auto standing = crouched; standing.erase("crouch");
    require(parse_plan(crouched,restored,error) && !restored.crouch && plan_json(restored)==standing,
        "显式false须省略输出并清空此前蹲姿");
    restored.crouch = true;
    require(parse_plan(original,restored,error) && !restored.crouch && plan_json(restored)==original,
        "旧方案缺省蹲姿必须恢复站姿及原结构");
    for (const int version : {1,2}) {
        auto old = original; old["schema_version"] = version; old.erase("voice_command"); old["crouch"] = true;
        require(!parse_plan(old,restored,error), "旧版schema不接受新增蹲姿字段");
    }
}
void by_map_metadata_json_contract() {
    Plan p; p.name = "Mirage T1 VIP烟"; p.map = "de_mirage";
    p.actions = {key(Key::SPACE, 0, 20)};
    const auto original = plan_json(p);
    require(!original.contains("name_zh") && !original.contains("sybz"), "旧方案不得被增加来源字段");
    auto with_metadata = original;
    with_metadata["name_zh"] = "Mirage A 默认烟";
    with_metadata["source_id"] = "lineup:test";
    with_metadata["source_url"] = "https://nades.ai/zh/mirage/smoke/test";
    with_metadata["standing_image_file"] = "images/standing/mirage/test.webp";
    with_metadata["standing_image_url"] = nullptr;
    with_metadata["recommended_throw_time"] = "1:02";
    with_metadata["usage_count_3m"] = 12;
    with_metadata["usage_rate_3m"] = 2.5;
    with_metadata["usage_count_total"] = 99;
    with_metadata["recent_throws_30d"] = nullptr;
    with_metadata["sybz"] = 1;
    with_metadata["source_updated"] = nullptr;
    with_metadata["source_published"] = "2026-12-01T00:00:00Z";
    with_metadata["retrieved_date"] = "2026-12-15T03:35:52Z";
    with_metadata["command"] = "setpos 0 0 0; setang 0 0 0";
    with_metadata["instructions"] = nlohmann::json::array({"传送到投掷位置并面向瞄点"});
    with_metadata["movement"] = "原地投";
    with_metadata["keys_text"] = "LMB";
    with_metadata["spawn_priority"] = true;
    with_metadata["side"] = "t";
    with_metadata["spawn_number_source"] = 1;
    with_metadata["destination_name"] = "A Default";
    with_metadata["intermediate_targets"] = nlohmann::json::array({nlohmann::json::array({1.0, 2.0, 3.0})});
    with_metadata["details_complete"] = true;
    with_metadata["origin"] = "nades_ai";
    with_metadata["verification"] = "source_read_not_game_tested";
    with_metadata["input_timeline"] = nullptr;
    Plan restored; std::string error;
    require(parse_plan(with_metadata, restored, error) && plan_json(restored) == with_metadata,
        "by-map 来源字段必须生产解析并无损往返");
    const auto preserved = plan_json(restored);
    auto bad = with_metadata; bad["sybz"] = 2;
    require(!parse_plan(bad, restored, error) && plan_json(restored) == preserved,
        "非法 sybz 不得被接受或破坏已载入方案");
    bad = with_metadata; bad["usage_rate_3m"] = 101;
    require(!parse_plan(bad, restored, error), "越界使用率不得被接受");
    bad = with_metadata; bad["standing_image_file"] = 5;
    require(!parse_plan(bad, restored, error), "非字符串站位图字段不得被接受");
    bad = with_metadata; bad["unexpected"] = true;
    require(!parse_plan(bad, restored, error), "来源字段扩展不得放宽未知字段拒绝");
    for (const int version : {1, 2}) {
        auto legacy = with_metadata; legacy["schema_version"] = version; legacy.erase("voice_command");
        require(!parse_plan(legacy, restored, error), "旧版schema不接受by-map来源字段");
    }
}
void crouch_execution_contract() {
    Plan p; p.name = "蹲姿W跳投"; p.crouch = true; p.mask.enabled = false;
    p.actions = {key(Key::CTRL,0,1), key(Key::W,40,100), key(Key::SPACE,80,40), button(Button::LEFT,0,100)};
    Fake f; f.ctrl = true; // 生产找点已持蹲；短CTRL区间不能使投掷期间站起。
    auto callbacks = permission(); bool delayed = false;
    callbacks.permitted = [&] {
        if (!delayed) { delayed = true; std::this_thread::sleep_for(std::chrono::milliseconds(8)); }
        return true;
    };
    callbacks.progress = [&](const Progress&) { require(f.ctrl,"蹲姿方案执行期间不得提前释放Ctrl"); };
    const auto result = run_plan(f,p,scale(),callbacks);
    require(result.outcome==Outcome::COMPLETED && result.cleanup_known,
        "已持蹲的W跳投不得将短CTRL段误判错过，或在W跳投期间提前站起");
    require(f.ctrl_on_w && f.ctrl_on_jump && !f.stood_before_button_release && f.ctrl_ups==0 && f.ctrl_at_cleanup,
        "W、跳跃、松鼠标均须保持蹲姿，Ctrl只由最终统一清理释放");
    const auto jump = std::find(f.events.begin(),f.events.end(),"space_down");
    const auto release = std::find(f.events.begin(),f.events.end(),"left_up");
    require(jump!=f.events.end() && release!=f.events.end() && jump<release &&
        !f.ctrl && !f.space && f.software==0 && f.cleanups==1,
        "保持原跳跃先于松鼠标顺序，并在最终归还全部软件键");
    Fake canceled; canceled.ctrl = true;
    auto cancel = permission(); cancel.canceled = [&] { return canceled.software!=0; };
    const auto stopped = run_plan(canceled,p,scale(),cancel);
    require(stopped.outcome==Outcome::CANCELED && stopped.cleanup_known && !canceled.ctrl && canceled.cleanups==1,
        "蹲姿W跳投取消须确认释放而不遗留Ctrl");
    Fake dirty; dirty.ctrl = true; dirty.fail_cleanup = true;
    const auto failed = run_plan(dirty,p,scale(),permission());
    require(failed.outcome==Outcome::FAILED && !failed.cleanup_known && dirty.cleanups==1,
        "蹲姿统一清理失败不得宣称释放已知");
    auto no_ctrl_action = p; no_ctrl_action.actions = {button(Button::LEFT,0,30)};
    Fake unsupported; unsupported.ctrl_supported = false;
    const auto refused = run_plan(unsupported,no_ctrl_action,scale(),permission());
    require(refused.outcome==Outcome::FAILED && unsupported.events.empty() && unsupported.cleanups==0,
        "蹲姿标记需要在任何输出前校验Ctrl能力，即使时间线无CTRL动作");
    p.crouch = false; p.actions[0].duration_ms = 30;
    Fake legacy;
    const auto old = run_plan(legacy,p,scale(),permission());
    require(old.outcome==Outcome::COMPLETED && legacy.ctrl_ups==1 && legacy.stood_before_button_release,
        "未启用蹲姿参考的旧方案保留原CTRL区间行为");
}
void recorded_tracks() {
    Plan p; p.mask.enabled = false;
    Action physical = key(Key::W, 0, 400); physical.physical = true;
    Action mask_w{ActionKind::MASK, Key::W, 80, 140};
    Action mask_a{ActionKind::MASK, Key::A, 120, 180};
    Action motion{ActionKind::MOVE, Key::W, 0, 400}; motion.dx = 81; motion.dy = -37;
    Action additive = motion; additive.dx = -21; additive.dy = 7;
    Action wheel{ActionKind::WHEEL, Key::W, 50, 20}; wheel.wheel = -2;
    p.actions = {physical, mask_w, mask_a, motion, additive, wheel};
    auto j = plan_json(p); Plan restored; std::string error;
    require(parse_plan(j, restored, error) && plan_json(restored) == j, "录制轨道序列化丢失字段");
    auto legacy = j; legacy["schema_version"] = 2; legacy.erase("voice_command");
    restored.voice_command = "旧口令";
    require(parse_plan(legacy, restored, error) && restored.voice_command.empty() && plan_json(restored) == j,
        "V2动作升级丢失或口令未清空");
    legacy["voice_command"] = "未声明的新字段";
    require(!parse_plan(legacy, restored, error), "V2意外接受新字段");
    Fake f; bool suppressed = false, resumed = false, independent = false;
    auto cb = permission(); cb.progress = [&](const Progress& progress) {
        if (progress.elapsed_ms >= 85 && progress.elapsed_ms < 210) {
            require(!(f.software & 1), "物理W屏蔽段被重新合成为软件W"); suppressed = true;
        }
        if (progress.elapsed_ms >= 225 && progress.elapsed_ms < 290) {
            require(f.software == 1 && f.masks == 2, "独立W/A屏蔽结束时间错误"); independent = true;
        }
        if (progress.elapsed_ms >= 310 && progress.elapsed_ms < 390 && f.software == 1 && f.masks == 0) resumed = true;
    };
    const auto result = run_plan(f, restored, scale(), cb);
    require(result.outcome == Outcome::COMPLETED && suppressed && resumed && independent, "录制屏蔽轨道未正确执行");
    require(f.dx == 60 && f.dy == -30 && f.wheels == -2 && f.wheel_calls == 1, "录制XY叠加或滚轮次数错误");
    require(f.cleanups == 1 && f.effective_keys() == 1, "录制完成未归还物理W");
    Fake canceled; cb = permission(); cb.canceled = [&] { return canceled.masks != 0; };
    const auto stopped = run_plan(canceled, p, scale(), cb);
    require(stopped.outcome == Outcome::CANCELED && canceled.cleanups == 1 && canceled.masks == 0,
        "录制屏蔽轨道取消未清理");
    p.actions.push_back(key(Key::W, 0, 400));
    Fake software; cb = permission(); bool software_kept = false;
    cb.progress = [&](const Progress& progress) {
        if (progress.elapsed_ms >= 85 && progress.elapsed_ms < 210) {
            require(software.software == 1, "物理屏蔽错误地屏蔽了软件W轨道"); software_kept = true;
        }
    };
    require(run_plan(software, p, scale(), cb).outcome == Outcome::COMPLETED && software_kept,
        "物理屏蔽错误地屏蔽了软件W轨道");
    Plan hidden; hidden.mask.enabled = false;
    auto hidden_w = key(Key::W, 10, 10); hidden_w.physical = true;
    hidden.actions = {key(Key::A, 0, 100), hidden_w, {ActionKind::MASK, Key::W, 0, 100}};
    Fake delayed; delayed.delay_key = true;
    require(run_plan(delayed, hidden, scale(), permission()).outcome == Outcome::COMPLETED,
        "完整屏蔽内的短物理轨道被误报为漏发");
}
void parallel_union_and_restore() {
    Fake f; Plan p;
    p.actions = {key(Key::SPACE, 0, 30), key(Key::A, 0, 50), key(Key::A, 20, 60),
        key(Key::D, 0, 80), key(Key::CTRL, 0, 80), turn(0, 80, -12.3)};
    bool observed_parallel = false;
    auto cb = permission(); cb.progress = [&](const Progress&) {
        if (f.space && f.ctrl && f.software == 10 && f.masks == 15) observed_parallel = true;
    };
    auto result = run_plan(f, p, scale(), cb);
    require(result.outcome == Outcome::COMPLETED && result.cleanup_known, "并行方案未完成");
    require(observed_parallel, "没有观察到组合键与屏蔽并行");
    require(f.keys == std::vector<int>({10, 0}), "同键重叠被提前释放或产生重复按下");
    require(f.dx == -123 && result.sent_dx == -123, "累计旋转舍入丢失角度");
    require(f.cleanups == 1 && f.effective_keys() == 1 && !f.space && !f.ctrl, "结束未归还物理W或未清理");
    require(f.events.front() == "mask" && f.events.back() == "cleanup", "屏蔽未先于跳跃或未清理");
}
void failures_and_cancel() {
    Plan p; p.actions = {key(Key::SPACE, 0, 100), key(Key::A, 0, 100), turn(0, 100, 10)};
    Fake canceled; auto cb = permission();
    cb.canceled = [&] { return canceled.software != 0; };
    auto r = run_plan(canceled, p, scale(), cb);
    require(r.outcome == Outcome::CANCELED && canceled.cleanups == 1 && !canceled.space && canceled.dx == 0,
        "键盘ACK后取消仍继续发送或未清理");
    Fake denied; cb = permission(); cb.permitted = [] { return false; };
    r = run_plan(denied, p, scale(), cb);
    require(r.outcome == Outcome::CANCELED && denied.events.empty(), "无许可仍发出设备指令");
    Fake failed; failed.fail_key = true;
    r = run_plan(failed, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && failed.cleanups == 1 && r.cleanup_known, "未知键盘ACK未承担清理责任");
    Fake dirty; dirty.fail_key = dirty.fail_cleanup = true;
    r = run_plan(dirty, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && !r.cleanup_known, "清理未知被宣称成功");
    Fake mouse; mouse.fail_move = true;
    r = run_plan(mouse, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && mouse.cleanups == 1, "鼠标失败未清理");
    Fake thrown; cb = permission(); cb.progress = [](const Progress&) { throw std::runtime_error("取消宿主"); };
    r = run_plan(thrown, p, scale(), cb);
    require(r.outcome == Outcome::FAILED && thrown.cleanups == 1, "宿主异常未收敛并清理");
}
void first_output_admission() {
    // 首动作前的空等待不能提前消费画面新鲜窗。
    Fake device; Plan p; p.mask.enabled = false; p.actions = {key(Key::A,40,30)};
    auto cb = permission(); bool expired = false; int checks = 0;
    cb.progress = [&](const Progress& progress) { if(progress.elapsed_ms >= 10) expired = true; };
    cb.first_output_permitted = [&] { ++checks; return !expired; };
    auto result = run_plan(device,p,scale(),cb);
    require(result.outcome == Outcome::CANCELED && checks == 1 && device.events.empty(),
        "等待首动作时提前消费验证结果或拒绝后仍输出");
    for (const auto kind : {ActionKind::KEY,ActionKind::BUTTON,ActionKind::MOVE,ActionKind::WHEEL}) {
        Fake denied; Action action; action.kind=kind; action.start_ms=0; action.duration_ms=20;
        action.dx=10; action.wheel=1; p.actions={action}; cb=permission();
        cb.first_output_permitted=[] {return false;};
        result=run_plan(denied,p,scale(),cb);
        require(result.outcome==Outcome::CANCELED && denied.events.empty() && denied.dx==0 && denied.wheel_calls==0,
            "一种实际设备输出绕过首次许可或虚构清理责任");
    }
    Fake accepted; p.actions={key(Key::A,0,30)}; cb=permission(); checks=0;
    cb.first_output_permitted=[&] {++checks;return true;};
    require(run_plan(accepted,p,scale(),cb).outcome==Outcome::COMPLETED && checks==1 && accepted.cleanups==1,
        "首次许可未保持一次消费及原动作清理");
}
void missed_interval_and_mask_window() {
    Fake covered; covered.delay_key = true; Plan overlap; overlap.mask.enabled = false;
    overlap.actions = {key(Key::A, 0, 100), key(Key::A, 10, 1)};
    auto covered_result = run_plan(covered, overlap, scale(), permission());
    require(covered_result.outcome == Outcome::COMPLETED && covered.keys == std::vector<int>({2, 0}),
        "同键持续按住已经覆盖的短区间被错误判定为漏发");
    Fake delayed; delayed.delay_key = true; Plan p; p.mask.enabled = false;
    p.actions = {key(Key::A, 0, 100), key(Key::SPACE, 10, 10)};
    auto r = run_plan(delayed, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && r.error.find("错过") != std::string::npos && delayed.cleanups == 1,
        "跨过完整按键区间被静默当成完成");
    Fake f; p.mask = {true, 1, 0, 30}; p.actions = {key(Key::A, 0, 80)};
    bool restored_during_action = false;
    auto cb = permission(); cb.progress = [&](const Progress& progress) {
        if (progress.elapsed_ms >= 30 && f.software == 2 && f.effective_keys() == 3) restored_during_action = true;
    };
    r = run_plan(f, p, scale(), cb);
    require(r.outcome == Outcome::COMPLETED && restored_during_action, "独立屏蔽结束未刷新物理状态");
    require(f.mask_bits == std::vector<int>({1, 1}), "屏蔽范围错误");
}
void button_contract_and_jump_order() {
    Plan p; p.mask.enabled = false;
    p.actions = {button(Button::RIGHT, 0, 80), button(Button::LEFT, 0, 80), key(Key::SPACE, 80, 40)};
    auto j = plan_json(p); Plan parsed; std::string error;
    require(parse_plan(j, parsed, error) && plan_json(parsed) == j, "按钮方案往返丢失");
    auto bad = j; bad["actions"][0]["button"] = "middle";
    require(!parse_plan(bad, parsed, error), "未知鼠标按钮未拒绝");
    bad = j; bad["actions"][0]["physical"] = true;
    require(!parse_plan(bad, parsed, error), "按钮物理字段未拒绝");
    bad = j; bad["schema_version"] = 2; bad.erase("voice_command");
    require(!parse_plan(bad, parsed, error), "旧版本意外接受新按钮动作");
    Fake f; const auto result = run_plan(f, p, scale(), permission());
    require(result.outcome == Outcome::COMPLETED && result.cleanup_known && !f.left && !f.right,
        "双键跳投未完成或未释放");
    const auto jump = std::find(f.events.begin(), f.events.end(), "space_down");
    const auto left_up = std::find(f.events.begin(), f.events.end(), "left_up");
    const auto right_up = std::find(f.events.begin(), f.events.end(), "right_up");
    require(jump != f.events.end() && jump < left_up && jump < right_up, "松按钮先于同刻跳跃");
    require(f.left_ups == 2 && f.right_ups == 2 && f.cleanups == 1, "双键未分别承担最终释放责任");
    Fake unsupported; unsupported.button_supported = false;
    const auto rejected = run_plan(unsupported, p, scale(), permission());
    require(rejected.outcome == Outcome::FAILED && unsupported.events.empty(), "不支持按钮的设备仍输出");
}
void button_failure_cleanup_and_missed_interval() {
    Plan p; p.mask.enabled = false;
    p.actions = {button(Button::LEFT, 0, 80), button(Button::RIGHT, 0, 80)};
    Fake canceled; auto cb = permission(); cb.canceled = [&] { return canceled.left && canceled.right; };
    auto r = run_plan(canceled, p, scale(), cb);
    require(r.outcome == Outcome::CANCELED && r.cleanup_known && canceled.left_ups == 1 && canceled.right_ups == 1,
        "取消未释放所有已尝试按钮");
    Fake unknown; unknown.fail_button_down = true;
    r = run_plan(unknown, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && r.cleanup_known && unknown.left_ups == 1 && unknown.right_ups == 0,
        "按钮按下ACK未知未清理或清理无关按钮");
    Fake dirty; dirty.fail_button_up = true;
    r = run_plan(dirty, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && !r.cleanup_known && dirty.right_ups == 1 && dirty.left_ups >= 1,
        "一侧清理失败跳过另一侧或假报已释放");
    Fake shared; shared.shared_button_fault = true;
    r = run_plan(shared, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && !r.cleanup_known, "共享按钮故障被单侧ACK掩盖");
    Fake delayed; delayed.delay_key = true;
    p.actions = {key(Key::A, 0, 100), button(Button::LEFT, 10, 1)};
    r = run_plan(delayed, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && r.error.find("错过") != std::string::npos && delayed.left_ups == 0,
        "完整短按钮区间错过仍被当作成功");
    Fake at_start; at_start.delay_key = true;
    p.actions = {key(Key::A, 0, 100), button(Button::LEFT, 0, 1)};
    r = run_plan(at_start, p, scale(), permission());
    require(r.outcome == Outcome::FAILED && at_start.left_ups == 0 && !at_start.left,
        "键盘ACK跨过按钮区间仍补发过期按下");
    Fake covered; p.actions = {button(Button::LEFT, 0, 100), button(Button::LEFT, 10, 1)};
    cb = permission(); bool slept = false;
    cb.progress = [&](const Progress&) { if (!slept) { slept = true; std::this_thread::sleep_for(std::chrono::milliseconds(30)); } };
    r = run_plan(covered, p, scale(), cb);
    require(r.outcome == Outcome::COMPLETED && std::count(covered.events.begin(), covered.events.end(), "left_down") == 1,
        "重叠按钮区间未按并集执行");
    Fake ordered; p.actions = {button(Button::LEFT, 0, 80), button(Button::RIGHT, 0, 40)};
    cb = permission(); slept = false;
    cb.progress = [&](const Progress&) {
        if (!slept) { slept = true; std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    };
    r = run_plan(ordered, p, scale(), cb);
    const auto right_up = std::find(ordered.events.begin(), ordered.events.end(), "right_up");
    const auto left_up = std::find(ordered.events.begin(), ordered.events.end(), "left_up");
    require(r.outcome == Outcome::COMPLETED && right_up != ordered.events.end() && right_up < left_up,
        "同轮跨过两个结束时刻后颠倒了先松右键再松左键的配方顺序");
}
void validate_directory(const std::filesystem::path& directory) {
    require(std::filesystem::is_directory(directory), "方案目录不存在");
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() != ".json" || entry.path().filename() == "manifest.json") continue;
        require(entry.is_regular_file() && !entry.is_symlink(), "方案必须为普通文件");
        require(entry.file_size() <= 16 * 1024 * 1024, "方案文件超过16MiB");
        std::ifstream input(entry.path(), std::ios::binary);
        require(static_cast<bool>(input), "无法读取方案文件");
        try {
            nlohmann::json document; input >> document;
            Plan parsed, restored; std::string error;
            if (!parse_plan(document, parsed, error)) throw std::runtime_error(error);
            const auto canonical = plan_json(parsed);
            if (!parse_plan(canonical, restored, error)) throw std::runtime_error(error);
            require(plan_json(restored) == canonical, "方案往返不一致");
        } catch (const std::exception& e) {
            throw std::runtime_error(entry.path().filename().string() + ": " + e.what());
        }
        ++count;
    }
    require(count > 0, "方案目录没有待校验JSON");
    std::cout << "方案目录生产解析及往返通过：" << count << " 条；未执行任何方案\n";
}
void atomic_jumpthrow_lead_and_freezetime_guard() {
    // 1) 同刻 W+SPACE+左键释放：必须走原子 set_keyboard_state，SPACE DOWN 早于 LEFT UP >=8ms，且 SPACE 持有 >=80ms
    Plan p;
    p.mask = {true, 15, 1000, 0};
    p.actions = {button(Button::LEFT, 0, 1000), key(Key::SPACE, 1000, 40), key(Key::W, 1000, 100)};
    Fake dev;
    auto cb = permission();
    auto t0 = std::chrono::steady_clock::now();
    bool freeze_flag = true;
    cb.pin_hold_active = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 20;
    };
    cb.in_freezetime = [&] {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (elapsed >= 70) freeze_flag = false;
        return freeze_flag;
    };
    const auto r = run_plan(dev, p, scale(), cb);
    require(r.outcome == Outcome::COMPLETED && r.cleanup_known, "跳投原子执行与冻结期等待须成功完成并清理");
    require(dev.atomic_kb_called, "跳投组合键必须通过原子 set_keyboard_state 下发");
    std::chrono::steady_clock::time_point t_space_down{}, t_space_up{}, t_left_up{};
    for (const auto& [name, ts] : dev.timed_events) {
        if (name == "space_down" && t_space_down == std::chrono::steady_clock::time_point{}) t_space_down = ts;
        if (name == "space_up" && t_space_up == std::chrono::steady_clock::time_point{}) t_space_up = ts;
        if (name == "left_up" && t_left_up == std::chrono::steady_clock::time_point{}) t_left_up = ts;
    }
    const auto lead_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_left_up - t_space_down).count();
    const auto hold_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_space_up - t_space_down).count();
    require(lead_ms >= 8, "跳投 SPACE DOWN 必须早于 LEFT UP 至少 8ms");
    require(hold_ms >= 75, "跳投 40ms 短 SPACE 脉冲必须自动抬升至 >=80ms（允许 5ms 调度误差）");
    require(std::chrono::duration_cast<std::chrono::milliseconds>(t_space_down - t0).count() >= 65,
            "出生点跳投处于 FREEZETIME 时必须保持拉环等待离开冻结期后再起跳");
}
}
int main(int argc, char** argv) {
    try {
        if (argc != 1) {
            require(argc == 3 && std::string(argv[1]) == "--validate-directory", "用法：--validate-directory PATH");
            validate_directory(std::filesystem::u8path(argv[2]));
            return 0;
        }
        shift_json_contract(); shift_execution_contract(); crouch_execution_contract(); crouch_json_contract();
        by_map_metadata_json_contract();
        json_contract(); plan_team_json_contract(); parallel_union_and_restore(); failures_and_cancel(); missed_interval_and_mask_window(); recorded_tracks();
        button_contract_and_jump_order(); button_failure_cleanup_and_missed_interval();
        first_output_admission();
        atomic_jumpthrow_lead_and_freezetime_guard();
        std::cout << "身法时间轴专项通过\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
