#ifndef MOVEMENT_TIMELINE_H
#define MOVEMENT_TIMELINE_H

#include "movement/movement.h"
#include <nlohmann/json.hpp>
#include <vector>

// 调试编辑器和后续地图入口共用的数据与同步执行契约；调用方负责设备独占和线程。
namespace movement::timeline {
enum class ActionKind { KEY, TURN, MASK, MOVE, WHEEL, BUTTON };
enum class Key { W, A, S, D, SPACE, CTRL, SHIFT };
enum class Button { LEFT, RIGHT };
struct Action {
    ActionKind kind = ActionKind::KEY;
    Key key = Key::W;
    int start_ms = 0;
    int duration_ms = 100;
    double angle_degrees = 25.0; // 负数左转，正数右转。
    bool physical = false; // 录制物理按键轨道，先扣除同键屏蔽区间再合并软件轨道。
    int dx = 0, dy = 0, wheel = 0;
    Button button = Button::LEFT;
};
struct Mask {
    bool enabled = true;
    int wasd = 15;
    int start_ms = -1; // -1：首次脚本空格；没有空格则不屏蔽。
    int duration_ms = 0; // 0：持续到动作结束。
};
struct Plan {
    std::string name = "新身法方案", map, location, notes, voice_command;
    std::vector<Action> actions;
    Mask mask;
    std::string team; // 空值保留旧方案按名称推断阵营的行为。
    bool crouch = false; // 蹲姿参考需要整段保持，独立于原CTRL动作区间。
    std::string tactics; // 选填：投掷后的进攻/防守后续打法提示，仅展示，不参与设备执行。
    // 选填：by-map 来源元数据，按顶层字段无损保存；仅展示/追溯，不参与执行与
    // 参考图身份比较，避免导入来源信息变化使已有站位/瞄点资源失效。
    nlohmann::json by_map = nlohmann::json::object();
};
bool validate_plan(const Plan&, std::string& error) noexcept;
bool parse_plan(const nlohmann::json&, Plan&, std::string& error) noexcept;
nlohmann::json plan_json(const Plan&);
std::string plan_team(const Plan&);
int duration_ms(const Plan&) noexcept;
// 计算方案开场静态拉环结束时刻：最早的 start_ms==0 鼠标按钮释放时刻与最早的 start_ms>0 后续动作起点之较小值；
// 没有 start_ms==0 鼠标按钮时返回 0。
int pin_hold_cut_ms(const Plan&) noexcept;
struct Progress { int elapsed_ms = 0, total_ms = 0, sent_dx = 0; };
struct Callbacks {
    std::function<bool()> permitted;
    std::function<bool()> canceled;
    std::function<void(const Progress&)> progress;
    // 仅在首个实际设备调用前消费；等待动作开始的许可轮询不能冒充已经输出。
    std::function<bool()> first_output_permitted;
    // 可选：道具按住拉环门。非空且方案含开场鼠标按键时，按下即进入拉环并保持直至返回 false，
    // 随后从 pin_hold_cut_ms 立即续接跳投/W/松键等后续动作；进入前已为 false 时零输出取消。
    std::function<bool()> pin_hold_active;
    std::function<void(int)> pin_hold_progress;
    // 可选：出生点跳投冻结期末尾保护，返回 true 表示当前仍在 FREEZETIME。
    std::function<bool()> in_freezetime;
};
enum class Outcome { COMPLETED, CANCELED, FAILED };
struct Result {
    Outcome outcome = Outcome::FAILED;
    bool cleanup_known = true;
    bool early_pin_release = false;
    int sent_dx = 0;
    double elapsed_ms = 0; // 包含设备确认和最终清理的实际墙钟耗时。
    std::string error;
};
// 启动动作或前置切刀前共用的方案、灵敏度及设备能力检查，不发送输入。
bool validate_output(const IMouseController&, const Plan&, const movement::Config&, std::string& error) noexcept;
// 不创建线程、不订阅物理输入；每次发送前重查许可，任何键盘尝试之后都承担清理责任。
Result run_plan(IMouseController&, const Plan&, const movement::Config&, const Callbacks&) noexcept;
}
#endif
