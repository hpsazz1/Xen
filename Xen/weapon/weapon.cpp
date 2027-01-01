#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <WinSock2.h>
#include <WS2tcpip.h>
#include "weapon/weapon_internal.h"
#include "weapon/weapon_catalog.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace weapon {
namespace {
using Json = nlohmann::json;
// 精确识别普通非枪装备；未知名称仍失信，不用前缀或 type 泛化放行。
bool known_non_firearm(const Json& item, std::string_view name) {
    std::string_view type;
    if (is_known_knife_gsi_name(name)) type = "Knife";
    else if (name == "weapon_hegrenade" || name == "weapon_flashbang" || name == "weapon_smokegrenade" ||
             name == "weapon_molotov" || name == "weapon_incgrenade" || name == "weapon_decoy") type = "Grenade";
    else if (name == "weapon_c4") type = "C4";
    else return false;
    return item.contains("type") && item["type"].is_string() &&
        item["type"].get_ref<const std::string&>() == type && item["state"] == "active";
}
bool digits(std::string_view text) noexcept {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}
std::string lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}
std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}
std::optional<int> integer(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return {};
    if (it->is_number_unsigned()) {
        const auto value = it->get<std::uint64_t>();
        if (value > 100000) return {};
        return static_cast<int>(value);
    }
    const auto value = it->get<std::int64_t>();
    if (value < 0 || value > 100000) return {};
    return static_cast<int>(value);
}
std::string fingerprint(const WeaponSnapshot& s) {
    const auto value = [](std::optional<int> v) { return v ? std::to_string(*v) : "?"; };
    return s.player_id + ":" + s.raw_name + ":" + std::to_string(static_cast<int>(s.state)) + ":" +
        value(s.ammo_clip) + ":" + value(s.ammo_clip_max) + ":" + value(s.ammo_reserve) + ":" +
        std::to_string(static_cast<int>(s.status)) + ":" + value(s.player_health) + ":" +
        (s.player_playing ? "playing" : "inactive") + std::string(":") + team_name(s.team) + ":" +
        game_phase_name(s.game_phase) + ":" + round_phase_name(s.round_phase);
}
} // namespace

const char* team_name(Team team) noexcept {
    switch (team) {
    case Team::CT: return "CT";
    case Team::T: return "T";
    default: return "UNKNOWN";
    }
}
const char* game_phase_name(GamePhase phase) noexcept {
    switch (phase) {
    case GamePhase::PREPARATION: return "PREPARATION";
    case GamePhase::ACTIVE: return "ACTIVE";
    default: return "UNKNOWN";
    }
}
const char* round_phase_name(RoundPhase phase) noexcept {
    switch (phase) {
    case RoundPhase::WARMUP: return "warmup";
    case RoundPhase::FREEZETIME: return "freezetime";
    case RoundPhase::LIVE: return "live";
    case RoundPhase::OVER: return "over";
    default: return "unknown";
    }
}

const char* status_name(Status status) noexcept {
    switch (status) {
#define WEAPON_STATUS(v) case Status::v: return #v
        WEAPON_STATUS(DISABLED); WEAPON_STATUS(UNAVAILABLE); WEAPON_STATUS(READY); WEAPON_STATUS(EXPIRED);
        WEAPON_STATUS(INVALID_PAYLOAD); WEAPON_STATUS(IDENTITY_MISMATCH);
        WEAPON_STATUS(PLAYER_INACTIVE); WEAPON_STATUS(UNKNOWN_WEAPON); WEAPON_STATUS(RELOADING);
        WEAPON_STATUS(EMPTY); WEAPON_STATUS(CLOCK_REJECTED); WEAPON_STATUS(OUT_OF_ORDER);
        WEAPON_STATUS(DUPLICATE); WEAPON_STATUS(COUNTER_EXHAUSTED); WEAPON_STATUS(NON_FIREARM);
#undef WEAPON_STATUS
    }
    return "UNKNOWN";
}
bool valid_config(const GsiConfig& c) noexcept {
    IN_ADDR bind{}, peer{};
    return c.enabled && c.port != 0 &&
        c.ttl_ms >= 100 && c.ttl_ms <= 10000 && c.request_timeout_ms >= 20 && c.request_timeout_ms <= 2000 &&
        c.max_body_bytes >= 256 && c.max_body_bytes <= 65536 && c.max_clock_skew_ms >= 1000 && c.max_clock_skew_ms <= 10000 &&
        InetPtonA(AF_INET, c.bind_address.c_str(), &bind) == 1 &&
        (c.allowed_peer_ipv4.empty() ? c.bind_address == "127.0.0.1" : InetPtonA(AF_INET, c.allowed_peer_ipv4.c_str(), &peer) == 1);
}
std::string canonical_weapon_id(const std::string& name) {
    const auto* profile = find_gsi_name(name);
    return profile ? std::string(profile->canonical_id) : std::string{};
}
std::string normalize_map_name(std::string_view raw_name) {
    std::string_view text = raw_name;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
    if (const auto slash = text.find_last_of("/\\"); slash != std::string_view::npos)
        text.remove_prefix(slash + 1);
    std::string value = lower(text);
    if (value.ends_with(".bsp")) value.resize(value.size() - 4);
    if (value == "de_ancient_night" || value == "ancient_night") return "de_ancient";
    if (value == "ar_shoots_night") return "ar_shoots";
    return value;
}

