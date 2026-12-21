#ifndef MOVEMENT_RADAR_ASSIST_H
#define MOVEMENT_RADAR_ASSIST_H

#include "config/config.h"
#include "mouse/mouse.h"
#include "movement/timeline.h"
#include "radar/movement_anchors.h"
#include "radar/position.h"
#include "radar/service.h"
#include "weapon/weapon.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace movement::radar_assist {

enum class State {
    IDLE,
    NEARBY,
    SWITCHING_KNIFE,
    WALKING,
    ALIGNING_YAW,
    RUNNING,
    STUCK,
    COMPLETED,
    FAILED,
    COOLDOWN,
};

const char* state_name(State s) noexcept;

// 判断 GSI 原始武器名是否为匕首/刀（持刀跑速 250 u/s）。
bool is_knife_weapon_name(const std::string& raw_name) noexcept;
// 判断 GSI 快照是否处于新鲜、存活（health>0）且当前手持刀状态（注意：刀/手雷在 GSI 中 status=NON_FIREARM、valid=false）。
bool is_holding_knife_snapshot(const weapon::WeaponSnapshot& snap,
                               std::chrono::steady_clock::time_point now) noexcept;
// 判断执行期间是否发生受击掉血或生命归零。
bool is_health_dropped(std::optional<int> start_health,
                       std::optional<int> current_health) noexcept;
// 判断物理键鼠是否存在主动人工干预（物理左键、右键或 WASD 任意按下）。
bool has_manual_override_input(const InputSnapshot& snap) noexcept;

struct WalkCommand {
    bool settled = false;
    bool w = false, a = false, s = false, d = false, shift = false;
    int pulse_ms = 0;
    int interval_ms = 0;
    double distance_u = 0;
    double relative_angle_deg = 0;
};

// 8 方向分级雷达走位决策（纯函数，用于连续滑行与近距精调）。
WalkCommand compute_walk_command(double rx, double ry, double yaw_game_deg,
                                 double target_x, double target_y,
                                 double pos_tolerance_u) noexcept;
// 计算 WASD 掩码的反方向急停键（W↔S, A↔D），用于连续滑行到位前的干脆刹车。
std::uint8_t opposite_wasd_mask(std::uint8_t mask) noexcept;

// Pure-Pursuit 行进间瞄准角：给出当前坐标 (rx, ry)、起跳门控点 (gate_x, gate_y) 与起跳朝向 gate_yaw，
// 返回引导玩家以纯 W 满速丝滑切入起跳线并自然对齐 gate_yaw 的水平目标朝向（度）。
struct PurePursuitOutput {
    double s_remaining_u = 0.0; // 距门控点的纵向剩余距离（>0 表示在门控点后方）
    double lateral_err_u = 0.0; // 相对起跳线的横向偏差（>0 在线左侧，<0 在线右侧）
    double target_yaw_deg = 0.0;
};
PurePursuitOutput compute_pure_pursuit(double rx, double ry,
                                       double gate_x, double gate_y,
                                       double gate_yaw_deg,
                                       double lookahead_u = 42.0) noexcept;

// flying 过门触发沿航向实时外推：s_radar_u 为距门控点剩余纵向距离（>0 在门后），
// 返回外推后的等效剩余纵向距离 s_eff_u（<=0 表示已到/越过门控点）。
// age_ms 钳位到 [0, 40] ms，避免过期旧帧大外推误触发；v_forward_u_s<=0（静止）不前推。
double compute_flying_s_eff(double s_radar_u,
                            double v_forward_u_s,
                            std::int64_t age_ms,
                            double lead_ms,
                            double dt_since_frame_s = 0.0) noexcept;
// 判断 flying 过门触发时刻的雷达帧龄是否新鲜（[0, 60] ms）。
bool is_flying_trigger_frame_fresh(std::int64_t age_ms) noexcept;

struct CycleConfig {
    bool continuous_glide = true;
    double glide_shift_dist_u = 44.0;
    double glide_stop_dist_u = 12.5;
    int brake_pulse_ms = 55;
    int glide_max_ms = 4500;
    int glide_stuck_ms = 900;
    int radar_glitch_grace_ms = 480;
    int max_walk_steps = 20;
    int stuck_step_limit = 5;
    double stuck_progress_u = 1.5;
    int settle_wait_ms = 110;
    int yaw_max_steps = 6;
    int yaw_wait_after_move_ms = 105;
    int yaw_frame_timeout_ms = 450;
    int max_counts_per_chunk = 38;
    int chunk_interval_ms = 3;
    int position_max_age_ms = 800;
};

