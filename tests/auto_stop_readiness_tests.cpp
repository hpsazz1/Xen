#include "auto_stop_probe/readiness_internal.h"
#include "source_context/source_context_internal.h"
#include <iostream>
#include <stdexcept>

namespace {
using namespace auto_stop_probe_detail;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
source_context::SourceContextSnapshot focus_ready() { return {true, true, 1, 1, 10}; }
InputSnapshot input_ready() {
    InputSnapshot input; input.status = InputMonitorStatus::READY; input.state_valid = true; input.sequence = 1; return input;
}
void gate_matrix() {
    const auto focus = focus_ready(); const auto input = input_ready();
    require(evaluate_counterpulse_readiness(focus, input, true, false)["ready"], "完整许可应即刻有效");
    for (const auto status : {InputMonitorStatus::CLOSED, InputMonitorStatus::UNVERIFIED,
        InputMonitorStatus::WAITING, InputMonitorStatus::STALE, InputMonitorStatus::FAILURE}) {
        auto bad = input; bad.status = status;
        require(!evaluate_counterpulse_readiness(focus, bad, true, false)["ready"].get<bool>(), "非READY不得放行");
    }
    auto first = InputSnapshot{}; first.status = InputMonitorStatus::WAITING;
    require(evaluate_counterpulse_readiness(focus, first, true, false)["reason"] == "MONITOR_WAITING", "首包未知不得视为全松");
    for (int field = 0; field < 4; ++field) {
        auto bad = focus;
        if (field == 0) bad.available = false;
        if (field == 1) bad.focused = false;
        if (field == 2) bad.session_id = 0;
        if (field == 3) bad.sequence = 0;
        require(!evaluate_counterpulse_readiness(bad, input, true, false)["ready"].get<bool>(), "焦点许可不完整不得放行");
    }
    auto invalid = input; invalid.state_valid = false;
    require(!evaluate_counterpulse_readiness(focus, invalid, true, false)["ready"].get<bool>(), "无效键态不得放行");
    invalid = input; invalid.sequence = 0;
    require(!evaluate_counterpulse_readiness(focus, invalid, true, false)["ready"].get<bool>(), "无序号不得放行");
    require(evaluate_counterpulse_readiness(focus, input, false, false)["reason"] == "MONITOR_POLL_FAILED", "读取失败独立分类");
    constexpr int keys[]{0x57, 0x41, 0x53, 0x44, 1, 2, 4, 5, 6};
    for (unsigned i = 0; i < 9; ++i) {
        auto held = input; held.virtual_keys[keys[i]] = true;
        const auto result = evaluate_counterpulse_readiness(focus, held, true, false);
        require(result["reason"] == "PHYSICAL_KEYS_HELD" && result["blocked_keys"] == (1U << i), "九个阻塞键逐位准确记录");
    }
    auto other = input; other.virtual_keys['B'] = true;
    require(evaluate_counterpulse_readiness(focus, other, true, false)["blocked_keys"] == 0, "非白名单按键不得记录");
    auto end = input; end.virtual_keys[0x23] = true;
    require(evaluate_counterpulse_readiness({}, end, true, false)["reason"] == "USER_CANCELLED", "End优先于焦点失败");
    const auto concurrent = evaluate_counterpulse_readiness({}, first, true, true);
    require(concurrent["flags"]["cancelled"] && concurrent["flags"]["source_unavailable"] &&
        concurrent["flags"]["monitor_waiting"], "并列失败保留且取消优先");
}
void stability_matrix() {
    auto focus = focus_ready(); auto input = input_ready(); CounterpulseReadinessAccumulator gate;
    require(!gate.update(focus, input, true, false, 0)["ready"].get<bool>(), "首个就绪快照必须等待");
    require(!gate.update(focus, input, true, false, 299999999)["ready"].get<bool>(), "不足300ms不得放行");
    require(gate.update(focus, input, true, false, 300000000)["ready"], "完整300ms连续许可放行");
    input.virtual_keys['A'] = true;
    require(gate.update(focus, input, true, false, 310000000)["continuous_ready_ns"] == 0, "持键重置窗口");
    input.virtual_keys['A'] = false;
    require(!gate.update(focus, input, true, false, 320000000)["ready"].get<bool>(), "释放后重建窗口");
    require(gate.update(focus, input, true, false, 620000000)["ready"], "新窗口独立完成");
    focus.session_id = 2;
    require(!gate.update(focus, input, true, false, 630000000)["ready"].get<bool>(), "源会话变更重置窗口");
    require(gate.update(focus, input, true, false, 629000000)["reason"] == "CLOCK_REGRESSION", "倒退时钟拒绝放行");
    require(gate.update(focus, input, true, true, 640000000)["reason"] == "USER_CANCELLED", "显式取消优先");
    require(gate.update(focus, input, true, false, 1000000000)["reason"] == "USER_CANCELLED", "取消后同一事务不得恢复");
    CounterpulseReadinessAccumulator sequence_gate;
    focus.sequence = 2; input.sequence = 2;
    sequence_gate.update(focus, input, true, false, 0);
    input.sequence = 1;
    require(sequence_gate.update(focus, input, true, false, 300000000)["reason"] == "READINESS_SEQUENCE_REGRESSION", "输入序号倒退重置窗口");
}
void accepted_source_discontinuity() {
    using namespace source_context::detail;
    using namespace std::chrono_literals;
    for (const bool discontinuity : {false, true}) {
        Evidence evidence;
        Message response;
        response.response = true; response.session = 11; response.process_name = "fixture.exe";
        const auto start = Clock::time_point{} + 1s;
        auto accept = [&](Focus focus, int milliseconds, std::uint64_t sequence) {
            response.focus = focus; response.sequence = sequence; ++response.nonce[0];
            const auto now = start + std::chrono::milliseconds(milliseconds);
            evidence.begin(response.nonce, now);
            require(evidence.accept(response, "fixture.exe", now, 1000), "真实Evidence接受合成事实");
            return evidence.snapshot(now);
        };
        const auto initial = accept(Focus::Foreground, 0, 1);
        auto input = input_ready();
        CounterpulseReadinessAccumulator gate;
        gate.update(initial, input, true, false, 0);
        if (discontinuity) accept(Focus::Background, 200, 2);
        const auto recovered = accept(Focus::Foreground, 299, 17);
        require(discontinuity ? recovered.control_safety_epoch > initial.control_safety_epoch :
            recovered.control_safety_epoch == initial.control_safety_epoch, "健康跳号不增epoch，实际断点持久增加");
        const auto result = gate.update(recovered, input, true, false, 300000000);
        std::cout << "readiness discontinuity=" << discontinuity << " ready=" << result["ready"] << '\n';
        require(result["ready"].get<bool>() == !discontinuity, "300ms就绪窗口不得跨已接受的来源断点");
        if (discontinuity)
            require(gate.update(recovered, input, true, false, 600000000)["ready"], "新epoch重新累计300ms后允许就绪");
    }
}
void software_waiting_dual_path_contracts() {
    const auto focus = focus_ready();
    InputSnapshot waiting{};
    waiting.status = InputMonitorStatus::WAITING;
    waiting.state_valid = false;
    waiting.sequence = 0;
    const auto strict = evaluate_counterpulse_readiness(focus, waiting, true, false, false);
    require(!strict["ready"].get<bool>() && strict["reason"] == "MONITOR_WAITING" &&
        strict["key_state_path"] == "PHYSICAL_MONITOR_REQUIRED" &&
        !strict["flags"]["software_key_state_fallback"].get<bool>(),
        "默认实体路径仍须拒绝未见首包的WAITING");
    const auto dual = evaluate_counterpulse_readiness(focus, waiting, true, false, true);
    require(dual["ready"].get<bool>() && dual["reason"] == "READY" &&
        dual["key_state_path"] == "SOFTWARE_ONLY_MONITOR_WAITING" &&
        dual["flags"]["monitor_waiting"].get<bool>() &&
        !dual["flags"]["monitor_invalid"].get<bool>() &&
        dual["flags"]["software_key_state_fallback"].get<bool>() &&
        dual["monitor"]["code"] == "WAITING" &&
        !dual["monitor"]["state_valid"].get<bool>() &&
        dual["monitor"]["sequence"] == 0,
        "显式软件键态路径允许WAITING准入且严禁伪造monitor遥测字段");
    for (const auto bad_status : {InputMonitorStatus::CLOSED, InputMonitorStatus::UNVERIFIED,
        InputMonitorStatus::STALE, InputMonitorStatus::FAILURE}) {
        auto bad = waiting;
        bad.status = bad_status;
        require(!evaluate_counterpulse_readiness(focus, bad, true, false, true)["ready"].get<bool>(),
            "软件回退仅限健康WAITING，其余异常状态仍须拒绝");
    }
    CounterpulseReadinessAccumulator gate(true);
    require(!gate.update(focus, waiting, true, false, 0)["ready"].get<bool>(), "软件路径仍须遵守300ms连续稳定窗口");
    const auto ready_waiting = gate.update(focus, waiting, true, false, 300000000);
    require(ready_waiting["ready"].get<bool>() && ready_waiting["key_state_path"] == "SOFTWARE_ONLY_MONITOR_WAITING" &&
        !ready_waiting["flags"]["monitor_ever_ready"].get<bool>(),
        "软件路径满300ms后放行并如实标记未见实体首帧");
    auto physical = input_ready();
    const auto promoted = gate.update(focus, physical, true, false, 310000000);
    require(!promoted["ready"].get<bool>() && promoted["key_state_path"] == "PHYSICAL_MONITOR_VERIFIED" &&
        promoted["flags"]["monitor_ever_ready"].get<bool>(),
        "收到实体首帧后立即提升为物理路径并重新确认稳定窗口");
    require(gate.update(focus, physical, true, false, 610000000)["ready"].get<bool>(),
        "提升为物理路径后满300ms正常放行");
    const auto regressed_to_waiting = gate.update(focus, waiting, true, false, 620000000);
    require(!regressed_to_waiting["ready"].get<bool>() && regressed_to_waiting["reason"] == "MONITOR_WAITING" &&
        regressed_to_waiting["flags"]["monitor_invalid"].get<bool>(),
        "曾收到实体首帧后退回WAITING必须拒绝放行");
}
}
int main() {
    try { gate_matrix(); stability_matrix(); accepted_source_discontinuity(); software_waiting_dual_path_contracts(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    std::cout << "就绪纯状态专项通过：首包、焦点、全松、取消、连续许可及诊断白名单\n";
}