namespace detail {
bool http_body_length(std::string_view header, std::size_t limit, std::size_t& length) noexcept {
    try {
        if (header.size() > kMaximumHeaders || !header.ends_with("\r\n\r\n")) return false;
        const auto first = header.find("\r\n");
        if (first == std::string_view::npos) return false;
        const auto line = header.substr(0, first);
        if (line != "POST / HTTP/1.1" && line != "POST /gsi HTTP/1.1") return false;
        bool content_length = false, content_type = false;
        std::size_t pos = first + 2;
        while (pos + 2 < header.size()) {
            const auto end = header.find("\r\n", pos);
            if (end == std::string_view::npos) return false;
            if (end == pos) break;
            const auto entry = header.substr(pos, end - pos);
            const auto colon = entry.find(':');
            if (colon == std::string_view::npos || colon == 0 || entry.front() == ' ' || entry.front() == '\t') return false;
            const auto key = lower(entry.substr(0, colon));
            const auto value = trim(entry.substr(colon + 1));
            if (key == "transfer-encoding" || key == "expect" || key == "content-encoding") return false;
            if (key == "content-length") {
                if (content_length || !digits(value)) return false;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
                if (parsed.ec != std::errc{} || length == 0 || length > limit) return false;
                content_length = true;
            } else if (key == "content-type") {
                if (content_type || lower(value.substr(0, value.find(';'))) != "application/json") return false;
                content_type = true;
            }
            pos = end + 2;
        }
        return content_length && content_type;
    } catch (...) { return false; }
}

WeaponSnapshot parse_payload(std::string_view body, const GsiConfig& config, std::int64_t local_utc_ms, MapSnapshot* map) noexcept {
    if (map) *map = {};
    WeaponSnapshot result;
    result.status = Status::INVALID_PAYLOAD;
    try {
        if (body.empty() || body.size() > config.max_body_bytes || !valid_config(config)) return result;
        const auto json = Json::parse(body.begin(), body.end(), [&](int depth, Json::parse_event_t, Json&) {
            // 回调返回false只丢弃值，不会停止递归；主动终止才真正限制解析深度。
            if (depth > 16) throw std::runtime_error("JSON depth limit");
            return true;
        }, false);
        if (json.is_discarded() || !json.is_object()) return result;
        if (!json.contains("provider") || !json["provider"].is_object() ||
            !json.contains("player") || !json["player"].is_object()) return result;
        const auto& provider = json["provider"];
        const auto& player = json["player"];
        if (integer(provider, "appid") != 730) return result;
        if (!provider.contains("steamid") || !provider["steamid"].is_string() ||
            !player.contains("steamid") || !player["steamid"].is_string() ||
            provider["steamid"].get_ref<const std::string&>().size() > 32 ||
            !digits(provider["steamid"].get_ref<const std::string&>()) ||
            provider["steamid"] != player["steamid"]) {
            result.status = Status::IDENTITY_MISMATCH; return result;
        }
        result.player_id = provider["steamid"].get<std::string>();
        result.identity_match = true;
        if (!provider.contains("timestamp") || !provider["timestamp"].is_number_integer()) return result;
        if (provider["timestamp"].is_number_unsigned() && provider["timestamp"].get<std::uint64_t>() >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 1000)) {
            result.status = Status::CLOCK_REJECTED; return result;
        }
        const auto timestamp = provider["timestamp"].get<std::int64_t>();
        if (timestamp <= 0 || timestamp > std::numeric_limits<std::int64_t>::max() / 1000 || local_utc_ms < 0) {
            result.status = Status::CLOCK_REJECTED; return result;
        }
        // 不再按双机绝对 UTC 时钟差硬拒：改由接收端单调时间与 ttl_ms 判定新鲜度，
        // 避免两台 Windows 时钟存在几秒偏移时导致 GSI 全部失效。
        result.provider_timestamp_seconds = static_cast<std::uint64_t>(timestamp);
        // 在武器死亡/非 playing 分支之前读取地图，二者不共享有效性。
        if (map) {
            map->provider_timestamp_seconds = result.provider_timestamp_seconds;
            map->status = Status::UNAVAILABLE;
            if (json.contains("map") && json["map"].is_object() &&
                json["map"].contains("name") && json["map"]["name"].is_string()) {
                const auto& name = json["map"]["name"].get_ref<const std::string&>();
                if (!name.empty() && name.size() <= 256 && std::none_of(name.begin(), name.end(),
                        [](unsigned char c) { return c < 32 || c == 127; })) {
                    const auto normalized = normalize_map_name(name);
                    if (!normalized.empty()) {
                        map->map_name = normalized;
                        map->valid = true;
                        map->status = Status::READY;
                        // 展示用阵营只认本地身份，不继承旁观目标或已失效的旧值。
                        if (player.contains("team") && player["team"].is_string()) {
                            if (player["team"] == "CT") map->local_team = Team::CT;
                            else if (player["team"] == "T") map->local_team = Team::T;
                        }
                    }
                }
            }
        }
        // 独立 RoundPhase：只新增语义，不改变下方 GamePhase 的既有门禁。
        if (json.contains("map") && json["map"].is_object()) {
            const auto& map = json["map"];
            result.round_number = integer(map,"round");
            if (map.contains("phase") && map["phase"].is_string()) {
                if (map["phase"] == "warmup") result.round_phase = RoundPhase::WARMUP;
                else if (map["phase"] == "live" && json.contains("round") && json["round"].is_object()) {
                    const auto& round = json["round"];
                    if (round.contains("phase") && round["phase"].is_string()) {
                        if (round["phase"] == "freezetime") result.round_phase = RoundPhase::FREEZETIME;
                        else if (round["phase"] == "live") result.round_phase = RoundPhase::LIVE;
                        else if (round["phase"] == "over") result.round_phase = RoundPhase::OVER;
                    }
                }
            }
        }
        result.player_playing = player.contains("activity") && player["activity"].is_string() && player["activity"] == "playing";
        if (player.contains("state") && player["state"].is_object()) {
            const auto& state = player["state"];
            result.player_health = integer(state, "health");
            const auto byte_range = [&](const char* key) -> std::optional<int> {
                const auto v = integer(state, key);
                return (v && *v >= 0 && *v <= 255) ? v : std::nullopt;
            };
            result.player_flashed = byte_range("flashed");
            result.player_smoked = byte_range("smoked");
            result.player_burning = byte_range("burning");
            result.round_kills = integer(state, "round_kills");
            result.round_killhs = integer(state, "round_killhs");
        }
        if (json.contains("round") && json["round"].is_object()) {
            const auto& round = json["round"];
            if (round.contains("bomb") && round["bomb"].is_string()) {
                const auto& bomb = round["bomb"].get_ref<const std::string&>();
                if (bomb == "planted" || bomb == "defused" || bomb == "exploded") {
                    result.round_bomb = bomb;
                }
            }
        }
        if (!result.player_playing || !result.player_health || *result.player_health == 0) {
            result.status = Status::PLAYER_INACTIVE; return result;
        }
        if (player.contains("team") && player["team"].is_string()) {
            if (player["team"] == "CT") result.team = Team::CT;
            else if (player["team"] == "T") result.team = Team::T;
        }
        if (json.contains("map") && json["map"].is_object()) {
            const auto& map = json["map"];
            if (map.contains("phase") && map["phase"].is_string()) {
                if (map["phase"] == "warmup") result.game_phase = GamePhase::PREPARATION;
                else if (map["phase"] == "live" && json.contains("round") && json["round"].is_object()) {
                    const auto& round = json["round"];
                    if (round.contains("phase") && round["phase"].is_string()) {
                        if (round["phase"] == "freezetime" || round["phase"] == "live" || round["phase"] == "over")
                            result.game_phase = GamePhase::ACTIVE;
                    }
                }
            }
        }
        if (!player.contains("weapons") || !player["weapons"].is_object() || player["weapons"].size() > 64) return result;
        for (const auto& value : player["weapons"].items()) {
            if (!value.value().is_object()) continue;
            const auto& item = value.value();
            if (!item.contains("name") || !item["name"].is_string()) continue;
            const auto& name = item["name"].get_ref<const std::string&>();
            if (name == "weapon_c4" && result.team == Team::T) result.carries_c4 = true;
            std::string utility;
            if (name == "weapon_smokegrenade") utility = "smoke";
            else if (name == "weapon_flashbang") utility = "flash";
            else if (name == "weapon_molotov" || name == "weapon_incgrenade") utility = "molotov";
            else if (name == "weapon_hegrenade") utility = "he";
            else if (name == "weapon_decoy") utility = "decoy";
            if (!utility.empty() &&
                std::find(result.grenades.begin(), result.grenades.end(), utility) == result.grenades.end())
                result.grenades.push_back(std::move(utility));
        }
        const Json* selected = nullptr;
        for (const auto& value : player["weapons"].items()) {
            if (!value.value().is_object()) return result;
            const auto& w = value.value();
            if (!w.contains("state") || !w["state"].is_string()) return result;
            if (w["state"] == "active" || w["state"] == "reloading") {
                if (selected) return result;
                selected = &w;
            }
        }
        if (!selected || !selected->contains("name") || !(*selected)["name"].is_string()) return result;
        result.raw_name = (*selected)["name"].get<std::string>();
        if (result.raw_name.size() > 64 || !std::all_of(result.raw_name.begin(), result.raw_name.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; })) {
            result.raw_name.clear(); return result;
        }
        result.canonical_id = canonical_weapon_id(result.raw_name);
        result.weapon_class = weapon_class_of(result.canonical_id);
        result.state = (*selected)["state"] == "active" ? WeaponState::ACTIVE : WeaponState::RELOADING;
        result.ammo_clip = integer(*selected, "ammo_clip");
        result.ammo_clip_max = integer(*selected, "ammo_clip_max");
        result.ammo_reserve = integer(*selected, "ammo_reserve");
        if (result.canonical_id.empty()) {
            result.status = known_non_firearm(*selected, result.raw_name) ? Status::NON_FIREARM : Status::UNKNOWN_WEAPON;
            return result;
        }
        if (!result.ammo_clip || !result.ammo_clip_max || !result.ammo_reserve || *result.ammo_clip > *result.ammo_clip_max) return result;
        if (result.state == WeaponState::RELOADING) { result.status = Status::RELOADING; return result; }
        if (*result.ammo_clip == 0) { result.status = Status::EMPTY; return result; }
        result.valid = true;
        result.status = Status::READY;
        return result;
    } catch (...) { result.valid = false; result.status = Status::INVALID_PAYLOAD; return result; }
}

