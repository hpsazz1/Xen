#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "weapon/weapon_timing.h"
#include "weapon/weapon_catalog.h"
#include <nlohmann/json.hpp>
#include <cmath>
#include <fstream>
#include <set>
#include <stdexcept>
#include <vector>

namespace weapon {
namespace {
constexpr TimingCatalog kDefaults{1, {{
    {"p250",60,350,true}, {"deagle",60,600,true}, {"cz75",60,350,true},
    {"fiveseven",60,350,true}, {"glock",60,300,true}, {"tec9",60,300,true},
    {"revolver",300,800,false}, {"p2000",60,300,true}, {"dual_berettas",60,300,true},
    {"usp_s",60,300,true}, {"xm1014",60,500,true}, {"negev",60,300,true},
    {"m249",60,300,true}, {"mag7",60,500,true}, {"sawedoff",60,500,true},
    {"nova",60,500,true}, {"mp7",60,300,true}, {"mp9",60,300,true},
    {"mac10",60,300,true}, {"ump45",60,300,true}, {"p90",60,300,true},
    {"mp5sd",60,300,true}, {"bizon",60,300,true}, {"m4a4",60,300,true},
    {"m4a1_s",60,300,true}, {"aug",60,300,true}, {"famas",60,300,true},
    {"ak47",60,300,true}, {"sg553",60,300,true}, {"galil",60,300,true},
    {"awp",60,1500,true}, {"ssg08",60,1280,true}, {"scar20",60,350,true}
}}};
constexpr FireIntervalCatalog kFireIntervalDefaults{1, {{
    {"p250",0,0,0.0,0.0,0,false},
    {"deagle",225,600,225.0,238.334,6,true},
    {"cz75",0,0,0.0,0.0,0,false},
    {"fiveseven",0,0,0.0,0.0,0,false},
    {"glock",150,400,150.0,165.0,6,true},
    {"tec9",115,320,116.667,125.0,6,true},
    {"revolver",0,0,0.0,0.0,0,false},
    {"p2000",0,0,0.0,0.0,0,false},
    {"dual_berettas",0,0,0.0,0.0,0,false},
    {"usp_s",170,420,175.0,175.0,6,true},
    {"xm1014",0,0,0.0,0.0,0,false},
    {"negev",0,0,0.0,0.0,0,false},
    {"m249",0,0,0.0,0.0,0,false},
    {"mag7",0,0,0.0,0.0,0,false},
    {"sawedoff",0,0,0.0,0.0,0,false},
    {"nova",0,0,0.0,0.0,0,false},
    {"mp7",0,0,0.0,0.0,0,false},
    {"mp9",0,0,0.0,0.0,0,false},
    {"mac10",0,0,0.0,0.0,0,false},
    {"ump45",0,0,0.0,0.0,0,false},
    {"p90",0,0,0.0,0.0,0,false},
    {"mp5sd",0,0,0.0,0.0,0,false},
    {"bizon",0,0,0.0,0.0,0,false},
    {"m4a4",90,260,91.667,98.333,6,true},
    {"m4a1_s",100,260,100.0,113.333,6,true},
    {"aug",0,0,0.0,0.0,0,false},
    {"famas",90,260,91.666,91.667,6,true},
    {"ak47",100,300,100.0,113.334,6,true},
    {"sg553",0,0,0.0,0.0,0,false},
    {"galil",95,280,91.667,106.666,6,true},
    {"awp",0,0,0.0,0.0,0,false},
    {"ssg08",0,0,0.0,0.0,0,false},
    {"scar20",0,0,0.0,0.0,0,false}
}}};
using Json = nlohmann::json;
bool bounded_integer(const Json& value, int maximum) {
    if (!value.is_number_integer()) return false;
    if (value.is_number_unsigned()) return value.get<std::uint64_t>() >= 1 && value.get<std::uint64_t>() <= maximum;
    return value.get<std::int64_t>() >= 1 && value.get<std::int64_t>() <= maximum;
}
} // namespace
std::string_view timing_catalog_source() noexcept { return "weapons-user-20260915"; }
TimingCatalog default_timing_catalog() noexcept { return kDefaults; }
const TimingProfile* find_timing(const TimingCatalog& catalog, std::string_view id) noexcept {
    const auto canonical = normalize_weapon_id(id);
    for (const auto& profile : catalog.profiles) if (profile.canonical_id == canonical) return &profile;
    return nullptr;
}
bool valid_timing_catalog(const TimingCatalog& catalog) noexcept {
    if (catalog.revision == 0) return false;
    std::array<bool, 33> seen{};
    for (const auto& profile : catalog.profiles) {
        const auto* known = find_timing(kDefaults, profile.canonical_id);
        if (!known || known->canonical_id != profile.canonical_id || profile.shot_hold_ms < 1 || profile.shot_hold_ms > 500 ||
            profile.fire_interval_ms <= profile.shot_hold_ms || profile.fire_interval_ms > 2000 ||
            (profile.canonical_id == "revolver" && profile.enabled)) return false;
        const auto index = static_cast<std::size_t>(known - kDefaults.profiles.data());
        if (seen[index]) return false;
        seen[index] = true;
    }
    return true;
}
bool load_timing_catalog(const std::filesystem::path& path, TimingCatalog& output, std::string& error) noexcept {
    try {
        error.clear();
        std::ifstream file(path, std::ios::binary);
        if (!file) { error = "无法打开武器点射资料"; return false; }
        // 同时限制读取大小与解析深度，避免错误文件拖慢配置线程。
        std::string text(65537, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(file.gcount()));
        if (file.bad() || text.size() > 65536) { error = "武器点射资料读取失败或超过64KiB"; return false; }
        std::vector<std::set<std::string>> keys;
        const auto json = Json::parse(text, [&](int depth, Json::parse_event_t event, Json& parsed) {
            if (depth > 8) throw std::runtime_error("depth");
            if (event == Json::parse_event_t::object_start) keys.emplace_back();
            if (event == Json::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second)
                throw std::runtime_error("duplicate key");
            if (event == Json::parse_event_t::object_end) keys.pop_back();
            return true;
        });
        if (!json.is_object() || !json.contains("schema_version") ||
            !bounded_integer(json.at("schema_version"), 2) || !json.contains("revision") || !json.at("revision").is_number_unsigned() || json.at("revision").get<std::uint64_t>() == 0 ||
            !json.contains("profiles") ||
            !json.at("profiles").is_array() || json.at("profiles").size() != kDefaults.profiles.size()) {
            error = "武器点射资料版本或完整条目数量无效"; return false;
        }
        const bool gsi_schema = json.at("schema_version").get<int>() == 2;
        // 旧版仍验证原来源契约；新版仅保存版本和条目，不混入已移除的元数据。
        if (gsi_schema ? json.size() != 3 :
            (json.size() != 4 || !json.contains("source") || !json.at("source").is_string() ||
             json.at("source").get_ref<const std::string&>() != timing_catalog_source())) {
            error = "武器点射资料字段或旧版来源无效"; return false;
        }
        auto candidate = kDefaults;
        candidate.revision = json.at("revision").get<std::uint64_t>();
        const char* identity_field = gsi_schema ? "weapon_id" : "canonical_id";
        std::array<bool, 33> seen{};
        for (const auto& row : json.at("profiles")) {
            if (!row.is_object() || row.size() != 4 || !row.contains(identity_field) ||
                !row.at(identity_field).is_string() || !row.contains("enabled") || !row.at("enabled").is_boolean() ||
                !row.contains("shot_hold_ms") || !bounded_integer(row.at("shot_hold_ms"),500) ||
                !row.contains("fire_interval_ms") || !bounded_integer(row.at("fire_interval_ms"),2000)) {
                error = "武器点射条目字段或整数范围无效"; return false;
            }
            const auto& identity = row.at(identity_field).get_ref<const std::string&>();
            // 新版只接受明确的协议原名；旧版保留历史别名兼容，随后按内部身份去重。
            if (gsi_schema && !find_gsi_name(identity)) { error = "武器点射资料需使用目录中的GSI原名"; return false; }
            const auto* known = find_timing(kDefaults, identity);
            if (!known) { error = "武器点射资料包含未知武器"; return false; }
            const auto index = static_cast<std::size_t>(known - kDefaults.profiles.data());
            if (seen[index]) { error = "武器点射资料包含重复武器"; return false; }
            seen[index] = true;
            candidate.profiles[index].shot_hold_ms = row.at("shot_hold_ms").get<int>();
            candidate.profiles[index].fire_interval_ms = row.at("fire_interval_ms").get<int>();
            candidate.profiles[index].enabled = row.at("enabled").get<bool>();
        }
        if (!valid_timing_catalog(candidate)) { error = "按下间隔须大于按住时长，R8仅留档不可启用"; return false; }
        output = candidate;
        return true;
    } catch (...) { error = "武器点射资料解析失败"; return false; }
}
bool save_timing_catalog(const std::filesystem::path& path, const TimingCatalog& catalog, std::string& error) noexcept {
    std::filesystem::path temporary;
    try {
        error.clear();
        if (!valid_timing_catalog(catalog)) { error = "武器点射资料无效，未保存"; return false; }
        Json rows = Json::array();
        for (const auto& profile : catalog.profiles) rows.push_back({{"weapon_id", gsi_name(profile.canonical_id)},
            {"shot_hold_ms", profile.shot_hold_ms}, {"fire_interval_ms", profile.fire_interval_ms}, {"enabled", profile.enabled}});
        const std::string content = Json{{"schema_version",2},{"revision",catalog.revision},{"profiles",rows}}.dump(2) + "\n";
        const auto absolute = std::filesystem::absolute(path);
        std::filesystem::create_directories(absolute.parent_path());
        wchar_t name[MAX_PATH]{};
        if (!GetTempFileNameW(absolute.parent_path().c_str(), L"xwt", 0, name)) {
            error = "无法创建武器点射资料临时文件"; return false;
        }
        temporary = name;
        {
            std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
            stream.write(content.data(), static_cast<std::streamsize>(content.size()));
            stream.close();
            if (!stream) throw std::runtime_error("write");
        }
        if (!MoveFileExW(temporary.c_str(), absolute.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("replace");
        return true;
    } catch (...) {
        if (!temporary.empty()) { std::error_code ignored; std::filesystem::remove(temporary, ignored); }
        error = "武器点射资料保存失败，原文件保持不变";
        return false;
    }
}
std::string_view fire_interval_catalog_source() noexcept { return "cs2-dust2-kmbox-120fps-sweep-20261222"; }
FireIntervalCatalog default_fire_interval_catalog() noexcept { return kFireIntervalDefaults; }
const FireIntervalProfile* find_fire_interval(const FireIntervalCatalog& catalog, std::string_view id) noexcept {
    const auto canonical = normalize_weapon_id(id);
    for (const auto& profile : catalog.profiles) if (profile.canonical_id == canonical) return &profile;
    return nullptr;
}
bool valid_fire_interval_catalog(const FireIntervalCatalog& catalog) noexcept {
    if (catalog.revision == 0) return false;
    std::array<bool, 33> seen{};
    for (const auto& profile : catalog.profiles) {
        const auto* known = find_fire_interval(kFireIntervalDefaults, profile.canonical_id);
        if (!known || known->canonical_id != profile.canonical_id) return false;
        if (profile.measured) {
            if (profile.min_cycle_ms < 20 || profile.min_cycle_ms > 2000 ||
                profile.accurate_tap_interval_ms < profile.min_cycle_ms || profile.accurate_tap_interval_ms > 2000 ||
                !std::isfinite(profile.min_cycle_p50_ms) || !std::isfinite(profile.min_cycle_p95_ms) ||
                profile.min_cycle_p50_ms <= 0.0 || profile.min_cycle_p95_ms < profile.min_cycle_p50_ms ||
                profile.sample_count < 1) return false;
        } else {
            if (profile.min_cycle_ms != 0 || profile.accurate_tap_interval_ms != 0 ||
                profile.min_cycle_p50_ms != 0.0 || profile.min_cycle_p95_ms != 0.0 ||
                profile.sample_count != 0) return false;
        }
        const auto index = static_cast<std::size_t>(known - kFireIntervalDefaults.profiles.data());
        if (seen[index]) return false;
        seen[index] = true;
    }
    return true;
}
bool load_fire_interval_catalog(const std::filesystem::path& path, FireIntervalCatalog& output, std::string& error) noexcept {
    try {
        error.clear();
        std::ifstream file(path, std::ios::binary);
        if (!file) { error = "无法打开武器发弹周期实测表"; return false; }
        std::string text(262145, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(file.gcount()));
        if (file.bad() || text.size() > 262144) { error = "武器发弹周期实测表读取失败或超过256KiB"; return false; }
        std::vector<std::set<std::string>> keys;
        const auto json = Json::parse(text, [&](int depth, Json::parse_event_t event, Json& parsed) {
            if (depth > 10) throw std::runtime_error("depth");
            if (event == Json::parse_event_t::object_start) keys.emplace_back();
            if (event == Json::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second)
                throw std::runtime_error("duplicate key");
            if (event == Json::parse_event_t::object_end) keys.pop_back();
            return true;
        });
        if (!json.is_object() || !json.contains("schema_version") ||
            !bounded_integer(json.at("schema_version"), 1) ||
            !json.contains("weapons") || !json.at("weapons").is_object() || json.at("weapons").empty()) {
            error = "武器发弹周期实测表版本或weapons字段无效"; return false;
        }
        const auto& rows = json.at("weapons");
        if (!json.contains("weapon_count") || !bounded_integer(json.at("weapon_count"), 33) ||
            json.at("weapon_count").get<std::size_t>() != rows.size()) {
            error = "武器发弹周期实测表数量不一致"; return false;
        }
        FireIntervalCatalog candidate{1, {}};
        for (std::size_t i = 0; i < kFireIntervalDefaults.profiles.size(); ++i) {
            candidate.profiles[i].canonical_id = kFireIntervalDefaults.profiles[i].canonical_id;
        }
        std::array<bool, 33> seen{};
        for (const auto& [key, row] : json.at("weapons").items()) {
            if (!row.is_object() || !row.contains("weapon_id") || !row.at("weapon_id").is_string() ||
                !row.contains("min_cycle_ms") || !bounded_integer(row.at("min_cycle_ms"), 2000) ||
                !row.contains("accurate_tap_interval_ms") || !bounded_integer(row.at("accurate_tap_interval_ms"), 2000) ||
                !row.contains("min_cycle_measured_p50_ms") || !row.at("min_cycle_measured_p50_ms").is_number() ||
                !row.contains("min_cycle_measured_p95_ms") || !row.at("min_cycle_measured_p95_ms").is_number() ||
                !row.contains("min_cycle_sample_count") || !bounded_integer(row.at("min_cycle_sample_count"), 1000)) {
                error = "武器发弹周期实测条目字段无效"; return false;
            }
            const auto& gsi = row.at("weapon_id").get_ref<const std::string&>();
            if (gsi != key || !find_gsi_name(gsi)) {
                error = "武器发弹周期实测条目weapon_id须为目录GSI原名"; return false;
            }
            const auto* known = find_fire_interval(kFireIntervalDefaults, gsi);
            if (!known || row.at("canonical_id").get_ref<const std::string&>() != known->canonical_id ||
                !bounded_integer(row.at("retest_shots_commanded"), 1000) ||
                row.at("retest_shots_commanded").get<int>() < 7 ||
                row.at("retest_shots_commanded").get<int>() <= row.at("min_cycle_sample_count").get<int>() ||
                !bounded_integer(row.at("retest_sample_count"), 1000) ||
                row.at("retest_sample_count") != row.at("retest_shots_commanded") ||
                row.at("min_cycle_swallow_rate") != 0 || row.at("retest_swallow_rate") != 0) {
                error = "武器标识或长序列复测证据无效"; return false;
            }
            const auto index = static_cast<std::size_t>(known - kFireIntervalDefaults.profiles.data());
            if (seen[index]) { error = "武器发弹周期实测表包含重复武器"; return false; }
            seen[index] = true;
            auto& dst = candidate.profiles[index];
            dst.min_cycle_ms = row.at("min_cycle_ms").get<int>();
            dst.accurate_tap_interval_ms = row.at("accurate_tap_interval_ms").get<int>();
            dst.min_cycle_p50_ms = row.at("min_cycle_measured_p50_ms").get<double>();
            dst.min_cycle_p95_ms = row.at("min_cycle_measured_p95_ms").get<double>();
            dst.sample_count = row.at("min_cycle_sample_count").get<int>();
            dst.measured = true;
        }
        if (!valid_fire_interval_catalog(candidate)) { error = "武器发弹周期实测表参数范围无效"; return false; }
        output = candidate;
        return true;
    } catch (...) { error = "武器发弹周期实测表解析失败"; return false; }
}
} // namespace weapon