struct CycleCallbacks {
    // 无取消/无掉血/无手动让权/无急停/无切枪/前台有效/无互斥阻塞时返回 true；false 立即中止并清理。
    std::function<bool()> active;
    // 可选：当 active() 返回 false 时提供具体中止原因文案（如“受击掉血”“手动让权”“再按取消”）。
    std::function<std::string()> cancel_reason;
    // 读取最新雷达位置快照（含 valid/refined/world_x/world_y/yaw_game/age_ms）。
    std::function<std::optional<radar::Position>()> latest_position;
    // 请求一帧新雷达朝向（用于水平 yaw 闭环）。
    std::function<std::optional<radar::YawReading>(std::chrono::milliseconds)> request_yaw;
    // 状态变化回调（用于实时更新 /movement-hud.json）。
    std::function<void(State, const std::string&, double dist_u, double dyaw_deg)> on_state;
};

struct CycleResult {
    State final_state = State::FAILED;
    bool completed = false;
    bool canceled = false;
    bool stuck = false;
    bool cleanup_known = true;
    int walk_steps = 0;
    int yaw_steps = 0;
    double final_distance_u = 0;
    double final_yaw_delta_deg = 0;
    std::int64_t trig_radar_age_ms = -1;
    double trig_s_eff = 0.0;
    std::string message;
};

// 同步串行执行：APPROACH_POS（8方向分级走位+防卡死+停稳）→ ALIGN_YAW（仅水平dx，不动pitch）
// → 位置复核 → movement::timeline::run_plan；全程由单一 KMBOX 独占，任何中止均执行键盘清理。
CycleResult run_assist_cycle(IMouseController& device,
                             const radar::MovementAnchor& anchor,
                             const movement::timeline::Plan& plan,
                             const movement::Config& move_config,
                             const CycleConfig& cycle_config,
                             const CycleCallbacks& callbacks) noexcept;

// 后台托管服务：触发键按下沿通过启动检查后先点按主键盘 3，确认切刀再执行身法。
class Service final {
public:
    Service();
    ~Service();
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    bool start(std::shared_ptr<radar::Service> radar,
               std::shared_ptr<weapon::GsiReceiver> gsi,
               std::filesystem::path plans_root = "cache/movement/plans") noexcept;
    // 所有读操作均在同一工作线程调用。回放与实机共用触发、租约和动作入口。
    struct Sources {
        std::function<std::optional<radar::Position>()> position;
        std::function<std::vector<radar::MovementAnchor>()> anchors;
        std::function<std::optional<radar::YawReading>(std::chrono::milliseconds)> yaw;
        std::function<weapon::WeaponSnapshot()> weapon;
    };
    bool start(Sources sources, std::filesystem::path plans_root) noexcept;
    void stop() noexcept;

    // 主线程每轮更新最新运行态上下文（设备、配置、是否被急停/道具/调试阻塞）。
    void update_context(const AppConfig& config,
                        std::shared_ptr<IMouseController> device,
                        bool blocked) noexcept;

    // 当 Runtime 运行时，在驱动 KMBOX 输出前借用独占输出租约（暂停 AutoStop/Aim/Trigger/Recoil），
    // 并在身法结束后通过 RAII 自动归还，彻底消除双模块抢 KMBOX 通道。
    struct OutputLease {
        std::function<bool()> valid;
        std::function<void(bool cleanup_known)> finish;
    };
    using OutputLeaseAcquirer = std::function<OutputLease(std::atomic_bool&, std::string&)>;
    void set_output_lease_acquirer(OutputLeaseAcquirer acquirer) noexcept;

    // true 表示身法助手正在驱动 KMBOX 输出（走位/水平转/执行身法），主循环应与 Runtime 互斥。
    bool active() const noexcept;

    // 同点位/附近存在多个身法候选时，按 ']' 键请求循环切换到下一个身法点位。
    void request_cycle_anchor() noexcept;
    bool has_multiple_candidates() const noexcept;

    // 返回供 /movement-hud.json 输出的只读 JSON 字符串。
    std::string hud_json() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace movement::radar_assist

#endif