void GsiState::reset() noexcept {
    invalidate_map(Status::UNAVAILABLE);
    seen_maps_.clear();
    map_team_conflicted_ = false;
    current_ = {}; timestamp_ = 0; last_now_ = {}; timestamp_deadline_ = {}; seen_states_.clear();
    if (epoch_ != std::numeric_limits<std::uint64_t>::max()) ++epoch_;
    if (recoil_safety_epoch_ != std::numeric_limits<std::uint64_t>::max()) ++recoil_safety_epoch_;
    if (control_safety_epoch_ != std::numeric_limits<std::uint64_t>::max()) ++control_safety_epoch_;
    if (team_epoch_ != std::numeric_limits<std::uint64_t>::max()) ++team_epoch_;
}
Status GsiState::ingest(std::string_view body, const GsiConfig& config,
                      Clock::time_point now, std::int64_t local_utc_ms) noexcept {
    try {
        MapSnapshot incoming_map;
        auto incoming = parse_payload(body, config, local_utc_ms, &incoming_map);
        if (epoch_ == 0) epoch_ = 1;
        if (recoil_safety_epoch_ == 0) recoil_safety_epoch_ = 1;
        if (control_safety_epoch_ == 0) control_safety_epoch_ = 1;
        if (team_epoch_ == 0) team_epoch_ = 1;
        if (now < last_now_ || epoch_ == std::numeric_limits<std::uint64_t>::max() ||
            control_safety_epoch_ == std::numeric_limits<std::uint64_t>::max() ||
            recoil_safety_epoch_ == std::numeric_limits<std::uint64_t>::max() || revision_ == std::numeric_limits<std::uint64_t>::max()) {
            invalidate_map(Status::COUNTER_EXHAUSTED);
            current_.valid = false; current_.status = Status::COUNTER_EXHAUSTED; return current_.status;
        }
        last_now_ = now;
        if (incoming.provider_timestamp_seconds) {
            const auto ts = *incoming.provider_timestamp_seconds;
            if (ts < timestamp_) return Status::OUT_OF_ORDER;
            if (ts > timestamp_) {
                timestamp_ = ts;
                timestamp_deadline_ = now + std::chrono::milliseconds(config.ttl_ms);
                seen_states_.clear();
                seen_maps_.clear();
                map_team_conflicted_ = false;
            }
            incoming_map.valid_until = timestamp_deadline_;
            publish_map(std::move(incoming_map), now);
            const auto key = fingerprint(incoming);
            if (std::find(seen_states_.begin(), seen_states_.end(), key) != seen_states_.end()) {
                // 买入、丢弃和拾取可在同一秒内不改变手持武器。只刷新当前同身份的
                // 背包和回合信息，不重发控制快照，不延长 TTL，不接纳回退的武器状态。
                if (now < current_.valid_until && current_.identity_match && current_.player_playing &&
                    key == fingerprint(current_) && incoming.provider_timestamp_seconds == current_.provider_timestamp_seconds) {
                    current_.grenades = std::move(incoming.grenades);
                    current_.carries_c4 = incoming.carries_c4;
                    current_.round_number = incoming.round_number;
                    current_.player_flashed = incoming.player_flashed;
                    current_.player_smoked = incoming.player_smoked;
                    current_.player_burning = incoming.player_burning;
                    current_.round_kills = incoming.round_kills;
                    current_.round_killhs = incoming.round_killhs;
                    current_.round_bomb = std::move(incoming.round_bomb);
                }
                // 同秒策略回退既可能是真实变化也可能是旧包；不再沿用中间阵营或准备态。
                // 仅撤销策略，不修改旧武器快照/去重/TTL契约。
                if ((incoming.team != current_.team || incoming.game_phase != current_.game_phase) &&
                    (current_.team != Team::UNKNOWN || current_.game_phase != GamePhase::UNKNOWN)) {
                    current_.team = Team::UNKNOWN;
                    current_.game_phase = GamePhase::UNKNOWN;
                    current_.round_phase = RoundPhase::UNKNOWN;
                    if (team_epoch_ != std::numeric_limits<std::uint64_t>::max()) ++team_epoch_;
                    current_.team_epoch = team_epoch_;
                }
                return Status::DUPLICATE;
            }
            if (seen_states_.size() >= 128) { current_.valid = false; current_.status = Status::INVALID_PAYLOAD; return current_.status; }
            seen_states_.push_back(key);
            // 同秒不同完整状态正常发布，但期限锁定到该timestamp首次接收，不能靠重放续命。
            incoming.valid_until = timestamp_deadline_;
            if (now >= timestamp_deadline_) { incoming.valid = false; incoming.status = Status::EXPIRED; }
        }
        if (!incoming.provider_timestamp_seconds) invalidate_map(incoming.status);
        const auto ordinary_state = [](const WeaponSnapshot& snapshot) {
            return snapshot.identity_match && snapshot.player_playing && snapshot.player_health &&
                ((snapshot.status == Status::READY && snapshot.valid) || snapshot.status == Status::RELOADING || snapshot.status == Status::EMPTY ||
                 (snapshot.status == Status::PLAYER_INACTIVE && *snapshot.player_health == 0));
        };
        // 在发布端记录断点，保证消费者即使跳过中间失败快照也不能按换枪自动恢复。
        const bool trust_break = !ordinary_state(incoming) || incoming.valid_until <= now ||
            (current_.revision && (!ordinary_state(current_) || current_.valid_until <= now || current_.player_id != incoming.player_id));
        if (trust_break) {
            if (recoil_safety_epoch_ == std::numeric_limits<std::uint64_t>::max()) {
                current_.valid = false; current_.status = Status::COUNTER_EXHAUSTED; return current_.status;
            }
            ++recoil_safety_epoch_;
        }
        // 控制会话允许已识别非枪装备暂挂；压枪仍保留原有撤销语义。
        const auto control_state = [&](const WeaponSnapshot& snapshot) {
            return snapshot.identity_match && snapshot.player_playing && snapshot.player_health && *snapshot.player_health > 0 &&
                (ordinary_state(snapshot) || snapshot.status == Status::NON_FIREARM);
        };
        const bool control_break = !control_state(incoming) || incoming.valid_until <= now ||
            (current_.revision && (!control_state(current_) || current_.valid_until <= now || current_.player_id != incoming.player_id));
        if (control_break) ++control_safety_epoch_;
        const auto policy_state = [&](const WeaponSnapshot& snapshot) {
            return control_state(snapshot) && (snapshot.game_phase == GamePhase::PREPARATION ||
                (snapshot.game_phase == GamePhase::ACTIVE && snapshot.team != Team::UNKNOWN));
        };
        const bool team_break = !policy_state(incoming) || incoming.valid_until <= now ||
            (current_.revision && (!policy_state(current_) || current_.valid_until <= now ||
                current_.player_id != incoming.player_id || current_.team != incoming.team || current_.game_phase != incoming.game_phase));
        if (team_break && team_epoch_ != std::numeric_limits<std::uint64_t>::max()) ++team_epoch_;
        // 策略代际耗尽仅关闭阵营/阶段可信度，不影响原武器有效性。
        if (team_epoch_ == std::numeric_limits<std::uint64_t>::max() || !control_state(incoming) || incoming.valid_until <= now) {
            incoming.team = Team::UNKNOWN;
            incoming.game_phase = GamePhase::UNKNOWN;
        }
        // RoundPhase 仅服务于只读雷达出生点与阶段展示，不依赖当前手持武器是否为合法枪械；
        // 避免自由购买期或局内切刀/切雷/买枪触发短暂非控制态时反复抹除 freezetime/live 阶段。
        if (!incoming.identity_match || !incoming.player_playing || incoming.valid_until <= now) {
            incoming.round_phase = RoundPhase::UNKNOWN;
        }
        incoming.team_epoch = team_epoch_;
        incoming.control_safety_epoch = control_safety_epoch_;
        incoming.recoil_safety_epoch = recoil_safety_epoch_;
        // 武器切换也持久撤销旧工作，即使消费者跳过中间武器快照。
        if ((current_.valid && (!incoming.valid || now >= current_.valid_until || current_.player_id != incoming.player_id)) ||
            (current_.revision && current_.raw_name != incoming.raw_name)) ++epoch_;
        incoming.source_epoch = epoch_;
        incoming.revision = ++revision_;
        incoming.received_at = now;
        current_ = std::move(incoming);
        return current_.status;
    } catch (...) { invalidate_map(Status::INVALID_PAYLOAD); current_.valid = false; current_.status = Status::INVALID_PAYLOAD; return current_.status; }
}
void GsiState::invalidate_map(Status status) const noexcept {
    if (map_.valid && map_.context_epoch != std::numeric_limits<std::uint64_t>::max()) ++map_.context_epoch;
    map_.valid = false;
    map_.map_name.clear();
    map_.local_team = Team::UNKNOWN;
    map_.status = status;
}

