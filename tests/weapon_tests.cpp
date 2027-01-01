#include "weapon/weapon_internal.h"
#include "weapon/weapon_catalog.h"
#include "weapon/weapon_movement.h"
#include <nlohmann/json.hpp>
#include <cmath>
#include <iostream>
#include <iterator>
#include <limits>

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "[失败] " << message << '\n'; }
}
nlohmann::json payload(const weapon::GsiConfig& config, std::uint64_t timestamp = 1700000000) {
    return {
        {"provider", {{"appid", 730}, {"steamid", "76561198000000000"}, {"timestamp", timestamp}}},
        {"map", {{"phase", "live"}}}, {"round", {{"phase", "live"}}},
        {"player", {{"steamid", "76561198000000000"}, {"activity", "playing"},
            {"state", {{"health", 100}}}, {"weapons", {{"weapon_0", {
                {"name", "weapon_ak47"}, {"state", "active"}, {"ammo_clip", 30},
                {"ammo_clip_max", 30}, {"ammo_reserve", 90}}}}}}}
    };
}
}
int main() {
    using namespace weapon;
    using namespace weapon::detail;
    using namespace std::chrono_literals;
    expect(weapon_class_of("glock") == WeaponClass::PISTOL &&
               weapon_class_of("awp") == WeaponClass::SNIPER &&
               weapon_class_of("ak47") == WeaponClass::RIFLE &&
               weapon_class_of("mp9") == WeaponClass::SMG &&
               weapon_class_of("negev") == WeaponClass::HEAVY &&
               weapon_class_of("xm1014") == WeaponClass::SHOTGUN &&
               weapon_class_of("not_a_weapon") == WeaponClass::UNKNOWN,
           "武器大类只按明确目录映射，未知不猜");
    GsiConfig config;
    expect(!valid_config(config), "GSI默认关闭");
    config.enabled = true;
    expect(valid_config(config), "显式本地配置");
    auto invalid_config = config;
    invalid_config.bind_address = "0.0.0.0";
    expect(!valid_config(invalid_config), "LAN监听必须限制源peer");
    invalid_config.allowed_peer_ipv4 = "192.0.2.1";
    expect(valid_config(invalid_config), "LAN显式peer配置");
    expect(valid_config(invalid_config), "不需要固定玩家身份配置");

    constexpr std::int64_t utc = 1700000000000;
    auto full = payload(config);
    {
        GsiState inventory;
        auto packet=full;
        packet["player"]["team"]="T";
        const auto now=Clock::now();
        inventory.ingest(packet.dump(),config,now,utc);
        auto& items=packet["player"]["weapons"];
        items["weapon_1"]={{"name","weapon_smokegrenade"},{"state","holstered"}};
        inventory.ingest(packet.dump(),config,now+1ms,utc+1);
        expect(inventory.snapshot(now+1ms).grenades==std::vector<std::string>{"smoke"},
               "同秒买烟且未换枪也要立即更新背包");
        const auto before=inventory.snapshot(now+1ms);
        packet["map"]["round"]=3;
        items["weapon_2"]={{"name","weapon_c4"},{"state","holstered"}};
        inventory.ingest(packet.dump(),config,now+2ms,utc+2);
        const auto after=inventory.snapshot(now+2ms);
        expect(after.carries_c4 && after.grenades==before.grenades && after.round_number==3 &&
               after.valid_until==before.valid_until && after.revision==before.revision,
               "收起的 C4 独立于道具和手持控制许可，不给控制续期");
        items.erase("weapon_2");
        inventory.ingest(packet.dump(),config,now+3ms,utc+3);
        expect(!inventory.snapshot(now+3ms).carries_c4,"同秒丢包不再持有 C4");
        items["weapon_2"]={{"name","weapon_c4"},{"state","active"},{"type","C4"}};
        items["weapon_0"]["state"]="holstered";
        inventory.ingest(packet.dump(),config,now+4ms,utc+4);
        expect(inventory.snapshot(now+4ms).carries_c4 && !inventory.snapshot(now+4s).carries_c4,
               "手持 C4 也是携带证据，过期不能使用");
        packet["player"]["steamid"]="1";
        expect(!parse_payload(packet.dump(),config,utc).carries_c4,"观战身份不得报告本地携带");
    }
    auto parsed = parse_payload(full.dump(), config, utc + 500);
    expect(parsed.team == Team::UNKNOWN && parsed.valid, "旧payload缺阵营仍保留武器有效性");
    auto team_payload = full;
    team_payload["player"]["team"] = "CT";
    expect(parse_payload(team_payload.dump(), config, utc).team == Team::CT, "精确读取本地CT阵营");
    team_payload["player"]["team"] = "T";
    expect(parse_payload(team_payload.dump(), config, utc).team == Team::T, "精确读取本地T阵营");
    for (const auto& value : {nlohmann::json("ct"), nlohmann::json("SPECTATOR"), nlohmann::json(3), nlohmann::json(nullptr)}) {
        team_payload["player"]["team"] = value;
        const auto unknown_team = parse_payload(team_payload.dump(), config, utc);
        expect(unknown_team.team == Team::UNKNOWN && unknown_team.valid, "阵营未知值不猜测且不改变武器契约");
    }
    team_payload["player"]["team"] = "CT";
    team_payload["player"]["steamid"] = "76561198000000001";
    expect(parse_payload(team_payload.dump(), config, utc).team == Team::UNKNOWN, "观战阵营不作为自身阵营");
    team_payload = full; team_payload["player"]["team"] = "CT";
    team_payload["player"]["state"]["health"] = 0;
    expect(parse_payload(team_payload.dump(), config, utc).team == Team::UNKNOWN, "死亡快照不提供可信阵营");
    expect(parse_payload(team_payload.dump(), config, utc).game_phase == GamePhase::UNKNOWN, "死亡快照也不提供准备态豁免");
    auto phases = full;
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::ACTIVE, "正式地图正式回合为敌方过滤阶段");
    expect(parse_payload(phases.dump(), config, utc).round_phase == RoundPhase::LIVE,
           "独立RoundPhase识别live");
    phases["round"]["phase"] = "over";
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::ACTIVE, "回合结束仍维持敌方过滤");
    expect(parse_payload(phases.dump(), config, utc).round_phase == RoundPhase::OVER,
           "独立RoundPhase识别over");
    phases["round"]["phase"] = "freezetime";
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::ACTIVE,
           "正式地图冻结时间归为敌方过滤阶段，避免开局误伤队友");
    expect(parse_payload(phases.dump(), config, utc).round_phase == RoundPhase::FREEZETIME,
           "独立RoundPhase识别freezetime且不改变GamePhase");
    phases["map"]["phase"] = "warmup"; phases.erase("round");
    parsed = parse_payload(phases.dump(), config, utc);
    expect(parsed.game_phase == GamePhase::PREPARATION && parsed.team == Team::UNKNOWN && parsed.valid,
           "可信热身不依赖round或已知阵营且不改变武器有效性");
    expect(parsed.round_phase == RoundPhase::WARMUP, "独立RoundPhase识别warmup");
    for (const auto& value : {nlohmann::json("gameover"), nlohmann::json("intermission"), nlohmann::json("Warmup"), nlohmann::json(1)}) {
        phases["map"]["phase"] = value;
        expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::UNKNOWN, "比赛结束或未知地图阶段不可当准备");
    }
    phases = full; phases.erase("map");
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::UNKNOWN, "缺地图不继承准备状态");
    phases = full; phases.erase("round");
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::UNKNOWN, "正式地图缺回合不放行");
    phases["round"]["phase"] = "paused";
    expect(parse_payload(phases.dump(), config, utc).game_phase == GamePhase::UNKNOWN, "不猜测未支持的回合阶段");
    parsed = parse_payload(full.dump(), config, utc + 500);
    expect(parsed.valid && parsed.identity_match && parsed.canonical_id == "ak47" && parsed.ammo_clip == 30 &&
           !parsed.source_order_verified, "合法完整状态与不夸大源顺序");
    expect(canonical_weapon_id("weapon_m4a1") == "m4a4" &&
           canonical_weapon_id("weapon_m4a1_silencer") == "m4a1_s" &&
           canonical_weapon_id("weapon_ak47_extra").empty(), "精确武器映射");
    expect(display_name("m4a1_s") == "M4A1-S" && display_name("weapon_m4a1") == "M4A4" &&
           normalize_weapon_id("m4a1").empty(), "旧文件名不可混淆两把M4身份");
    expect(max_player_speed("weapon_ak47") == 215 && max_player_speed("ak47") == 215 &&
               max_player_speed("AK-47") == 215 && max_player_speed("weapon_awp") == 200 &&
               max_player_speed("weapon_negev") == 150 && max_player_speed("weapon_knife") == 250,
           "移速参考同时接受GSI和共享目录别名，刀具可用于显示速度");
    expect(accurate_speed("weapon_ak47") == 73 && accurate_speed("weapon_awp") == 68 &&
               accurate_speed("weapon_negev") == 51 && accurate_speed("weapon_usp_silencer") == 81,
           "34%阈值按整数floor与setpos一致");
    expect(shot_speed_verdict(73.0, "weapon_ak47") == ShotSpeedVerdict::ACCURATE &&
               shot_speed_verdict(73.000001, "weapon_ak47") == ShotSpeedVerdict::MOVING &&
               shot_speed_verdict(68.0, "weapon_awp") == ShotSpeedVerdict::ACCURATE,
           "开火判定使用未取整水平速度与准确阈值比较");
    expect(shot_speed_verdict(0.0, "weapon_knife") == ShotSpeedVerdict::UNKNOWN &&
               accurate_speed("weapon_knife") == 0 && max_player_speed("weapon_unknown") == 0 &&
               shot_speed_verdict(0.0, "weapon_unknown") == ShotSpeedVerdict::UNKNOWN &&
               shot_speed_verdict(-1.0, "weapon_ak47") == ShotSpeedVerdict::UNKNOWN &&
               shot_speed_verdict(std::numeric_limits<double>::quiet_NaN(), "weapon_ak47") ==
                   ShotSpeedVerdict::UNKNOWN,
           "非枪械、未知武器及非法速度不给开火准确判定");
    int fire_reference_count = 0;
    for (const auto& row : kMovementSpeedReferences) {
        expect(row.max_player_speed_u_per_s > 0 && row.gsi_name.starts_with("weapon_"),
               "移速参考表条目必须完整");
        expect(max_player_speed(row.gsi_name) == row.max_player_speed_u_per_s,
               "移速参考按GSI名称可回查");
        if (row.fire_accuracy_reference) {
            ++fire_reference_count;
            const auto canonical = normalize_weapon_id(row.gsi_name);
            expect(!canonical.empty() && gsi_name(canonical) == row.gsi_name &&
                       accurate_speed(row.gsi_name) ==
                           row.max_player_speed_u_per_s * kMovementAccuracyPercent / 100,
                   "开火参考条目必须属于共享武器身份并保持34%取整");
        }
    }
    expect(fire_reference_count == 34 &&
               std::size(kMovementSpeedReferences) == 66,
           "setpos开火表固定34项，移速全集含32个非枪械条目");
    for (const auto& name : kWeaponNames) {
        auto named = full;
        named["player"]["weapons"]["weapon_0"]["name"] = name.gsi_name;
        const auto identified = parse_payload(named.dump(), config, utc);
        expect(identified.valid && identified.canonical_id == name.canonical_id &&
               normalize_weapon_id(name.display_name) == name.canonical_id, "GSI解析与展示名称共用身份");
    }
    expect(canonical_weapon_id("AK-47").empty() && canonical_weapon_id("WEAPON_AK47").empty(),
           "显示别名不放宽GSI协议入口");
    auto bad = full;
    bad["auth"]["token"] = "incorrect";
    expect(parse_payload(bad.dump(), config, utc).status == Status::READY, "旧auth字段忽略，无需令牌");
    bad = full; bad["player"]["steamid"] = "76561198000000001";
    expect(parse_payload(bad.dump(), config, utc).status == Status::IDENTITY_MISMATCH, "观战身份不匹配拒绝");
    bad = full; bad["player"]["activity"] = "textinput";
    expect(parse_payload(bad.dump(), config, utc).status == Status::PLAYER_INACTIVE, "文本输入非有效玩家");
    bad = full; bad["player"]["state"]["health"] = 0;
    parsed = parse_payload(bad.dump(), config, utc);
    expect(!parsed.valid && parsed.status == Status::PLAYER_INACTIVE, "自身死亡使共享武器上下文无效，不能维持人工急停");
    expect(parsed.player_playing && parsed.player_health == 0, "独立保留确认死亡，不放宽Trigger原valid");
    bad["player"]["state"].erase("health");
    parsed = parse_payload(bad.dump(), config, utc);
    expect(!parsed.valid && !parsed.player_health && parsed.status == Status::PLAYER_INACTIVE,
           "缺失健康与确认死亡可辨，但Trigger原状态不变");
    bad = full; bad["player"]["weapons"]["weapon_0"].erase("ammo_clip");
    parsed = parse_payload(bad.dump(), config, utc);
    expect(!parsed.valid && !parsed.ammo_clip, "缺字段不继承上一状态");
    bad = full; bad["player"]["weapons"]["weapon_0"]["name"] = "weapon_future";
    expect(parse_payload(bad.dump(), config, utc).status == Status::UNKNOWN_WEAPON, "未知武器不可用");
    bad = full; bad["player"]["weapons"]["weapon_0"]["state"] = "reloading";
    expect(parse_payload(bad.dump(), config, utc).status == Status::RELOADING, "换弹保留事实但不补偿");
    bad = full; bad["player"]["weapons"]["weapon_1"] = bad["player"]["weapons"]["weapon_0"];
    expect(!parse_payload(bad.dump(), config, utc).valid, "多活动武器拒绝歧义");
    expect(parse_payload(full.dump(), config, utc + 10000).status == Status::READY &&
           parse_payload(full.dump(), config, utc - 60000).status == Status::READY,
           "跨机绝对UTC时钟偏移不再硬拒GSI");
    bad = full; bad["provider"]["timestamp"] = 0;
    expect(parse_payload(bad.dump(), config, utc).status == Status::CLOCK_REJECTED, "非正源时间戳拒绝");
    bad = full; bad["provider"]["timestamp"] = UINT64_MAX;
    expect(!parse_payload(bad.dump(), config, utc).valid &&
           parse_payload(bad.dump(), config, utc).status == Status::CLOCK_REJECTED, "源时间溢出拒绝");
    std::string deep(25, '['); deep += '0'; deep += std::string(25, ']');
    expect(!parse_payload(deep, config, utc).valid, "JSON深度有界");

    std::size_t length = 0;
    expect(http_body_length("POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 12\r\n\r\n", 256, length) && length == 12,
           "受限HTTP合法POST");
    expect(!http_body_length("GET / HTTP/1.1\r\nContent-Length: 12\r\n\r\n", 256, length), "非POST拒绝");
    expect(!http_body_length("POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 12\r\nContent-Length: 12\r\n\r\n", 256, length), "重复长度拒绝");
    expect(!http_body_length("POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 12\r\nTransfer-Encoding: chunked\r\n\r\n", 256, length), "chunked歧义拒绝");
    expect(!http_body_length("POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 999999999999999999999999999\r\n\r\n", 256, length), "长度溢出拒绝");

    GsiState state;
    state.reset();
    const auto start = Clock::time_point{} + 1s;
    GsiState phase_state;
    auto preparation = full; preparation["map"]["phase"] = "warmup";
    phase_state.ingest(preparation.dump(), config, start, utc);
    const auto first_preparation = phase_state.snapshot(start);
    preparation["player"]["weapons"]["weapon_0"]["ammo_clip"] = 29;
    phase_state.ingest(preparation.dump(), config, start + 1ms, utc + 1);
    expect(phase_state.snapshot(start + 1ms).team_epoch == first_preparation.team_epoch,
           "准备阶段阵营未知的普通武器变化不反复撤销策略");
    auto active = preparation; active["map"]["phase"] = "live"; active["player"]["team"] = "CT";
    phase_state.ingest(active.dump(), config, start + 2ms, utc + 2);
    const auto first_active = phase_state.snapshot(start + 2ms);
    expect(first_active.game_phase == GamePhase::ACTIVE && first_active.team_epoch > first_preparation.team_epoch &&
           first_active.control_safety_epoch == first_preparation.control_safety_epoch,
           "同秒准备转正式会发布独立策略断点而不改变旧武器控制代际");
    expect(phase_state.ingest(preparation.dump(), config, start + 3ms, utc + 3) == Status::DUPLICATE,
           "同秒旧准备帧仍受重放去重");
    const auto ambiguous_phase = phase_state.snapshot(start + 3ms);
    expect(ambiguous_phase.game_phase == GamePhase::UNKNOWN && ambiguous_phase.team_epoch > first_active.team_epoch &&
           ambiguous_phase.valid && ambiguous_phase.valid_until == first_active.valid_until,
           "同秒阶段回退撤销旧准备许可但不改武器或续期");
    preparation["provider"]["timestamp"] = 1700000001;
    phase_state.ingest(preparation.dump(), config, start + 1s, utc + 1000);
    expect(phase_state.snapshot(start + 1s).game_phase == GamePhase::PREPARATION &&
           phase_state.snapshot(start + 1s).team_epoch > first_preparation.team_epoch,
           "跳过正式与未知中间快照也可识别准备策略已换代");
    expect(phase_state.snapshot(start + 4s).game_phase == GamePhase::UNKNOWN,
           "过期准备态不可继续放行全类别");
    GsiState phase_only;
    auto same_team = full; same_team["player"]["team"] = "CT"; same_team["map"]["phase"] = "warmup";
    phase_only.ingest(same_team.dump(), config, start, utc);
    const auto warming = phase_only.snapshot(start);
    expect(warming.game_phase == GamePhase::PREPARATION, "热身阶段保持准备态");
    same_team["map"]["phase"] = "live"; same_team["round"]["phase"] = "freezetime";
    expect(phase_only.ingest(same_team.dump(), config, start + 1ms, utc + 1) == Status::READY &&
           phase_only.snapshot(start + 1ms).game_phase == GamePhase::ACTIVE &&
           phase_only.snapshot(start + 1ms).team_epoch > warming.team_epoch,
           "同秒从热身切入正式冻结期不会被去重吞掉且立即开启敌方过滤");
    same_team["round"]["phase"] = "live";
    expect(phase_only.snapshot(start + 1ms).game_phase == GamePhase::ACTIVE &&
           parse_payload(same_team.dump(), config, utc + 2).game_phase == GamePhase::ACTIVE,
           "正式冻结期与正式回合统一保持敌方过滤阶段");
    GsiState teams;
    auto ct = full; ct["player"]["team"] = "CT";
    auto t = full; t["player"]["team"] = "T";
    teams.ingest(ct.dump(), config, start, utc);
    const auto initial_team = teams.snapshot(start);
    expect(initial_team.team == Team::CT && initial_team.team_epoch > 0, "初始可信阵营含独立代际");
    expect(teams.ingest(ct.dump(), config, start + 1ms, utc + 1) == Status::DUPLICATE &&
           teams.snapshot(start + 1ms).team_epoch == initial_team.team_epoch, "相同阵营重复包不制造断点");
    expect(teams.ingest(t.dump(), config, start + 2ms, utc + 2) == Status::READY, "同秒阵营变化不会被去重吞掉");
    const auto changed_team = teams.snapshot(start + 2ms);
    expect(changed_team.team == Team::T && changed_team.team_epoch > initial_team.team_epoch &&
           changed_team.control_safety_epoch == initial_team.control_safety_epoch &&
           changed_team.recoil_safety_epoch == initial_team.recoil_safety_epoch &&
           changed_team.source_epoch == initial_team.source_epoch, "阵营变化只更新独立阵营代际");
    expect(teams.ingest(ct.dump(), config, start + 3ms, utc + 3) == Status::DUPLICATE,
           "同秒已见过完整状态仍保留武器去重");
    const auto ambiguous_team = teams.snapshot(start + 3ms);
    expect(ambiguous_team.team == Team::UNKNOWN && ambiguous_team.team_epoch > changed_team.team_epoch &&
           ambiguous_team.valid && ambiguous_team.revision == changed_team.revision &&
           ambiguous_team.valid_until == changed_team.valid_until, "同秒阵营回退不可判序时撤销阵营并保留武器快照");
    ct["provider"]["timestamp"] = 1700000001;
    teams.ingest(ct.dump(), config, start + 1s, utc + 1000);
    const auto restored_team = teams.snapshot(start + 1s);
    expect(restored_team.team == Team::CT && restored_team.team_epoch > initial_team.team_epoch,
           "消费者跳过CT到T到CT中间状态仍能识别代际断点");
    expect(teams.snapshot(start + 4s).team == Team::UNKNOWN, "过期快照不能继续提供阵营");
    ct["provider"]["timestamp"] = 1700000004;
    teams.ingest(ct.dump(), config, start + 4s, utc + 4000);
    const auto after_expiry = teams.snapshot(start + 4s);
    expect(after_expiry.team == Team::CT && after_expiry.team_epoch > restored_team.team_epoch,
           "同阵营过期后恢复也保留可信断点");
    auto unknown = ct; unknown["player"].erase("team");
    teams.ingest(unknown.dump(), config, start + 4001ms, utc + 4001);
    ct["provider"]["timestamp"] = 1700000005;
    teams.ingest(ct.dump(), config, start + 5s, utc + 5000);
    expect(teams.snapshot(start + 5s).team == Team::CT &&
           teams.snapshot(start + 5s).team_epoch > after_expiry.team_epoch,
           "跳过缺失阵营中间快照后同阵营也不能沿用旧目标");
    auto spectator = ct; spectator["player"]["steamid"] = "76561198000000001";
    teams.ingest(spectator.dump(), config, start + 5001ms, utc + 5001);
    const auto after_identity_break = teams.snapshot(start + 5001ms);
    expect(after_identity_break.team == Team::UNKNOWN && after_identity_break.team_epoch > after_expiry.team_epoch,
           "身份失信持久撤销阵营连续性");
    expect(state.ingest(full.dump(), config, start, utc) == Status::READY, "首份完整快照");
    const auto first = state.snapshot(start);
    for (const auto& [name, type] : {std::pair{"weapon_knife", "Knife"}, {"weapon_knife_t", "Knife"},
            {"weapon_bayonet", "Knife"}, {"weapon_hegrenade", "Grenade"}, {"weapon_flashbang", "Grenade"},
            {"weapon_smokegrenade", "Grenade"}, {"weapon_molotov", "Grenade"}, {"weapon_incgrenade", "Grenade"},
            {"weapon_decoy", "Grenade"}, {"weapon_c4", "C4"}}) {
        GsiState transition;
        transition.ingest(full.dump(), config, start, utc);
        const auto before = transition.snapshot(start);
        auto item = full;
        item["player"]["weapons"]["weapon_0"] = {{"name", name}, {"type", type}, {"state", "active"}};
        expect(transition.ingest(item.dump(), config, start + 1ms, utc + 1) == Status::NON_FIREARM,
               "明确非枪装备无需虚构弹药字段");
        const auto held = transition.snapshot(start + 1ms);
        expect(!held.valid && !held.ammo_clip && held.canonical_id.empty() &&
               held.control_safety_epoch == before.control_safety_epoch &&
               held.recoil_safety_epoch != before.recoil_safety_epoch && held.source_epoch != before.source_epoch,
               "非枪暂挂控制并撤销旧工作，保留压枪独立撤销");
        auto restored = full;
        restored["provider"]["timestamp"] = 1700000001;
        transition.ingest(restored.dump(), config, start + 1s, utc + 1000);
        expect(transition.snapshot(start + 1s).control_safety_epoch == before.control_safety_epoch &&
               transition.snapshot(start + 1s).source_epoch != held.source_epoch, "回枪保持持键会话但新建工作");
        item["player"]["weapons"]["weapon_0"]["type"] = "Rifle";
        expect(parse_payload(item.dump(), config, utc).status == Status::UNKNOWN_WEAPON, "非枪类型矛盾不自动恢复");
        item["player"]["weapons"]["weapon_0"].erase("type");
        expect(parse_payload(item.dump(), config, utc).status == Status::UNKNOWN_WEAPON, "缺失装备类型不猜测");
    }
    GsiState recoil_continuity;
    recoil_continuity.reset();
    recoil_continuity.ingest(full.dump(), config, start, utc);
    const auto trusted = recoil_continuity.snapshot(start).recoil_safety_epoch;
    const auto control_trusted = recoil_continuity.snapshot(start).control_safety_epoch;
    auto ordinary = full;
    ordinary["player"]["weapons"]["weapon_0"]["state"] = "reloading";
    recoil_continuity.ingest(ordinary.dump(), config, start + 1ms, utc + 1);
    expect(recoil_continuity.snapshot(start + 1ms).recoil_safety_epoch == trusted,
           "普通换弹不撤销压枪可信代际");
    expect(recoil_continuity.snapshot(start + 1ms).control_safety_epoch == control_trusted,
           "正常换弹保留控制持键会话");
    ordinary = full; ordinary["player"]["state"]["health"] = 0;
    recoil_continuity.ingest(ordinary.dump(), config, start + 2ms, utc + 2);
    expect(recoil_continuity.snapshot(start + 2ms).recoil_safety_epoch == trusted,
           "确认死亡是普通武器停止原因");
    expect(recoil_continuity.snapshot(start + 2ms).control_safety_epoch != control_trusted,
           "确认死亡撤销Aim和扳机持键会话，保持压枪既有独立语义");
    ordinary["player"]["state"].erase("health");
    recoil_continuity.ingest(ordinary.dump(), config, start + 3ms, utc + 3);
    expect(recoil_continuity.snapshot(start + 3ms).recoil_safety_epoch != trusted,
           "同秒同PLAYER_INACTIVE但缺health不能去重成已确认死亡");
    auto recovered = payload(config, 1700000001);
    recoil_continuity.ingest(recovered.dump(), config, start + 1s, utc + 1000);
    const auto after_unknown = recoil_continuity.snapshot(start + 1s).recoil_safety_epoch;
    expect(after_unknown != trusted && recoil_continuity.snapshot(start + 1s).valid,
           "消费者跳过UNKNOWN中间帧仍能看到可信代际改变");
    recovered = payload(config, 1700000005);
    recoil_continuity.ingest(recovered.dump(), config, start + 5s, utc + 5000);
    expect(recoil_continuity.snapshot(start + 5s).recoil_safety_epoch != after_unknown,
           "未读取过期快照也不能跳过TTL间断后自动恢复");
    const auto before_identity = recoil_continuity.snapshot(start + 5s).recoil_safety_epoch;
    recovered["provider"]["steamid"] = "76561198000000002";
    recovered["player"]["steamid"] = "76561198000000002";
    recoil_continuity.ingest(recovered.dump(), config, start + 5001ms, utc + 5001);
    expect(recoil_continuity.snapshot(start + 5001ms).recoil_safety_epoch != before_identity,
           "合法新身份不能按同枪换枪静默继承压枪会话");
    expect(first.source_epoch != 0 && first.revision != 0, "本地代际与revision存在");
    GsiState accounts;
    accounts.reset();
    accounts.ingest(full.dump(), config, start, utc);
    auto switched = full;
    switched["provider"]["steamid"] = "76561198000000002";
    switched["player"]["steamid"] = "76561198000000002";
    expect(accounts.ingest(switched.dump(), config, start + 10ms, utc + 10) == Status::READY &&
           accounts.snapshot(start + 10ms).source_epoch != first.source_epoch,
           "同秒同枪同弹药换账号自动接受并撤销旧代际");
    expect(accounts.ingest(full.dump(), config, start + 20ms, utc + 20) == Status::DUPLICATE &&
           accounts.snapshot(start + 20ms).player_id == "76561198000000002",
           "换账号不清空同秒去重，旧账号包不能回滚");
    for (const auto* id : {"", "invalid", "123456789012345678901234567890123"}) {
        auto invalid_identity = full;
        invalid_identity["provider"]["steamid"] = id;
        invalid_identity["player"]["steamid"] = id;
        expect(parse_payload(invalid_identity.dump(), config, utc).status == Status::IDENTITY_MISMATCH,
               "自动身份拒绝空值、非数字和超长值");
    }
    expect(state.ingest(full.dump(), config, start + 2s, utc + 2000) == Status::DUPLICATE, "重复包不续TTL");
    expect(state.snapshot(start + 2500ms).status == Status::EXPIRED, "重复不能延长过期边界");
    auto late_change = full;
    late_change["player"]["weapons"]["weapon_0"]["ammo_clip"] = 28;
    expect(state.ingest(late_change.dump(), config, start + 2501ms, utc + 2501) == Status::EXPIRED,
           "未见过同秒变化也不能重开过期窗口");
    auto changed = full;
    changed["player"]["weapons"]["weapon_0"]["ammo_clip"] = 29;
    GsiState same_second;
    same_second.reset();
    same_second.ingest(full.dump(), config, start, utc);
    expect(same_second.ingest(changed.dump(), config, start + 100ms, utc + 100) == Status::READY &&
           same_second.snapshot(start + 100ms).ammo_clip == 29, "同秒合法完整变化可用");
    expect(same_second.snapshot(start + 100ms).valid_until == first.valid_until, "同秒变化不延长时间窗");
    expect(same_second.ingest(full.dump(), config, start + 200ms, utc + 200) == Status::DUPLICATE &&
           same_second.snapshot(start + 200ms).ammo_clip == 29, "见过的同秒状态不能回滚当前弹药");
    changed["provider"]["timestamp"] = 1700000001;
    expect(same_second.ingest(changed.dump(), config, start + 1s, utc + 1000) == Status::READY, "源时间前进建立新TTL窗");
    expect(same_second.ingest(full.dump(), config, start + 1100ms, utc + 1100) == Status::OUT_OF_ORDER &&
           same_second.snapshot(start + 1100ms).ammo_clip == 29, "旧秒包不覆盖新状态");
    bad = changed; bad["player"]["steamid"] = "76561198000000001";
    same_second.ingest(bad.dump(), config, start + 1200ms, utc + 1200);
    expect(!same_second.snapshot(start + 1200ms).valid && same_second.snapshot(start + 1200ms).source_epoch != first.source_epoch,
           "身份失效增加本地连续性代际");
    same_second.reset();
    expect(!same_second.snapshot(start + 1201ms).valid, "stop/reset清空旧武器，无手动回退");
    GsiState denied;
    denied.reset();
    denied.ingest(full.dump(), config, start, utc);
    bad = full; bad["auth"]["token"] = "wrong";
    expect(denied.ingest(bad.dump(), config, start + 100ms, utc + 100) == Status::DUPLICATE &&
           denied.snapshot(start + 100ms).revision == 1 && denied.snapshot(start + 100ms).valid_until == first.valid_until,
           "旧auth字段变化不能绕过去重或续命");
    // 地图独立发布，不参与武器指纹或改变通用 GSI 控制状态。
    GsiState map_ignored;
    auto map_payload = full;
    map_payload["map"]["name"] = "de_dust2";
    map_payload["player"]["team"] = "CT";
    expect(map_ignored.ingest(map_payload.dump(), config, start, utc) == Status::READY,
           "含地图名称的旧 GSI 仍提供正常武器状态");
    const auto map_first = map_ignored.snapshot(start);
    map_payload["map"]["name"] = "de_inferno";
    expect(map_ignored.ingest(map_payload.dump(), config, start + 1ms, utc + 1) == Status::DUPLICATE,
           "同秒仅变更地图名称不产生新武器状态");
    const auto map_second = map_ignored.snapshot(start + 1ms);
    expect(map_second.valid && map_second.team == Team::CT && map_second.game_phase == GamePhase::ACTIVE &&
               map_second.revision == map_first.revision && map_second.valid_until == map_first.valid_until &&
               map_second.source_epoch == map_first.source_epoch && map_second.team_epoch == map_first.team_epoch &&
               map_second.control_safety_epoch == map_first.control_safety_epoch &&
               map_second.recoil_safety_epoch == map_first.recoil_safety_epoch,
           "地图名称变化不续期、不改变武器或控制安全代际");
    const auto independent_map = map_ignored.map_snapshot(start + 1ms);
    expect(independent_map.valid && independent_map.map_name == "de_inferno" && independent_map.context_epoch == 2,
           "同秒换图独立发布，不被武器去重吞掉");
    expect(independent_map.valid_until == map_first.valid_until, "地图复用同秒首次接收期限");
    map_payload["player"]["weapons"]["weapon_0"] = {{"name", "weapon_knife"}, {"type", "Knife"}, {"state", "active"}};
    map_ignored.ingest(map_payload.dump(), config, start + 2ms, utc + 2);
    expect(map_ignored.map_snapshot(start + 2ms).context_epoch == independent_map.context_epoch &&
           map_ignored.map_snapshot(start + 2ms).valid, "持道具不撤销地图或改变上下文");
    map_payload["player"]["state"]["health"] = 0;
    map_ignored.ingest(map_payload.dump(), config, start + 3ms, utc + 3);
    expect(map_ignored.map_snapshot(start + 3ms).valid && !map_ignored.snapshot(start + 3ms).valid,
           "死亡保留地图但不放宽武器有效性");
    map_payload["player"]["activity"] = "textinput";
    map_payload["map"]["name"] = "de_nuke";
    map_ignored.ingest(map_payload.dump(), config, start + 4ms, utc + 4);
    const auto inactive_map = map_ignored.map_snapshot(start + 4ms);
    expect(inactive_map.valid && inactive_map.map_name == "de_nuke" &&
           inactive_map.context_epoch > independent_map.context_epoch, "非playing仍能发布同秒地图变化");
    map_payload["map"]["name"] = "de_inferno";
    map_ignored.ingest(map_payload.dump(), config, start + 5ms, utc + 5);
    const auto replay_map = map_ignored.map_snapshot(start + 5ms);
    expect(!replay_map.valid && replay_map.context_epoch > inactive_map.context_epoch,
           "同秒已见地图回退撤销上下文，不能回滚为旧地图");
    map_payload["provider"]["timestamp"] = 1700000001;
    map_ignored.ingest(map_payload.dump(), config, start + 1s, utc + 1000);
    const auto restored_map = map_ignored.map_snapshot(start + 1s);
    expect(restored_map.valid && restored_map.context_epoch > replay_map.context_epoch,
           "新时间窗重新建立地图上下文");
    auto old_map = map_payload; old_map["provider"]["timestamp"] = 1700000000; old_map["map"]["name"] = "de_mirage";
    map_ignored.ingest(old_map.dump(), config, start + 1100ms, utc + 1100);
    expect(map_ignored.map_snapshot(start + 1100ms).context_epoch == restored_map.context_epoch &&
           map_ignored.map_snapshot(start + 1100ms).map_name == restored_map.map_name,
           "乱序旧秒不能覆盖地图");
    const auto expired_map = map_ignored.map_snapshot(start + 3500ms);
    expect(!expired_map.valid && expired_map.status == Status::EXPIRED &&
           expired_map.context_epoch > restored_map.context_epoch, "TTL到期读取立即撤销地图上下文");
    expect(map_ignored.map_snapshot(start + 3501ms).context_epoch == expired_map.context_epoch,
           "重复读取过期地图不反复推进上下文");
    map_payload["provider"]["timestamp"] = 1700000004;
    map_ignored.ingest(map_payload.dump(), config, start + 4s, utc + 4000);
    const auto resumed_map = map_ignored.map_snapshot(start + 4s);
    expect(resumed_map.valid && resumed_map.context_epoch > expired_map.context_epoch,
           "TTL之后同地图恢复建立新上下文");
    auto missing_map = map_payload; missing_map.erase("map");
    map_ignored.ingest(missing_map.dump(), config, start + 4001ms, utc + 4001);
    const auto absent_map = map_ignored.map_snapshot(start + 4001ms);
    expect(!absent_map.valid && absent_map.context_epoch > resumed_map.context_epoch,
           "缺地图不继承上一地图，立即持久撤销");
    map_payload["provider"]["timestamp"] = 1700000005;
    map_ignored.ingest(map_payload.dump(), config, start + 5s, utc + 5000);
    const auto before_reset_map = map_ignored.map_snapshot(start + 5s);
    map_ignored.reset();
    expect(!map_ignored.map_snapshot(start + 5001ms).valid &&
           map_ignored.map_snapshot(start + 5001ms).context_epoch > before_reset_map.context_epoch,
           "监听器停止或重建撤销地图上下文");
    GsiState silent_expiry;
    silent_expiry.ingest(map_payload.dump(), config, start, utc + 5000);
    const auto before_silent_expiry = silent_expiry.map_snapshot(start);
    map_payload["provider"]["timestamp"] = 1700000009;
    silent_expiry.ingest(map_payload.dump(), config, start + 4s, utc + 9000);
    expect(silent_expiry.map_snapshot(start + 4s).context_epoch > before_silent_expiry.context_epoch,
           "未读取过期帧也不能复用过期前地图上下文");
    map_payload["provider"]["timestamp"] = 0;
    silent_expiry.ingest(map_payload.dump(), config, start + 4001ms, utc + 9001);
    expect(!silent_expiry.map_snapshot(start + 4001ms).valid, "非法源时间戳拒绝同时撤销地图");

    // 手机展示阵营与控制阵营分离；不以死亡或所持武器推断当前阵营。
    GsiState display;
    auto display_payload = full;
    display_payload["map"]["name"] = "de_mirage";
    display_payload["player"]["team"] = "T";
    display.ingest(display_payload.dump(), config, start, utc);
    const auto display_first = display.map_snapshot(start);
    expect(display_first.valid && display_first.local_team == Team::T, "本地玩家地图携带展示阵营");
    display_payload["player"]["state"]["health"] = 0;
    display.ingest(display_payload.dump(), config, start + 1ms, utc + 1);
    expect(display.map_snapshot(start + 1ms).local_team == Team::T &&
           display.map_snapshot(start + 1ms).context_epoch == display_first.context_epoch &&
           !display.snapshot(start + 1ms).valid && display.snapshot(start + 1ms).team == Team::UNKNOWN,
           "本地死亡保留展示阵营，原武器有效性和控制阵营仍撤销");
    display_payload["player"]["activity"] = "textinput";
    display.ingest(display_payload.dump(), config, start + 2ms, utc + 2);
    expect(display.map_snapshot(start + 2ms).local_team == Team::T &&
           display.snapshot(start + 2ms).team == Team::UNKNOWN, "非playing显示本地阵营不放宽控制契约");
    display_payload["player"]["activity"] = "playing";
    display_payload["player"]["team"] = "CT";
    expect(display.ingest(display_payload.dump(), config, start + 3ms, utc + 3) == Status::DUPLICATE &&
           display.map_snapshot(start + 3ms).valid && display.map_snapshot(start + 3ms).local_team == Team::UNKNOWN &&
           display.map_snapshot(start + 3ms).context_epoch == display_first.context_epoch,
           "死亡时仅阵营冲突仍撤销展示值，不被相同武器指纹的去重吞掉");
    display_payload["provider"]["timestamp"] = 1700000001;
    display_payload["player"]["activity"] = "playing";
    display_payload["player"]["state"]["health"] = 100;
    display_payload["player"]["team"] = "CT";
    display_payload["player"]["weapons"]["weapon_0"] = {{"name", "weapon_smokegrenade"}, {"type", "Grenade"}, {"state", "active"}};
    display.ingest(display_payload.dump(), config, start + 1s, utc + 1000);
    const auto display_ct = display.map_snapshot(start + 1s);
    expect(display_ct.valid && display_ct.local_team == Team::CT &&
           display_ct.context_epoch == display_first.context_epoch &&
           display.snapshot(start + 1s).status == Status::NON_FIREARM && !display.snapshot(start + 1s).valid,
           "新秒换边T到CT可更新展示且持道具不放宽武器有效性，也不推进地图代际");
    display_payload["player"]["team"] = "T";
    display.ingest(display_payload.dump(), config, start + 1100ms, utc + 1100);
    const auto display_conflict = display.map_snapshot(start + 1100ms);
    expect(display_conflict.valid && display_conflict.local_team == Team::UNKNOWN &&
           display_conflict.context_epoch == display_ct.context_epoch && display_conflict.valid_until == display_ct.valid_until &&
           display.snapshot(start + 1100ms).team == Team::T,
           "同秒矛盾仅撤销展示阵营，不改地图代际、TTL或既有控制阵营语义");
    for (const auto* value : {"CT", "T", "CT"}) {
        display_payload["player"]["team"] = value;
        display.ingest(display_payload.dump(), config, start + 1200ms, utc + 1200);
        expect(display.map_snapshot(start + 1200ms).local_team == Team::UNKNOWN &&
               display.map_snapshot(start + 1200ms).valid_until == display_ct.valid_until,
               "同秒旧包或反复换边不能恢复展示阵营或续期");
    }
    display_payload["map"]["name"] = "de_nuke";
    display.ingest(display_payload.dump(), config, start + 1300ms, utc + 1300);
    const auto display_new_map = display.map_snapshot(start + 1300ms);
    expect(display_new_map.valid && display_new_map.local_team == Team::UNKNOWN,
           "同秒新地图不能绕过已锁存的阵营冲突");
    display_payload["provider"]["timestamp"] = 1700000002;
    display.ingest(display_payload.dump(), config, start + 2s, utc + 2000);
    const auto display_restored = display.map_snapshot(start + 2s);
    expect(display_restored.local_team == Team::CT && display_restored.context_epoch == display_new_map.context_epoch,
           "新秒恢复明确阵营而不制造地图切换");
    auto old_display = display_payload;
    old_display["provider"]["timestamp"] = 1700000001;
    old_display["player"]["team"] = "T";
    expect(display.ingest(old_display.dump(), config, start + 2100ms, utc + 2100) == Status::OUT_OF_ORDER &&
           display.map_snapshot(start + 2100ms).local_team == Team::CT &&
           display.map_snapshot(start + 2100ms).valid_until == display_restored.valid_until,
           "乱序旧秒不能回滚展示阵营或续期");
    const auto display_expired = display.map_snapshot(start + 4500ms);
    expect(!display_expired.valid && display_expired.local_team == Team::UNKNOWN && display_expired.status == Status::EXPIRED,
           "地图TTL到期同时清除展示阵营");

    for (const auto& value : {nlohmann::json("ct"), nlohmann::json("SPECTATOR"), nlohmann::json(3), nlohmann::json(nullptr)}) {
        auto unknown_display = display_payload;
        unknown_display["player"]["team"] = value;
        MapSnapshot parsed_map;
        parse_payload(unknown_display.dump(), config, utc + 2000, &parsed_map);
        expect(parsed_map.valid && parsed_map.local_team == Team::UNKNOWN, "展示只接受精确T/CT，不猜测未知枚举");
    }
    auto missing_display_team = display_payload;
    missing_display_team["player"].erase("team");
    MapSnapshot parsed_map;
    parse_payload(missing_display_team.dump(), config, utc + 2000, &parsed_map);
    expect(parsed_map.valid && parsed_map.local_team == Team::UNKNOWN, "缺阵营保持地图可用但不继承旧展示阵营");
    for (const auto& failure : {"identity", "clock", "map", "json", "reset"}) {
        GsiState invalid_display;
        invalid_display.ingest(display_payload.dump(), config, start, utc + 2000);
        expect(invalid_display.map_snapshot(start).local_team == Team::CT, "失效用例先建立有效展示阵营");
        auto invalid_payload = display_payload;
        if (std::string_view(failure) == "identity") invalid_payload["player"]["steamid"] = "76561198000000001";
        if (std::string_view(failure) == "clock") invalid_payload["provider"]["timestamp"] = 0;
        if (std::string_view(failure) == "map") invalid_payload.erase("map");
        if (std::string_view(failure) == "reset") invalid_display.reset();
        else invalid_display.ingest(std::string_view(failure) == "json" ? "{" : invalid_payload.dump(), config, start + 1ms,
                                    utc + 2001);
        const auto invalidated = invalid_display.map_snapshot(start + 1ms);
        expect(!invalidated.valid && invalidated.local_team == Team::UNKNOWN,
               "身份不符、时钟拒绝、地图缺失、坏JSON和停止均清除展示阵营");
    }
    expect(normalize_map_name("de_ancient_night") == "de_ancient" &&
           normalize_map_name("DE_ANCIENT_NIGHT") == "de_ancient" &&
           normalize_map_name("workshop/3070244462/de_ancient_night") == "de_ancient" &&
           normalize_map_name("maps\\de_ancient_night.bsp") == "de_ancient" &&
           normalize_map_name("ar_shoots_night") == "ar_shoots" &&
           normalize_map_name("workshop/123/").empty(),
           "GSI地图归一化应折叠de_ancient_night与workshop前缀并拒绝空名");
    {
        GsiState ancient_night;
        auto night_payload = full;
        night_payload["map"]["name"] = "workshop/3070244462/de_ancient_night";
        night_payload["player"]["team"] = "CT";
        ancient_night.ingest(night_payload.dump(), config, start, utc);
        const auto m1 = ancient_night.map_snapshot(start);
        expect(m1.valid && m1.map_name == "de_ancient" && m1.local_team == Team::CT,
               "GSI上报de_ancient_night或workshop前缀必须归一化为de_ancient");
        night_payload["provider"]["timestamp"] = 1700000001;
        night_payload["map"]["name"] = "de_ancient";
        ancient_night.ingest(night_payload.dump(), config, start + 1s, utc + 1000);
        const auto m2 = ancient_night.map_snapshot(start + 1s);
        expect(m2.valid && m2.map_name == "de_ancient" && m2.context_epoch == m1.context_epoch,
               "de_ancient_night与de_ancient归一化一致，不触发虚假切图代际");
    }
    {
        // CS2 皮肤匕首（蝴蝶刀/爪子刀/骷髅刀等）必须识别为 NON_FIREARM，保持阵营与控制代际不断裂，且超时转 EXPIRED
        GsiState skin_knives;
        auto knife_payload = full;
        knife_payload["player"]["team"] = "CT";
        skin_knives.ingest(knife_payload.dump(), config, start, utc);
        const auto base_snap = skin_knives.snapshot(start);
        int ts_offset = 1;
        for (const char* kname : {"weapon_knife_butterfly", "weapon_knife_karambit", "weapon_knife_skeleton", "weapon_knife_kukri"}) {
            knife_payload["provider"]["timestamp"] = 1700000000 + ts_offset;
            knife_payload["player"]["weapons"] = {
                {"weapon_0", {{"name", kname}, {"type", "Knife"}, {"state", "active"}}}
            };
            const auto st = skin_knives.ingest(
                knife_payload.dump(), config, start + std::chrono::seconds(ts_offset), utc + ts_offset * 1000);
            const auto snap = skin_knives.snapshot(start + std::chrono::seconds(ts_offset));
            expect(st == Status::NON_FIREARM && snap.status == Status::NON_FIREARM &&
                   snap.team == Team::CT &&
                   snap.team_epoch == base_snap.team_epoch &&
                   snap.control_safety_epoch == base_snap.control_safety_epoch,
                   "CS2 官方皮肤匕首必须识别为 NON_FIREARM 且不清空阵营或推进安全代际");
            ++ts_offset;
        }
        const auto expired_knife = skin_knives.snapshot(start + std::chrono::seconds(ts_offset) + 3s);
        expect(expired_knife.status == Status::EXPIRED && !expired_knife.player_playing &&
               !expired_knife.player_health.has_value() && expired_knife.team == Team::UNKNOWN,
               "持非枪械状态下超过 TTL 断流必须转为 EXPIRED 并清除存活标记");
    }
    {
        // 富状态解析（flashed/smoked/burning/round_kills/round_killhs/round.bomb）、越界忽略、同秒 DUPLICATE 刷新与过期清零
        GsiState rich;
        auto payload = full;
        payload["provider"]["timestamp"] = 1700000100;
        payload["player"]["state"]["flashed"] = 210;
        payload["player"]["state"]["smoked"] = 160;
        payload["player"]["state"]["burning"] = 30;
        payload["player"]["state"]["round_kills"] = 2;
        payload["player"]["state"]["round_killhs"] = 1;
        payload["round"]["bomb"] = "planted";
        rich.ingest(payload.dump(), config, start, utc + 100000);
        const auto s1 = rich.snapshot(start);
        expect(s1.player_flashed == 210 && s1.player_smoked == 160 && s1.player_burning == 30 &&
                   s1.round_kills == 2 && s1.round_killhs == 1 && s1.round_bomb == "planted",
               "GSI 应正确解析 flashed/smoked/burning/round_kills/round_killhs/round.bomb");
        payload["player"]["state"]["flashed"] = 0;
        payload["player"]["state"]["smoked"] = 300; // 越界 (>255) 应忽略
        payload["player"]["state"]["round_kills"] = 3;
        payload["round"]["bomb"] = "defused";
        const auto dup_status = rich.ingest(payload.dump(), config, start + 200ms, utc + 100200);
        const auto s2 = rich.snapshot(start + 200ms);
        expect(dup_status == Status::DUPLICATE && s2.control_safety_epoch == s1.control_safety_epoch &&
                   s2.player_flashed == 0 && !s2.player_smoked.has_value() &&
                   s2.round_kills == 3 && s2.round_bomb == "defused",
               "同秒 DUPLICATE 应刷新富状态、忽略 >255 越界且不推进 control_safety_epoch");
        const auto s3 = rich.snapshot(start + 3s);
        expect(s3.status == Status::EXPIRED && !s3.player_flashed.has_value() &&
                   !s3.player_smoked.has_value() && !s3.player_burning.has_value() &&
                   !s3.round_kills.has_value() && !s3.round_killhs.has_value() &&
                   s3.round_bomb.empty(),
               "TTL 到期后必须清空全部 GSI 富状态字段");
    }
    // 只测试纯解码/时间状态，不start接收器、不监听、不访问游戏或设备。
    return failures == 0 ? 0 : 1;
}
