// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef XEN_OBS_GRENADE_MODEL_H
#define XEN_OBS_GRENADE_MODEL_H

#include <nlohmann/json.hpp>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace xen_obs {
using Json = nlohmann::json;

struct View {
    bool visible = false;
    Json payload = Json::object();
};

// 只解释只读HTTP快照；不选择方案、不发送游戏输入。
class Model {
public:
    View update(const Json& selection, const Json& reference, const Json& catalog,
                const std::string& base_url);
    void reset();
private:
    std::string seen_request_, display_request_;
    bool initialized_ = false, displayed_ = false;
};

// 只管理一次采集的等待状态；子进程启停与采集文件仍由调用方持有。
class CaptureJobState {
public:
    bool start(std::uint64_t now_ms);
    std::optional<std::string> poll(std::uint64_t now_ms, std::optional<int> exit_code,
                                    const Json& status);
    bool running() const { return running_; }
private:
    std::uint64_t started_ms_ = 0;
    bool running_ = false;
};

// 菜单打开时记录回执基线；同方案也必须收到新的实际选择回执才关闭。
class MenuSelectionState {
public:
    void open(const Json& selection);
    bool should_close(const Json& selection);
    void reset();
private:
    std::string generation_, request_id_;
    bool opened_ = false, baseline_known_ = false, pending_after_open_ = false;
};

std::string percent_encode(std::string_view value, bool file_path = false);
std::string file_url(const std::filesystem::path& path);
bool valid_plan_id(std::string_view value);
// 菜单选择与 HUD 直达图卡共享相同的站位总图、独立截图及瞄点资源绑定。
void bind_reference_images(Json& card, const std::string& base_url);
std::string hud_spawn_status(const Json& hud);
bool waiting_for_spawn(const Json& context, const Json& position);

// 时间戳以十进制字符串传输，避免JSON/网页浮点舍入；此包只证明绘制调用区间。
Json sync_paint_packet(const std::string& marker_id, const std::string& source_session,
                       std::int64_t paint_begin, std::int64_t paint_end, std::int64_t paint_system);
bool sync_reply_accepted(const Json& reply, const std::string& marker_id) noexcept;
Json sync_receipt_packet(const Json& paint, const Json& reply, std::int64_t received);

// UI显示许可只在请求后的两秒内有效；过期/设置变化/另一编号均不能迟到显示。
struct SyncShowPermit {
    std::string marker_id;
    std::uint64_t configuration = 0;
    std::int64_t issued_steady_ns = 0;
};
bool sync_show_current(const SyncShowPermit& permit, const std::string& marker_id,
                       std::uint64_t configuration, std::int64_t now) noexcept;
bool sync_show_expired(const SyncShowPermit& permit, std::int64_t now) noexcept;

// 同步状态故障只关闭同步入口；不抛到原道具publication轮询的异常边界。
bool sync_status_available(const Json& reply) noexcept;

// 自动走位滞回：新目标先视为已稳定（必须 >8u 才启动），<=5u 稳定；>8u 重新武装。
// has_distance 仅在已获得目标坐标且其余走位条件满足时由调用方传入。
bool auto_walk_settled(bool settled, bool new_target, bool has_distance, double distance) noexcept;
// 自动走位：范围与页面自动推荐一致到 200u；保留旧脉冲查询兼容既有契约。
double auto_walk_max_distance() noexcept;
int auto_walk_pulse_ms(double distance) noexcept;
int auto_walk_interval_ms() noexcept;
// 8 方向 WASD 位掩码（bit0=W, bit1=A, bit2=S, bit3=D），扇区边界 ±6° 滞回；反方向急停刹车键；近距比例脉宽。
std::uint8_t auto_walk_wasd_mask(double relative_angle_deg, std::uint8_t prev_mask) noexcept;
std::uint8_t auto_walk_opposite_mask(std::uint8_t mask) noexcept;
int auto_walk_micro_pulse_ms(double distance_u) noexcept;

enum class AutoWalkPhase {
    IDLE,
    GLIDING,
    BRAKING,
    SETTLING,
    MICRO_TRIM,
    STUCK_COOLDOWN,
};

struct AutoWalkInput {
    std::int64_t now_ms = 0;
    bool eligible = false;
    bool new_target = false;
    bool radar_valid = false;
    std::uint64_t radar_seq = 0;
    double radar_x = 0.0;
    double radar_y = 0.0;
    double yaw_game_deg = 0.0;
    double radar_age_ms = 0.0;
    double target_x = 0.0;
    double target_y = 0.0;
    double max_range_u = 200.0;
};

struct AutoWalkOutput {
    std::uint8_t wasd_mask = 0;
    bool shift = false;
    bool fast_radar = false;
    bool settled = true;
    AutoWalkPhase phase = AutoWalkPhase::IDLE;
};

// 丝滑连续走位控制器：8 方向连续滑行 + 近场静步减速 + 反向键急停刹车 + 停稳后比例微调 + 防卡死，不输出鼠标。
class AutoWalkController {
public:
    void reset() noexcept;
    AutoWalkOutput step(const AutoWalkInput& input) noexcept;
    bool settled() const noexcept { return settled_; }
    AutoWalkPhase phase() const noexcept { return phase_; }

private:
    void reset_motion() noexcept;

    AutoWalkPhase phase_ = AutoWalkPhase::IDLE;
    bool settled_ = true;
    std::uint8_t active_mask_ = 0;
    bool active_shift_ = false;
    bool glide_shift_engaged_ = false;
    std::int64_t phase_until_ms_ = 0;
    std::int64_t prev_now_ms_ = 0;
    std::int64_t last_valid_ms_ = 0;
    std::int64_t last_progress_ms_ = 0;
    double best_dist_ = 0.0;
    int micro_attempts_ = 0;

    bool have_est_ = false;
    std::uint64_t last_radar_seq_ = 0;
    double est_x_ = 0.0;
    double est_y_ = 0.0;
    double est_cap_ms_ = 0.0;
    double vx_ = 0.0;
    double vy_ = 0.0;
};
// 自动走位只在当前手持道具与 HUD 点位道具标签匹配时触发，避免空手/错道具仍被拉回。
std::string grenade_utility_label(std::string_view utility);
// HUD 的剩余移动量：当前位置到目标距离超出 5u 匹配门禁的部分，已进入时返回 0。
double hud_position_excess(double distance, double match_distance = 5.0) noexcept;

// 道具 HUD/站位图 与 身法文字 HUD 严格互斥仲裁：
// 绝不允许在显示道具站位/瞄点图或手持道具时把文字切为身法，也不允许身法文字下残留旧道具图卡。
struct HudVisibility {
    bool show_grenade_hud = false;
    bool show_grenade_card = false;
    bool show_movement_hud = false;
};
HudVisibility resolve_hud_visibility(bool display_has_plan,
                                     bool grenade_card_allowed,
                                     bool guidance_active,
                                     bool holding_grenade,
                                     bool move_matched,
                                     bool move_active) noexcept;

// 基于实局录像提取的人工水平/垂直转向特征 + Flash & Hogan (1985) 最小加加速度钟形曲线：
// 水平：30°≈0.28s(峰~195°/s)、90°≈0.49s(峰~335°/s)；垂直：25°≈1.00s(峰~46°/s)、40°≈1.35s(峰~54°/s)。
struct HumanTurnProfile {
    double duration_s = 0.20;
    double gamma = 0.88;
};
HumanTurnProfile human_turn_profile(double abs_deg, bool vertical) noexcept;
double human_turn_progress(double elapsed_s, const HumanTurnProfile& profile) noexcept;
}
#endif