void GsiState::publish_map(MapSnapshot incoming, Clock::time_point now) {
    // 即使消费者未读取过期帧，也必须保留断开再恢复的上下文边界。
    if (map_.valid && (now < map_.received_at || now >= map_.valid_until)) invalidate_map(Status::EXPIRED);
    if (now >= incoming.valid_until) { invalidate_map(Status::EXPIRED); return; }
    const auto key = incoming.valid ? incoming.map_name : std::string{};
    const bool seen = std::find(seen_maps_.begin(), seen_maps_.end(), key) != seen_maps_.end();
    if (seen) {
        // 同秒回到已见地图无法与重放区分，撤销而不重新解释旧请求。
        if (incoming.valid != map_.valid || incoming.map_name != map_.map_name) invalidate_map(Status::DUPLICATE);
        else if (incoming.valid && incoming.local_team != map_.local_team) {
            // 秒级源时间无法确定换边顺序；锁存未知直到新秒，不改变地图上下文或TTL。
            map_team_conflicted_ = true;
            map_.local_team = Team::UNKNOWN;
        }
        return;
    }
    if (seen_maps_.size() >= 128) { invalidate_map(Status::INVALID_PAYLOAD); return; }
    seen_maps_.push_back(key);
    if (!incoming.valid) { invalidate_map(incoming.status); return; }
    if (map_team_conflicted_) incoming.local_team = Team::UNKNOWN;
    auto epoch = map_.context_epoch;
    if (!map_.valid || map_.map_name != incoming.map_name) {
        if (epoch != std::numeric_limits<std::uint64_t>::max()) ++epoch;
    }
    if (epoch == std::numeric_limits<std::uint64_t>::max()) { invalidate_map(Status::COUNTER_EXHAUSTED); return; }
    incoming.context_epoch = epoch;
    incoming.received_at = now;
    map_ = std::move(incoming);
}

