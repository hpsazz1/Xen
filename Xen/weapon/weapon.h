#ifndef WEAPON_H
#define WEAPON_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "weapon/weapon_catalog.h"

namespace weapon {
using Clock = std::chrono::steady_clock;
enum class WeaponState { UNKNOWN, ACTIVE, RELOADING, HOLSTERED };
enum class Team { UNKNOWN, CT, T };
const char* team_name(Team team) noexcept;
enum class GamePhase { UNKNOWN, PREPARATION, ACTIVE };
const char* game_phase_name(GamePhase phase) noexcept;
// 与 GamePhase 独立：freezetime/live/over 不再折叠成 ACTIVE，供雷达出生点、
// 菜单徽标等只读产品功能使用；GamePhase 的既有语义和调用点保持不变。
enum class RoundPhase { UNKNOWN, WARMUP, FREEZETIME, LIVE, OVER };
const char* round_phase_name(RoundPhase phase) noexcept;
enum class Status { DISABLED, UNAVAILABLE, READY, EXPIRED, INVALID_PAYLOAD,
                    IDENTITY_MISMATCH, PLAYER_INACTIVE, UNKNOWN_WEAPON, RELOADING, EMPTY,
                    CLOCK_REJECTED, OUT_OF_ORDER, DUPLICATE, COUNTER_EXHAUSTED, NON_FIREARM };
const char* status_name(Status status) noexcept;

struct GsiConfig {
    bool enabled = false;
    std::string bind_address = "127.0.0.1";
    std::uint16_t port = 5013;
    std::string allowed_peer_ipv4;
    int ttl_ms = 2500;
    int request_timeout_ms = 1000;
    std::size_t max_body_bytes = 65536;
    int max_clock_skew_ms = 5000;
};

// 地图身份独立于玩家生命、活动状态和所持武器；用于方案上下文和只读展示。
struct MapSnapshot {
    bool valid = false;
    Status status = Status::UNAVAILABLE;
    std::string map_name;
    // 已核对为本地玩家的展示阵营；死亡可保留，不参与武器/输出许可。
    Team local_team = Team::UNKNOWN;
    std::uint64_t context_epoch = 0;
    std::optional<std::uint64_t> provider_timestamp_seconds;
    Clock::time_point received_at{}, valid_until{};
};

struct WeaponSnapshot {
    bool valid = false;
    bool identity_match = false;
    // 仅为普通压枪区分确认死亡与缺失/非游戏状态，不放宽 valid。
    bool player_playing = false;
    std::optional<int> player_health;
    // 只读环境与战绩字段（不参与 fingerprint 去重，不影响控制/TTL 契约）。
    std::optional<int> player_flashed;
    std::optional<int> player_smoked;
    std::optional<int> player_burning;
    std::optional<int> round_kills;
    std::optional<int> round_killhs;
    std::string round_bomb;
    Team team = Team::UNKNOWN;
    GamePhase game_phase = GamePhase::UNKNOWN;
    RoundPhase round_phase = RoundPhase::UNKNOWN;
    // 独立阵营/阶段策略代际；未知也保留断点，非零本身不代表可信。
    std::uint64_t team_epoch = 0;
    Status status = Status::UNAVAILABLE;
    std::string player_id; // 自动从客户端身份取得，不是固定配置。
    std::string raw_name;
    std::string canonical_id;
    WeaponClass weapon_class = WeaponClass::UNKNOWN;
    // GSI player.weapons 中当前携带的投掷物类型（smoke/flash/molotov/he/decoy）。
    std::vector<std::string> grenades;
    // 本地背包的正证据，未见 C4 不能据此判断队友或地面位置。
    bool carries_c4 = false;
    std::optional<int> round_number;
    WeaponState state = WeaponState::UNKNOWN;
    std::optional<int> ammo_clip, ammo_clip_max, ammo_reserve;
    std::optional<std::uint64_t> provider_timestamp_seconds;
    // 这是本地接收连续性代际/发布序号，不冒充游戏进程session或逐发时间。
    std::uint64_t source_epoch = 0;
    // 不可信间断的持久代际；普通死亡、换弹、空弹不改变它。
    std::uint64_t recoil_safety_epoch = 0;
    // Aim/Trigger/AutoStop仅允许健康玩家的普通武器过渡，死亡也撤销持键会话。
    std::uint64_t control_safety_epoch = 0;
    std::uint64_t revision = 0;
    Clock::time_point received_at{}, valid_until{};
    // 原生GSI没有逐包序号；同秒完整变化可采纳，但无法证明源端严格顺序。
    // TTL从同一provider timestamp第一次本地接收计时；重复不续命。
    // peer/粗粒度墙钟容差仅缩小陈旧数据窗口，不证明网络时延或当前逐发相位。
    // 未见过的同秒旧状态无法与新状态区分；重启后也无法证明首包属于新的游戏session。
    // 更大timestamp仍必须通过当前接收墙钟容差；该容差依赖两机时钟配置正确。
    // 本模块不能单独作为开火、前台或停稳许可；双机GSI URI需显式指向接收主机。
    bool source_order_verified = false;
};

bool valid_config(const GsiConfig& config) noexcept;
std::string canonical_weapon_id(const std::string& raw_name);
std::string normalize_map_name(std::string_view raw_name);

class GsiReceiver final {
public:
    GsiReceiver();
    ~GsiReceiver();
    GsiReceiver(const GsiReceiver&) = delete;
    GsiReceiver& operator=(const GsiReceiver&) = delete;
    // 生命周期调用由单owner串行推进；snapshot跨线程可读。
    bool start(const GsiConfig& config) noexcept;
    void stop() noexcept;
    WeaponSnapshot snapshot() const;
    MapSnapshot map_snapshot() const;
    std::string last_error() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace weapon
#endif