MapSnapshot GsiState::map_snapshot(Clock::time_point now) const {
    if (map_.valid && (now < map_.received_at || now >= map_.valid_until)) invalidate_map(Status::EXPIRED);
    return map_;
}

WeaponSnapshot GsiState::snapshot(Clock::time_point now) const {
    auto result = current_;
    const bool has_received = result.received_at != Clock::time_point{};
    if (has_received && (now < result.received_at || now >= result.valid_until)) {
        result.valid = false;
        result.status = Status::EXPIRED;
        result.player_playing = false;
        result.player_health.reset();
        result.player_flashed.reset();
        result.player_smoked.reset();
        result.player_burning.reset();
        result.round_kills.reset();
        result.round_killhs.reset();
        result.round_bomb.clear();
    } else if (result.valid && (now < result.received_at || now >= result.valid_until)) {
        result.valid = false;
        result.status = Status::EXPIRED;
    }
    if (now < result.received_at || now >= result.valid_until) {
        result.team = Team::UNKNOWN;
        result.game_phase = GamePhase::UNKNOWN;
        result.round_phase = RoundPhase::UNKNOWN;
        result.carries_c4 = false;
        result.grenades.clear();
        result.round_number.reset();
        result.player_flashed.reset();
        result.player_smoked.reset();
        result.player_burning.reset();
        result.round_kills.reset();
        result.round_killhs.reset();
        result.round_bomb.clear();
    }
    return result;
}
} // namespace detail

struct GsiReceiver::Impl {
    GsiConfig config;
    SOCKET listener = INVALID_SOCKET;
    bool winsock = false;
    std::atomic<bool> stopping{false};
    std::thread worker;
    mutable std::mutex mutex;
    detail::GsiState state;
    std::string error;
    bool wait_socket(SOCKET socket, Clock::time_point deadline) const {
        while (!stopping.load() && Clock::now() < deadline) {
            fd_set read;
            FD_ZERO(&read); FD_SET(socket, &read);
            timeval timeout{0, 10000};
            const auto ready = select(0, &read, nullptr, nullptr, &timeout);
            if (ready == SOCKET_ERROR) throw std::runtime_error("GSI socket unavailable");
            if (ready > 0) return true;
        }
        return false;
    }
    void handle(SOCKET connection) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(config.request_timeout_ms);
        std::string request;
        std::size_t header_end = std::string::npos, content_length = 0;
        while (wait_socket(connection, deadline)) {
            char bytes[4096];
            const int size = recv(connection, bytes, sizeof(bytes), 0);
            if (size == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
            if (size <= 0) return;
            request.append(bytes, static_cast<std::size_t>(size));
            if (request.size() > detail::kMaximumHeaders + config.max_body_bytes) return;
            if (header_end == std::string::npos) {
                const auto found = request.find("\r\n\r\n");
                if (found == std::string::npos) { if (request.size() > detail::kMaximumHeaders) return; continue; }
                header_end = found + 4;
                if (!detail::http_body_length(std::string_view(request).substr(0, header_end), config.max_body_bytes, content_length)) return;
            }
            if (request.size() > header_end + content_length) return;
            if (request.size() != header_end + content_length) continue;
            if (stopping.load() || Clock::now() >= deadline) return;
            const auto utc = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            { std::lock_guard lock(mutex); state.ingest(std::string_view(request).substr(header_end), config, Clock::now(), utc); }
            const char* response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(connection, response, static_cast<int>(std::char_traits<char>::length(response)), 0);
            return;
        }
    }
    void run() noexcept {
        try {
            while (!stopping.load()) {
                if (!wait_socket(listener, Clock::now() + std::chrono::milliseconds(20))) continue;
                sockaddr_in peer{}; int size = sizeof(peer);
                const SOCKET connection = accept(listener, reinterpret_cast<sockaddr*>(&peer), &size);
                if (connection == INVALID_SOCKET) {
                    const int error = WSAGetLastError();
                    // 单个待接收连接消失不代表监听服务失效；下一轮仍检查停止请求。
                    if (error == WSAECONNRESET || error == WSAEWOULDBLOCK) continue;
                    break;
                }
                u_long nonblocking = 1;
                if (ioctlsocket(connection, FIONBIO, &nonblocking) == SOCKET_ERROR) {
                    closesocket(connection); continue;
                }
                char address[INET_ADDRSTRLEN]{};
                const bool allowed = InetNtopA(AF_INET, &peer.sin_addr, address, sizeof(address)) &&
                    (config.allowed_peer_ipv4.empty() ? std::string_view(address) == "127.0.0.1" : std::string_view(address) == config.allowed_peer_ipv4);
                DWORD timeout = 20;
                setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                try { if (allowed) handle(connection); } catch (...) {}
                closesocket(connection);
            }
        } catch (...) {}
        std::lock_guard lock(mutex);
        state.reset();
        if (!stopping.load()) error = "GSI接收线程停止";
    }
};
GsiReceiver::GsiReceiver() : impl_(std::make_unique<Impl>()) {}
GsiReceiver::~GsiReceiver() { stop(); }
bool GsiReceiver::start(const GsiConfig& config) noexcept {
    stop();
    try {
        if (!valid_config(config)) { std::lock_guard lock(impl_->mutex); impl_->error = "GSI配置未启用或不完整"; return false; }
        impl_->config = config;
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        impl_->winsock = true;
        impl_->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (impl_->listener == INVALID_SOCKET) { stop(); return false; }
        BOOL exclusive = TRUE;
        if (setsockopt(impl_->listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR) {
            stop(); return false;
        }
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(config.port);
        InetPtonA(AF_INET, config.bind_address.c_str(), &address.sin_addr);
        if (bind(impl_->listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR || listen(impl_->listener, 4) == SOCKET_ERROR) {
            stop(); std::lock_guard lock(impl_->mutex); impl_->error = "GSI监听绑定失败"; return false;
        }
        { std::lock_guard lock(impl_->mutex); impl_->state.reset(); impl_->error.clear(); }
        impl_->stopping.store(false);
        impl_->worker = std::thread([this] { impl_->run(); });
        return true;
    } catch (...) { stop(); return false; }
}
void GsiReceiver::stop() noexcept {
    impl_->stopping.store(true);
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->listener != INVALID_SOCKET) closesocket(impl_->listener);
    impl_->listener = INVALID_SOCKET;
    if (impl_->winsock) WSACleanup();
    impl_->winsock = false;
    std::lock_guard lock(impl_->mutex); impl_->state.reset();
}
WeaponSnapshot GsiReceiver::snapshot() const { std::lock_guard lock(impl_->mutex); return impl_->state.snapshot(Clock::now()); }
MapSnapshot GsiReceiver::map_snapshot() const { std::lock_guard lock(impl_->mutex); return impl_->state.map_snapshot(Clock::now()); }
std::string GsiReceiver::last_error() const { std::lock_guard lock(impl_->mutex); return impl_->error; }
} // namespace weapon
